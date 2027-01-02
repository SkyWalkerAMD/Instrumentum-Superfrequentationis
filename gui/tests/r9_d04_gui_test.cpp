// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d04_board_vrm_widget.h"

#include "core/r9_parity_catalog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QGuiApplication>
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
#include <QtTest/QtTest>

#include <array>
#include <cerrno>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace octool::core;
using namespace octool::core::s02a;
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

class MockEc final : public R8EcTransport {
public:
    std::map<std::uint16_t, std::uint8_t> ram;
    std::map<std::uint8_t, std::array<std::uint8_t, 8> > bank4Rails;
    int readCount = 0;
    int writeCount = 0;
    int stopCount = 0;
    int startCount = 0;
    int failReadErr = 0;
    int failWriteErr = 0;

    static std::uint16_t key(std::uint8_t b, std::uint8_t o) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(b) << 8) | o);
    }

    void setByte(std::uint8_t b, std::uint8_t o, std::uint8_t v) { ram[key(b, o)] = v; }
    void setBe16(std::uint8_t b, std::uint8_t o, std::uint16_t v) {
        ram[key(b, o)] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
        ram[key(b, static_cast<std::uint8_t>(o + 1u))] = static_cast<std::uint8_t>(v & 0xffu);
    }
    void setBank4Rail(std::uint8_t rail, std::uint16_t tempC,
                      std::uint16_t ioutA, std::uint16_t voutMv, std::uint16_t poutW) {
        bank4Rails[rail] = {{
            static_cast<std::uint8_t>((tempC >> 8) & 0xffu), static_cast<std::uint8_t>(tempC & 0xffu),
            static_cast<std::uint8_t>((ioutA >> 8) & 0xffu), static_cast<std::uint8_t>(ioutA & 0xffu),
            static_cast<std::uint8_t>((voutMv >> 8) & 0xffu), static_cast<std::uint8_t>(voutMv & 0xffu),
            static_cast<std::uint8_t>((poutW >> 8) & 0xffu), static_cast<std::uint8_t>(poutW & 0xffu)
        }};
    }
    std::uint8_t getByte(std::uint8_t b, std::uint8_t o) const {
        if (!bank4Rails.empty() && b == 4u && o >= 0x17u && o <= 0x1eu) {
            const auto rit = ram.find(key(4u, 0x02u));
            const std::uint8_t rail = (rit != ram.end()) ? rit->second : 0u;
            const auto bit = bank4Rails.find(rail);
            if (bit != bank4Rails.end()) {
                return bit->second[static_cast<std::size_t>(o - 0x17u)];
            }
        }
        const auto it = ram.find(key(b, o));
        return (it != ram.end()) ? it->second : 0u;
    }
    std::uint16_t getBe16(std::uint8_t b, std::uint8_t o) const {
        return static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(getByte(b, o)) << 8) |
            getByte(b, static_cast<std::uint8_t>(o + 1u)));
    }

    int readEcRamByte(std::uint8_t b, std::uint8_t o, std::uint8_t &out) override {
        ++readCount;
        out = 0u;
        if (failReadErr != 0) return failReadErr;
        out = getByte(b, o);
        return 0;
    }
    int writeEcRamByte(std::uint8_t b, std::uint8_t o, std::uint8_t v) override {
        if (failWriteErr != 0) return failWriteErr;
        ++writeCount;
        ram[key(b, o)] = v;
        return 0;
    }
    int readEcRamWord(std::uint8_t b, std::uint8_t o, std::uint16_t &out) override {
        std::uint8_t hi = 0u;
        std::uint8_t lo = 0u;
        int rc = readEcRamByte(b, o, hi);
        if (rc == 0) rc = readEcRamByte(b, static_cast<std::uint8_t>(o + 1u), lo);
        out = static_cast<std::uint16_t>((static_cast<std::uint16_t>(hi) << 8) | lo);
        return rc;
    }
    int writeEcRamWord(std::uint8_t b, std::uint8_t o, std::uint16_t v) override {
        int rc = writeEcRamByte(b, o, static_cast<std::uint8_t>((v >> 8) & 0xffu));
        if (rc == 0) {
            rc = writeEcRamByte(b, static_cast<std::uint8_t>(o + 1u),
                                static_cast<std::uint8_t>(v & 0xffu));
        }
        return rc;
    }
    int stopEc() override { ++stopCount; return 0; }
    int startEc() override { ++startCount; return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }
};

class MockSmbus final : public R8SmbusI2cTransport {
public:
    std::map<std::uint8_t, R8BusProbeStatus> probes;
    std::map<std::uint8_t, std::uint8_t> pages;
    std::map<std::uint8_t, std::uint16_t> mfrSel;
    std::map<std::uint16_t, std::uint8_t> bytes;
    std::map<std::uint16_t, std::uint16_t> words;
    std::map<std::uint32_t, std::uint8_t> pagedBytes;
    std::map<std::uint32_t, std::uint16_t> pagedWords;
    std::map<std::uint32_t, std::uint32_t> pagedBlocks;
    std::map<std::uint32_t, std::uint32_t> mfrDwords;
    int probeCount = 0;
    int readCount = 0;
    int writeCount = 0;
    int mfrBlockReadCount = 0;
    int mfrBlockWriteCount = 0;

    static std::uint16_t key(std::uint8_t addr, std::uint8_t cmd) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(addr) << 8) | cmd);
    }
    static std::uint32_t pkey(std::uint8_t addr, std::uint8_t page, std::uint8_t cmd) {
        return (static_cast<std::uint32_t>(addr) << 16) |
               (static_cast<std::uint32_t>(page) << 8) |
               static_cast<std::uint32_t>(cmd);
    }
    static std::uint32_t mfrKey(std::uint8_t addr, std::uint16_t subcmd) {
        return (static_cast<std::uint32_t>(addr) << 16) | static_cast<std::uint32_t>(subcmd);
    }
    std::uint8_t curPage(std::uint8_t addr) const {
        const auto it = pages.find(addr);
        return (it != pages.end()) ? it->second : 0u;
    }

    R8BusProbeStatus probeAddress(std::uint8_t addr, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        ++probeCount;
        const auto it = probes.find(addr);
        if (it != probes.end()) return it->second;
        return R8BusProbeStatus::Miss;
    }
    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        ++readCount;
        const auto pit = pagedBytes.find(pkey(addr, curPage(addr), cmd));
        if (pit != pagedBytes.end()) {
            out = pit->second;
            return 0;
        }
        const auto it = bytes.find(key(addr, cmd));
        out = (it != bytes.end()) ? it->second : 0u;
        return 0;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        ++writeCount;
        if (cmd == 0x00u) {
            pages[addr] = val;
        }
        bytes[key(addr, cmd)] = val;
        pagedBytes[pkey(addr, curPage(addr), cmd)] = val;
        return 0;
    }
    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        ++readCount;
        const auto pit = pagedWords.find(pkey(addr, curPage(addr), cmd));
        if (pit != pagedWords.end()) {
            out = pit->second;
            return 0;
        }
        const auto it = words.find(key(addr, cmd));
        out = (it != words.end()) ? it->second : 0u;
        return 0;
    }
    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        ++writeCount;
        if (cmd == 0xcdu) {
            mfrSel[addr] = val;
        }
        words[key(addr, cmd)] = val;
        pagedWords[pkey(addr, curPage(addr), cmd)] = val;
        return 0;
    }
    int readBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (!cmd || cmdLen < 1u || !out || outLen == 0u || outLen > 4u) return -EINVAL;
        ++readCount;
        std::uint32_t v = 0u;
        if (cmd[0] == 0xceu) {
            ++mfrBlockReadCount;
            const auto it = mfrDwords.find(mfrKey(addr, mfrSel[addr]));
            if (it != mfrDwords.end()) v = it->second;
        } else {
            const auto it = pagedBlocks.find(pkey(addr, curPage(addr), cmd[0]));
            if (it != pagedBlocks.end()) v = it->second;
        }
        for (std::size_t i = 0u; i < outLen; ++i) {
            out[i] = static_cast<std::uint8_t>((v >> (8u * i)) & 0xffu);
        }
        return 0;
    }
    int writeBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (!cmd || cmdLen < 1u || !data || dataLen != 4u) return -EINVAL;
        ++writeCount;
        const std::uint32_t v = static_cast<std::uint32_t>(data[0]) |
                                (static_cast<std::uint32_t>(data[1]) << 8) |
                                (static_cast<std::uint32_t>(data[2]) << 16) |
                                (static_cast<std::uint32_t>(data[3]) << 24);
        if (cmd[0] == 0xceu) {
            ++mfrBlockWriteCount;
            mfrDwords[mfrKey(addr, mfrSel[addr])] = v;
        } else if (cmd[0] == 0xcdu && data[0] == 0x00u && data[1] == 0x00u &&
                   data[2] == 0x00u && data[3] == 0x20u) {
            // Infineon MFR 0xcd query: preserve stored reply
        } else if (cmd[0] == 0xcdu && data[0] == 0x01u) {
            const std::uint32_t stored =
                (static_cast<std::uint32_t>(data[2]) << 16) |
                (static_cast<std::uint32_t>(data[3]) << 24);
            pagedBlocks[pkey(addr, curPage(addr), cmd[0])] = stored;
        } else {
            pagedBlocks[pkey(addr, curPage(addr), cmd[0])] = v;
        }
        return 0;
    }
    int resetController() override { return 0; }
};

class MockVrm final : public R8VrmController {
public:
    explicit MockVrm(R8VrmFamily fam = R8VrmFamily::Vrm1356, std::uint8_t addr = 0x40u)
        : fam_(fam), addr_(addr), loop_(0u) {}

    std::map<std::uint32_t, std::uint32_t> regs;
    std::map<std::uint32_t, double> scaled;
    std::vector<std::uint32_t> svidCmds;
    int readCount = 0;
    int writeCount = 0;
    int disableOcpCount = 0;

    static std::uint32_t key(std::uint8_t loop, std::uint16_t reg) {
        return (static_cast<std::uint32_t>(loop) << 16) | reg;
    }

    void setTelemetry(std::uint8_t loop, double vout, double iout, double pout, double temp,
                      double vin, double iin, double pin) {
        scaled[key(loop, VrmReg::kTelemetryVout)] = vout;
        scaled[key(loop, VrmReg::kTelemetryIout)] = iout;
        scaled[key(loop, VrmReg::kTelemetryPout)] = pout;
        scaled[key(loop, VrmReg::kTelemetryTemp)] = temp;
        scaled[key(loop, VrmReg::kTelemetryVin)]  = vin;
        scaled[key(loop, VrmReg::kTelemetryIin)]  = iin;
        scaled[key(loop, VrmReg::kTelemetryPin)]  = pin;
    }

    R8VrmFamily family() const override { return fam_; }
    std::uint8_t address() const override { return addr_; }
    int setLoopOrPage(std::uint8_t p) override { loop_ = p; return 0; }

    R8VrmTransferResult readWord(std::uint16_t reg) override {
        ++readCount;
        R8VrmTransferResult tr;
        const std::uint32_t k = key(loop_, reg);
        const auto rit = regs.find(k);
        if (rit != regs.end()) tr.rawValue = rit->second;
        const auto sit = scaled.find(k);
        tr.scaledValue = (sit != scaled.end()) ? sit->second : static_cast<double>(tr.rawValue);
        return tr;
    }
    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t val) override {
        ++writeCount;
        R8VrmTransferResult tr;
        tr.writeAttempted = true;
        tr.rawValue = val;
        tr.scaledValue = static_cast<double>(val);
        regs[key(loop_, reg)] = val;
        scaled[key(loop_, reg)] = static_cast<double>(val);
        return tr;
    }
    R8VrmTransferResult readDword(std::uint16_t reg) override { return readWord(reg); }
    R8VrmTransferResult writeDword(std::uint16_t reg, std::uint32_t val) override {
        ++writeCount;
        R8VrmTransferResult tr;
        tr.writeAttempted = true;
        tr.rawValue = val;
        tr.scaledValue = static_cast<double>(val);
        regs[key(loop_, reg)] = val;
        scaled[key(loop_, reg)] = static_cast<double>(val);
        return tr;
    }
    R8VrmTransferResult disableOcp(unsigned) override {
        ++writeCount;
        ++disableOcpCount;
        R8VrmTransferResult tr;
        tr.writeAttempted = true;
        return tr;
    }
    R8VrmTransferResult writeSvidCmd(std::uint8_t page, std::uint8_t cmd, std::uint32_t data) override {
        ++writeCount;
        R8VrmTransferResult tr;
        tr.writeAttempted = true;
        svidCmds.push_back((static_cast<std::uint32_t>(page) << 16) |
                           (static_cast<std::uint32_t>(cmd) << 8) |
                           (data & 0xffu));
        return tr;
    }

private:
    R8VrmFamily fam_;
    std::uint8_t addr_;
    std::uint8_t loop_;
};

// Mock low-level bus implementing Nuvoton SIO (0x2e/0x2f + HWM 0x295/0x296) and Intel MSRs.
class MockSioAndMsrBus final : public R8LowLevelBus {
public:
    std::shared_ptr<VirtualClock> clk;
    std::map<std::uint16_t, std::uint8_t> sioCr;
    std::map<std::uint16_t, std::uint8_t> hwmRegs;
    std::map<std::uint64_t, std::uint64_t> msrRegs;
    std::uint8_t sioIndex = 0u;
    std::uint8_t hwmIndex = 0u;
    std::uint8_t hwmBank = 0u;
    std::uint16_t hwmBasePort = 0x0295u;
    std::uint32_t pci000Id = 0x80861234u;
    std::string cpuidVendor;
    std::uint32_t cpuidLeaf1Eax = 0u;
    int cpuidCallCount = 0;
    int efEnterCount = 0;
    int efExitCount = 0;
    int ioReadCount = 0;
    int ioWriteCount = 0;
    int hwmWriteCount = 0;
    int msrReadCount = 0;

    MockSioAndMsrBus() : clk(new VirtualClock()) {
        sioCr[0x28u] = 0x10u;
        sioCr[0x60u] = 0x02u; // HWM base 0x0290 -> index port 0x0295
        sioCr[0x61u] = 0x90u;
        setHwm(0u, 0x4fu, 0xa3u); // Nuvoton vendor low byte 0xA3
    }

    static std::uint16_t hwmKey(std::uint8_t bank, std::uint8_t reg) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8) | reg);
    }
    void setHwm(std::uint8_t bank, std::uint8_t reg, std::uint8_t val) {
        hwmRegs[hwmKey(bank, reg)] = val;
    }
    std::uint8_t getHwm(std::uint8_t bank, std::uint8_t reg) const {
        const auto it = hwmRegs.find(hwmKey(bank, reg));
        return (it != hwmRegs.end()) ? it->second : 0u;
    }

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t port, int, std::uint32_t &out) override {
        ++ioReadCount;
        out = 0u;
        if (port == 0x2fu) {
            const auto it = sioCr.find(sioIndex);
            out = (it != sioCr.end()) ? it->second : 0u;
            return 0;
        }
        if (port == static_cast<std::uint16_t>(hwmBasePort + 1u)) {
            out = getHwm(hwmBank, hwmIndex);
            return 0;
        }
        return 0;
    }
    int ioWrite(std::uint16_t port, int, std::uint32_t value) override {
        ++ioWriteCount;
        const std::uint8_t v = static_cast<std::uint8_t>(value & 0xffu);
        if (port == 0x2eu) {
            if (v == 0x87u) {
                ++efEnterCount;
            } else if (v == 0xaau) {
                ++efExitCount;
            } else {
                sioIndex = v;
            }
            return 0;
        }
        if (port == 0x2fu) {
            sioCr[sioIndex] = v;
            return 0;
        }
        if (port == hwmBasePort) {
            hwmIndex = v;
            return 0;
        }
        if (port == static_cast<std::uint16_t>(hwmBasePort + 1u)) {
            if (hwmIndex == 0x4eu) {
                hwmBank = v;
            } else {
                ++hwmWriteCount;
                hwmRegs[hwmKey(hwmBank, hwmIndex)] = v;
            }
            return 0;
        }
        return 0;
    }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0u; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0u; return 0; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return 0; }
    int pciRead(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off, int, std::uint32_t &out) override {
        out = (bus == 0u && dev == 0u && fn == 0u && off == 0x00u) ? pci000Id : 0x80861234u;
        return 0;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { return 0; }
    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        ++msrReadCount;
        const std::uint64_t k = (static_cast<std::uint64_t>(cpu) << 32) | reg;
        const auto it = msrRegs.find(k);
        out = (it != msrRegs.end()) ? it->second : 0u;
        return 0;
    }
    int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { return 0; }
    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        ++cpuidCallCount;
        CpuIdReply r;
        if (leaf == 0u && cpuidVendor.size() == 12u) {
            auto pack4 = [&](std::size_t off) -> std::uint32_t {
                return static_cast<std::uint32_t>(static_cast<unsigned char>(cpuidVendor[off + 0u])) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(cpuidVendor[off + 1u])) << 8) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(cpuidVendor[off + 2u])) << 16) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(cpuidVendor[off + 3u])) << 24);
            };
            r.words[0] = 0x10u;
            r.words[1] = pack4(0u);
            r.words[3] = pack4(4u);
            r.words[2] = pack4(8u);
        } else if (leaf == 1u) {
            r.words[0] = cpuidLeaf1Eax;
        }
        return r;
    }
    R8Clock &clock() override { return *clk; }
};

R9PanelLiveContext makeMockContext(const std::shared_ptr<MockEc> &ec,
                                   const std::shared_ptr<MockSmbus> &ecSmbus,
                                   const std::shared_ptr<MockSioAndMsrBus> &bus) {
    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.initialCpu = 0u;
    ctx.transports.clock = bus ? std::shared_ptr<R8Clock>(bus->clk) : std::shared_ptr<R8Clock>(new VirtualClock());
    ctx.transports.lowLevel = bus;
    ctx.transports.ec = ec;
    ctx.transports.ecSmbus = ecSmbus;
    return ctx;
}

} // namespace

class R9D04GuiTest : public QObject {
    Q_OBJECT
private slots:
    void parityCatalogAndZeroIoConstruction() {
        const R9ParityEntry *monEntry = findR9ParityByGuiObject("r9D04VrmMonitorPanel");
        QVERIFY(monEntry != nullptr);
        QCOMPARE(QString::fromStdString(monEntry->cliCommand), QStringLiteral("r9-vrm-monitor"));
        QCOMPARE(static_cast<int>(monEntry->cliSubcommands.size()), 5);
        QCOMPARE(monEntry->safety, R9WriteSafety::ReadOnly);

        const R9ParityEntry *tuneEntry = findR9ParityByGuiObject("r9D04BoardVrmTuningPanel");
        QVERIFY(tuneEntry != nullptr);
        QCOMPARE(QString::fromStdString(tuneEntry->cliCommand), QStringLiteral("r9-board-vrm"));
        QCOMPARE(static_cast<int>(tuneEntry->cliSubcommands.size()), 12);
        QCOMPARE(tuneEntry->safety, R9WriteSafety::ExplicitApplyConfirm);

        auto ec = std::make_shared<MockEc>();
        auto smbus = std::make_shared<MockSmbus>();
        auto bus = std::make_shared<MockSioAndMsrBus>();
        auto vrm = std::make_shared<MockVrm>();
        const R9PanelLiveContext ctx = makeMockContext(ec, smbus, bus);

        R9D04VrmMonitorPanel monPanel(ctx);
        monPanel.setVrmControllerOverrides(vrm);
        R9D04BoardVrmTuningPanel tunePanel(ctx);
        tunePanel.setVrmControllerOverrides(vrm);

        QCOMPARE(monPanel.objectName(), QStringLiteral("r9D04VrmMonitorPanel"));
        QCOMPARE(tunePanel.objectName(), QStringLiteral("r9D04BoardVrmTuningPanel"));

        // Strictly zero hardware or timer I/O during construction.
        QCOMPARE(ec->readCount, 0);
        QCOMPARE(ec->writeCount, 0);
        QCOMPARE(smbus->probeCount, 0);
        QCOMPARE(smbus->readCount, 0);
        QCOMPARE(smbus->writeCount, 0);
        QCOMPARE(bus->ioReadCount, 0);
        QCOMPARE(bus->ioWriteCount, 0);
        QCOMPARE(bus->msrReadCount, 0);
        QCOMPARE(vrm->readCount, 0);
        QCOMPARE(vrm->writeCount, 0);
        QVERIFY(!monPanel.isPolling());
        QVERIFY(!tunePanel.isVlatchPolling());

        // Read-only write rejection contract.
        const S02aStatus roSt = monPanel.rejectWriteAttempt();
        QCOMPARE(roSt.error, -EPERM);
    }

    void vrmMonitorAllFiveModesTrendAndExport() {
        auto ec = std::make_shared<MockEc>();
        auto smbus = std::make_shared<MockSmbus>();
        auto bus = std::make_shared<MockSioAndMsrBus>();
        auto primaryVrm = std::make_shared<MockVrm>(R8VrmFamily::Vrm3701, 0x40u);
        auto secVrm = std::make_shared<MockVrm>(R8VrmFamily::Vrm2308, 0x44u);
        auto thirdVrm = std::make_shared<MockVrm>(R8VrmFamily::Vrm2308, 0x60u);

        primaryVrm->setTelemetry(0u, 1280.0, 55.0, 70.4, 46.0, 12050.0, 6.5, 78.3);
        primaryVrm->setTelemetry(1u, 1120.0, 18.0, 20.1, 39.0, 12040.0, 1.9, 22.8);
        primaryVrm->setTelemetry(2u, 980.0,  12.0, 11.7, 36.0, 12030.0, 1.1, 13.2);
        primaryVrm->setTelemetry(3u, 850.0,   8.0,  6.8, 34.0, 12020.0, 0.7,  8.4);
        secVrm->setTelemetry(0u, 1050.0, 22.0, 23.1, 41.0, 12010.0, 2.2, 26.4);
        thirdVrm->setTelemetry(0u, 1100.0, 15.0, 16.5, 38.0, 12000.0, 1.5, 18.0);

        // Seed EC-RAM Bank 4 telemetry registers.
        ec->setBe16(4u, 0x1bu, 1250u); // Vout mV
        ec->setBe16(4u, 0x19u, 60u);   // Iout A
        ec->setBe16(4u, 0x1du, 75u);   // Pout W
        ec->setByte(4u, 0x18u, 48u);   // ADL 8-bit Temp C
        ec->setBe16(4u, 0x17u, 52u);   // VRM_ECRAM 16-bit Temp C

        const R9PanelLiveContext ctx = makeMockContext(ec, smbus, bus);
        R9D04VrmMonitorPanel panel(ctx);
        panel.setVrmControllerOverrides(primaryVrm, secVrm, thirdVrm, primaryVrm);
        panel.resize(900, 650);
        panel.show();

        // 1a. vrmread with checkvrm == 0 MUST fail with -ENODEV (never exit(0)).
        panel.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmRead);
        panel.findChild<QSpinBox *>(QStringLiteral("vrmCodeSpin"))->setValue(0);
        QVERIFY(!panel.pollOnce());
        QVERIFY(panel.statusText().contains(QStringLiteral("refused exit(0)")));

        // 1b. vrmread ADL EC-RAM synthetic input mode (code=3, isAdl=true).
        panel.findChild<QCheckBox *>(QStringLiteral("vrmAdlEcramCheck"))->setChecked(true);
        QCOMPARE(panel.findChild<QSpinBox *>(QStringLiteral("vrmCodeSpin"))->value(), 3);
        QVERIFY(panel.pollOnce());
        QCOMPARE(panel.resultsTable()->rowCount(), 1);
        QCOMPARE(panel.resultsTable()->item(0, 0)->text(), QStringLiteral("ADL_VRM_ECRAM"));
        QCOMPARE(panel.resultsTable()->item(0, 1)->text(), QStringLiteral("1250mv"));
        QCOMPARE(panel.resultsTable()->item(0, 5)->text(), QStringLiteral("12000mv"));

        // 1c. vrmread direct VRM controller mode.
        panel.findChild<QCheckBox *>(QStringLiteral("vrmAdlEcramCheck"))->setChecked(false);
        panel.findChild<QSpinBox *>(QStringLiteral("vrmCodeSpin"))->setValue(0x17);
        QVERIFY(panel.pollOnce());
        QCOMPARE(panel.resultsTable()->item(0, 1)->text(), QStringLiteral("1280mv"));

        // 2. vrmread-am5 (4 rails: VCore, VSOC, VMisc, VDDIO).
        panel.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmReadAm5);
        QVERIFY(panel.pollOnce());
        QCOMPARE(panel.resultsTable()->rowCount(), 4);
        QCOMPARE(panel.resultsTable()->item(0, 0)->text(), QStringLiteral("VCore"));
        QCOMPARE(panel.resultsTable()->item(1, 0)->text(), QStringLiteral("VSOC"));
        QCOMPARE(panel.resultsTable()->item(2, 0)->text(), QStringLiteral("VMisc"));
        QCOMPARE(panel.resultsTable()->item(3, 0)->text(), QStringLiteral("VDDIO"));

        // 3. vrmread-free (4-loop mode, 4 channels).
        panel.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmReadFree);
        panel.findChild<QSpinBox *>(QStringLiteral("vrmFreeChannelCountSpin"))->setValue(4);
        panel.findChild<QCheckBox *>(QStringLiteral("vrmFree4LoopCheck"))->setChecked(true);
        QVERIFY(panel.pollOnce());
        QCOMPARE(panel.resultsTable()->rowCount(), 4);
        QCOMPARE(panel.resultsTable()->item(3, 0)->text(), QStringLiteral("AuxRail"));

        // 4. vrmread-ecram (invalid rail rejected cleanly, valid rails show "--" for input metrics).
        panel.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmReadEcram);
        auto *railsEdit = panel.findChild<QLineEdit *>(QStringLiteral("vrmEcramRailsEdit"));
        const int ecReadsBeforeBad = ec->readCount;
        railsEdit->setText(QStringLiteral("bad_rail"));
        QVERIFY(!panel.pollOnce());
        QCOMPARE(ec->readCount, ecReadsBeforeBad);

        railsEdit->setText(QStringLiteral("0, 1"));
        QVERIFY(panel.pollOnce());
        QCOMPARE(panel.resultsTable()->rowCount(), 2);
        QCOMPARE(panel.resultsTable()->item(0, 4)->text(), QStringLiteral("52C"));
        QCOMPARE(panel.resultsTable()->item(0, 5)->text(), QStringLiteral("--"));

        // 5. vrmzenith (Core + SOC@0x44).
        panel.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmZenith);
        QVERIFY(panel.pollOnce());
        QCOMPARE(panel.resultsTable()->rowCount(), 2);
        QCOMPARE(panel.resultsTable()->item(0, 0)->text(), QStringLiteral("Core"));
        QCOMPARE(panel.resultsTable()->item(1, 0)->text(), QStringLiteral("SOC"));

        // Trend plot renders via pure QPainter.
        QVERIFY(panel.trendPlot()->seriesCount() >= 2);
        const QPixmap plotShot = panel.trendPlot()->grab();
        QVERIFY(!plotShot.isNull());
        QVERIFY(panel.trendPlot()->paintCount() >= 1u);

        // Export JSON & CSV cleanly to temporary files.
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        const QString jsonPath = tmpDir.filePath(QStringLiteral("vrm.json"));
        const QString csvPath = tmpDir.filePath(QStringLiteral("vrm.csv"));
        QVERIFY(panel.exportJson(jsonPath));
        QVERIFY(panel.exportCsv(csvPath));

        QString jsonOut;
        QVERIFY(r9ReadBoundedUtf8File(jsonPath, jsonOut));
        const QJsonDocument jdoc = QJsonDocument::fromJson(jsonOut.toUtf8());
        QVERIFY(jdoc.isArray());
        QCOMPARE(jdoc.array().size(), 2);

        QString csvOut;
        QVERIFY(r9ReadBoundedUtf8File(csvPath, csvOut));
        QVERIFY(csvOut.startsWith(QStringLiteral("Channel,Vout,Iout,Pout,Temp,Vin,Iin,Pin,Mode\n")));
        QVERIFY(csvOut.contains(QStringLiteral("Core,1280mv")));

        // Optional user-started poll timer starts, ticks, and stops cleanly.
        panel.findChild<QSpinBox *>(QStringLiteral("vrmPollIntervalSpin"))->setValue(100);
        const int histBefore = panel.historyPointCount();
        panel.startPolling();
        QVERIFY(panel.isPolling());
        QTRY_VERIFY_WITH_TIMEOUT(panel.historyPointCount() > histBefore, 1000);
        panel.stopPolling();
        QVERIFY(!panel.isPolling());

        panel.clearHistory();
        QCOMPARE(panel.historyPointCount(), 0);
        QCOMPARE(panel.trendPlot()->seriesCount(), 0);
    }

    void vrmMonitorOfflineCaptureReplay() {
        // Detached empty context: zero hardware transports bound!
        R9PanelLiveContext emptyCtx;
        emptyCtx.suppressDialogs = true;
        R9D04VrmMonitorPanel panel(emptyCtx);

        const QString canonicalVrmRead = QStringLiteral(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"vrmread\",\"pci_vendor\":32902,"
            "\"inputs\":{\"vout_mv\":1310,\"iout_a\":42,\"pout_w\":55,\"temp_c\":44}}");
        QVERIFY(panel.loadOfflineCaptureJson(canonicalVrmRead));
        QCOMPARE(panel.resultsTable()->rowCount(), 1);
        QCOMPARE(panel.resultsTable()->item(0, 1)->text(), QStringLiteral("1310mv"));
        QCOMPARE(panel.resultsTable()->item(0, 5)->text(), QStringLiteral("12000mv"));

        const QString multiSampleJson = QStringLiteral(
            "{\"mode\":\"vrmread-am5\",\"samples\":["
            "{\"name\":\"VCore\",\"vout_mv\":1220,\"iout_a\":50,\"pout_w\":61,\"temp_c\":45,\"vin_mv\":12000,\"iin_a\":5.5,\"pin_w\":66},"
            "{\"name\":\"VSOC\",\"vout_mv\":1150,\"iout_a\":18,\"pout_w\":20.7,\"temp_c\":39,\"vin_mv\":12000,\"iin_a\":1.9,\"pin_w\":22.8}"
            "]}");
        QVERIFY(panel.loadOfflineCaptureJson(multiSampleJson));
        QCOMPARE(panel.resultsTable()->rowCount(), 2);
        QCOMPARE(panel.currentMode(), R9D04VrmMonitorPanel::ModeVrmReadAm5);

        // Non-VRM capture rejected cleanly.
        const QString nonVrmCapture = QStringLiteral(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"vlatch-read\",\"pci_vendor\":32902,"
            "\"inputs\":{\"vmax_raw\":200,\"vmin_raw\":180}}");
        QVERIFY(!panel.loadOfflineCaptureJson(nonVrmCapture));
    }

    void tuningAsusVrmAndWriteGate() {
        auto ec = std::make_shared<MockEc>();
        auto smbus = std::make_shared<MockSmbus>();
        auto bus = std::make_shared<MockSioAndMsrBus>();
        auto vrm = std::make_shared<MockVrm>(R8VrmFamily::Vrm1356, 0x40u);
        vrm->regs[MockVrm::key(0u, VrmReg::kTargetVcore)] = 1240u;
        smbus->bytes[MockSmbus::key(Vrm1103::kAddrDramAb, 0x15u)] = 200u; // 1245 mV
        smbus->bytes[MockSmbus::key(Vrm1103::kAddrDramCd, 0x15u)] = 202u; // 1255 mV

        const R9PanelLiveContext ctx = makeMockContext(ec, smbus, bus);
        R9D04BoardVrmTuningPanel panel(ctx);
        panel.setVrmControllerOverrides(vrm);

        panel.findChild<QLineEdit *>(QStringLiteral("asusMoboEdit"))->setText(QStringLiteral("ROG ZENITH"));
        QVERIFY(panel.initAndReadAsusVrm());
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("asusVcoreReadout"))->text(), QStringLiteral("1240 mV"));
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("asusDramAbReadout"))->text(), QStringLiteral("1245 mV"));
        QVERIFY(!panel.findChild<QWidget *>(QStringLiteral("asusZenithGroup"))->isHidden());

        // Confirmation cancel blocks ALL hardware writes.
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        panel.findChild<QLineEdit *>(QStringLiteral("asusVcoreEdit"))->setText(QStringLiteral("1320"));
        QVERIFY(!panel.applyAsusVrmVcore());
        QCOMPARE(vrm->writeCount, 0);
        QVERIFY(panel.statusText().contains(QStringLiteral("Cancelled")));

        // Confirmed write executes cleanly.
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        QVERIFY(panel.applyAsusVrmVcore());
        QCOMPARE(vrm->regs[MockVrm::key(0u, VrmReg::kTargetVcore)], static_cast<std::uint32_t>(1320u));

        panel.findChild<QLineEdit *>(QStringLiteral("asusLoadlineEdit"))->setText(QStringLiteral("5"));
        QVERIFY(panel.applyAsusVrmLoadline());
        QCOMPARE(vrm->regs[MockVrm::key(0u, VrmReg::kLoadline)], static_cast<std::uint32_t>(5u));

        QVERIFY(panel.disableAsusVrmOcp());
        QCOMPARE(vrm->disableOcpCount, 1);

        panel.findChild<QLineEdit *>(QStringLiteral("asusDramAbEdit"))->setText(QStringLiteral("1400"));
        panel.findChild<QLineEdit *>(QStringLiteral("asusDramCdEdit"))->setText(QStringLiteral("1410"));
        QVERIFY(panel.applyAsusVrmZenithDramAb());
        QVERIFY(panel.applyAsusVrmZenithDramCd());
        QVERIFY(panel.maxAsusVrmZenithOcp());
        QVERIFY(smbus->writeCount >= 10);
    }

    void tuningVClampAndVLatch() {
        auto ec = std::make_shared<MockEc>();
        auto smbus = std::make_shared<MockSmbus>();
        auto bus = std::make_shared<MockSioAndMsrBus>();
        bus->msrRegs[0x1a2u] = static_cast<std::uint64_t>(100u) << 16; // TjMax=100C
        bus->msrRegs[0x19cu] = static_cast<std::uint64_t>(35u) << 16;  // Delta=35 -> 65C

        // Seed v_clamp2 Bank 3 + Bank 1 dynamic + VLatch Bank 1.
        ec->setBe16(3u, 0x38u, 224u); // 1400 mV VMax
        ec->setBe16(3u, 0x3au, 160u); // 1000 mV VMin
        ec->setByte(0u, 0xd6u, 0x20u);
        ec->setBe16(1u, 0x65u, 216u); // VLatch VMax = 1350 mV
        ec->setBe16(1u, 0x67u, 200u); // VLatch VMin = 1250 mV

        const R9PanelLiveContext ctx = makeMockContext(ec, smbus, bus);
        R9D04BoardVrmTuningPanel panel(ctx);
        panel.resize(900, 680);
        panel.show();

        QVERIFY(panel.readVClamp());
        QCOMPARE(panel.findChild<QLineEdit *>(QStringLiteral("vclampVMaxEdit"))->text(), QStringLiteral("1400"));
        QCOMPARE(panel.findChild<QLineEdit *>(QStringLiteral("vclampVMinEdit"))->text(), QStringLiteral("1000"));
        QVERIFY(panel.readVClampLiveTemp());
        QVERIFY(panel.findChild<QLabel *>(QStringLiteral("vclampTempPreviewLabel"))->text().contains(QStringLiteral("65 C")));

        // Render VClamp curve preview via QPainter.
        const QPixmap vcShot = panel.vclampCurvePlot()->grab();
        QVERIFY(!vcShot.isNull());
        QVERIFY(panel.vclampCurvePlot()->paintCount() >= 1u);

        // ARL v_clamp3 static apply: cancel blocks write, confirmed writes 0.25 mV/LSB!
        panel.findChild<QCheckBox *>(QStringLiteral("vclampArl3Check"))->setChecked(true);
        panel.findChild<QLineEdit *>(QStringLiteral("vclampVMinEdit"))->setText(QStringLiteral(""));
        panel.findChild<QLineEdit *>(QStringLiteral("vclampVMaxEdit"))->setText(QStringLiteral("1300.5"));

        const int ecWritesBefore = ec->writeCount;
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        QVERIFY(!panel.applyVClampStaticAction());
        QCOMPARE(ec->writeCount, ecWritesBefore);

        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        // BUG-05: v_clamp3 static apply disables dynamic first (clears EC[1,0x89] bit 0).
        ec->setByte(1u, 0x89u, 0x03u);
        QVERIFY(panel.applyVClampStaticAction());
        QCOMPARE(ec->getBe16(1u, 0x87u), static_cast<std::uint16_t>(5202u)); // 1300.5 * 4
        QCOMPARE(ec->getByte(1u, 0x89u), static_cast<std::uint8_t>(0x02u));

        // Dynamic VClamp apply (v_clamp3 sets 0x89 b0; v_clamp2 AMD 0x12 writes CO Mitigator & NEVER touches 0x9B!).
        panel.findChild<QSpinBox *>(QStringLiteral("vclampCeilColdSpin"))->setValue(30);
        panel.findChild<QSpinBox *>(QStringLiteral("vclampCeilHotSpin"))->setValue(80);
        QVERIFY(panel.applyVClampDynamicAction());

        panel.findChild<QCheckBox *>(QStringLiteral("vclampArl3Check"))->setChecked(false);
        panel.findChild<QCheckBox *>(QStringLiteral("vclampAmdCheck"))->setChecked(true);
        panel.findChild<QLineEdit *>(QStringLiteral("vclampCoMitigatorEdit"))->setText(QStringLiteral("125"));
        ec->setByte(1u, 0x9bu, 0xaau);
        ec->setBe16(3u, 0x3au, 0u);
        QVERIFY(panel.applyVClampDynamicAction());
        QCOMPARE(ec->getByte(1u, 0x9bu), static_cast<std::uint8_t>(0xaau));
        QCOMPARE(ec->getBe16(3u, 0x3au), static_cast<std::uint16_t>(20u)); // 125 / 6.25 (D04-03!)

        // VLatch read + gated start/stop.
        QVERIFY(panel.readVLatchOnce());
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("vlatchVMinLabel"))->text(), QStringLiteral("1250 mv"));
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("vlatchVMaxLabel"))->text(), QStringLiteral("1350 mv"));
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("vlatchPkToPkLabel"))->text(), QStringLiteral("100 mv"));

        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        QVERIFY(panel.startVLatch());
        QCOMPARE(ec->getByte(1u, 0x64u), static_cast<std::uint8_t>(1u));
        QVERIFY(panel.stopVLatch());
        QCOMPARE(ec->getByte(1u, 0x64u), static_cast<std::uint8_t>(0u));
    }

    void tuningDosHeavyDosRingDosDynEdc() {
        auto ec = std::make_shared<MockEc>();
        auto smbus = std::make_shared<MockSmbus>();
        auto bus = std::make_shared<MockSioAndMsrBus>();
        auto vrm = std::make_shared<MockVrm>();
        const R9PanelLiveContext ctx = makeMockContext(ec, smbus, bus);
        R9D04BoardVrmTuningPanel panel(ctx);
        panel.setVrmControllerOverrides(vrm);
        panel.setConfirmHook([](const QString &, const QString &) { return true; });

        // DOS
        panel.findChild<QSpinBox *>(QStringLiteral("dosCurrentSpin"))->setValue(75);
        panel.findChild<QSpinBox *>(QStringLiteral("dosTempSpin"))->setValue(82);
        panel.findChild<QSpinBox *>(QStringLiteral("dosHystSpin"))->setValue(4);
        QVERIFY(panel.applyDosAction());
        QCOMPARE(ec->getByte(1u, 0x80u), static_cast<std::uint8_t>(75u));
        QCOMPARE(ec->getByte(1u, 0x82u), static_cast<std::uint8_t>(1u)); // commit strobe
        QVERIFY(panel.readDosAction());

        // Heavy DOS
        panel.findChild<QSpinBox *>(QStringLiteral("heavyDosCurrentSpin"))->setValue(180);
        panel.findChild<QSpinBox *>(QStringLiteral("heavyDosTempSpin"))->setValue(88);
        panel.findChild<QSpinBox *>(QStringLiteral("heavyDosHystSpin"))->setValue(5);
        panel.findChild<QCheckBox *>(QStringLiteral("heavyDosDynCoCheck"))->setChecked(true);
        panel.findChild<QCheckBox *>(QStringLiteral("heavyDosPeakEnableCheck"))->setChecked(true);
        panel.findChild<QSpinBox *>(QStringLiteral("heavyDosPeakSpin"))->setValue(240);
        QVERIFY(panel.applyHeavyDosAction());
        QCOMPARE(ec->getBe16(1u, 0x7fu), static_cast<std::uint16_t>(180u));
        QCOMPARE(vrm->regs[MockVrm::key(0u, VrmReg::kOcpWarn)], static_cast<std::uint32_t>(240u));
        QVERIFY(panel.readHeavyDosAction());

        // Ring DOS ("default" sentinel for current skips EC[1,0x98]!)
        ec->setByte(1u, 0x98u, 0x5au);
        panel.findChild<QLineEdit *>(QStringLiteral("ringDosCurrentEdit"))->setText(QStringLiteral("default"));
        panel.findChild<QLineEdit *>(QStringLiteral("ringDosLowRatioEdit"))->setText(QStringLiteral("44"));
        panel.findChild<QLineEdit *>(QStringLiteral("ringDosHighRatioEdit"))->setText(QStringLiteral("49"));
        panel.findChild<QLineEdit *>(QStringLiteral("ringDosSleepThreadsEdit"))->setText(QStringLiteral("default"));
        panel.findChild<QLineEdit *>(QStringLiteral("ringDosLowMvEdit"))->setText(QStringLiteral("1150"));
        panel.findChild<QLineEdit *>(QStringLiteral("ringDosHighMvEdit"))->setText(QStringLiteral("1250"));
        QVERIFY(panel.applyRingDosAction());
        QCOMPARE(ec->getByte(1u, 0x98u), static_cast<std::uint8_t>(0x5au)); // untouched!
        QCOMPARE(ec->getByte(1u, 0x99u), static_cast<std::uint8_t>(44u));
        QCOMPARE(ec->getBe16(1u, 0x9du), static_cast<std::uint16_t>(1150u));
        QVERIFY(panel.readRingDosAction());

        // Dyn EDC (Action 10 = CCD priority +224 bias!)
        panel.findChild<QSpinBox *>(QStringLiteral("dynEdcSlotSpin"))->setValue(1);
        panel.findChild<QCheckBox *>(QStringLiteral("dynEdcEnableCheck"))->setChecked(true);
        panel.findChild<QSpinBox *>(QStringLiteral("dynEdcCondSpin"))->setValue(2);
        panel.findChild<QSpinBox *>(QStringLiteral("dynEdcActionSpin"))->setValue(10);
        panel.findChild<QSpinBox *>(QStringLiteral("dynEdcT1Spin"))->setValue(50);
        panel.findChild<QSpinBox *>(QStringLiteral("dynEdcT2Spin"))->setValue(75);
        panel.findChild<QSpinBox *>(QStringLiteral("dynEdcV1Spin"))->setValue(-20);
        panel.findChild<QSpinBox *>(QStringLiteral("dynEdcV2Spin"))->setValue(0);
        panel.findChild<QSpinBox *>(QStringLiteral("dynEdcV3Spin"))->setValue(15);
        QVERIFY(panel.applyDynEdcAction());
        QCOMPARE(ec->getBe16(1u, 0xd0u), static_cast<std::uint16_t>(204u)); // -20 + 224
        QVERIFY(panel.readDynEdcAction());
        QCOMPARE(panel.findChild<QSpinBox *>(QStringLiteral("dynEdcV1Spin"))->value(), -20);
    }

    void tuningFanControlCurvePlotAndCsv() {
        auto ec = std::make_shared<MockEc>();
        auto smbus = std::make_shared<MockSmbus>();
        auto bus = std::make_shared<MockSioAndMsrBus>();

        // BUG-01 ELF parity: Seed Bank 0x02 (Channel 1 = CPU_FAN) + Bank 0 live duty/temp & Bank 4 RPM.
        bus->setHwm(0x02u, 0x02u, 0x40u); // mode 4 (SmartFan IV)
        bus->setHwm(0x02u, 0x09u, 150u);  // manual duty
        bus->setHwm(0x00u, 0x03u, 128u);  // live duty ~50.2% (Bank 0 reg 0x03 for Ch1)
        bus->setHwm(0x02u, 0x21u, 35u);
        bus->setHwm(0x02u, 0x22u, 55u);
        bus->setHwm(0x02u, 0x23u, 75u);
        bus->setHwm(0x02u, 0x24u, 90u);
        bus->setHwm(0x02u, 0x27u, 70u);
        bus->setHwm(0x02u, 0x28u, 130u);
        bus->setHwm(0x02u, 0x29u, 200u);
        bus->setHwm(0x02u, 0x2au, 255u);
        bus->setHwm(0x02u, 0x35u, 95u);   // critTemp (Bank 0x02 reg 0x35)
        bus->setHwm(0x02u, 0x66u, 0x93u); // stepUpVal=9 [7:4], stepDownVal=3 [3:0]
        bus->setHwm(0x04u, 0xc2u, 0x05u); // CPU_FAN RPM = 0x05DC = 1500
        bus->setHwm(0x04u, 0xc3u, 0xdcu);
        bus->setHwm(0x00u, 0x75u, 49u);   // live temp 49 C (Bank 0 reg 0x75 for Ch1)

        const R9PanelLiveContext ctx = makeMockContext(ec, smbus, bus);
        R9D04BoardVrmTuningPanel panel(ctx);
        panel.resize(900, 680);
        panel.show();

        // Probe SIO (verifies vendor 0xA3 and balanced 0xAA exit).
        QVERIFY(panel.probeFanSio());
        QCOMPARE(bus->efExitCount, bus->efEnterCount / 2);

        // Select Channel 1 (CPU_FAN) and read.
        panel.findChild<QComboBox *>(QStringLiteral("fanChannelCombo"))->setCurrentIndex(1);
        QVERIFY(panel.readFanChannelAction());
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("fanLiveRpmLabel"))->text(), QStringLiteral("1500 RPM"));
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("fanLiveTempLabel"))->text(), QStringLiteral("49 C"));

        // Fan curve plot renders via QPainter.
        const QPixmap fanShot = panel.fanCurvePlot()->grab();
        QVERIFY(!fanShot.isNull());
        QVERIFY(panel.fanCurvePlot()->paintCount() >= 1u);

        // Cancel blocks fan-apply (0 HWM writes).
        const int hwmWritesBeforeCancel = bus->hwmWriteCount;
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        QVERIFY(!panel.applyFanChannelAction());
        QCOMPARE(bus->hwmWriteCount, hwmWritesBeforeCancel);

        // Confirmed fan-apply in mode 4 writes safe mode register (0x02, NOT 0x1f!) and preserves manual duty 0x09 (D04-02)!
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        panel.findChild<QSpinBox *>(QStringLiteral("fanModeSpin"))->setValue(4);
        panel.findChild<QSpinBox *>(QStringLiteral("fanManualDutySpin"))->setValue(200);
        panel.findChild<QSpinBox *>(QStringLiteral("fanStepUpTimeSpin"))->setValue(0);
        panel.findChild<QSpinBox *>(QStringLiteral("fanStepDownTimeSpin"))->setValue(255);
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("fanStepUpSpeedPctLabel"))->text(), QStringLiteral("100%"));
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("fanStepDownSpeedPctLabel"))->text(), QStringLiteral("0%"));
        QVERIFY(panel.applyFanChannelAction());
        QCOMPARE(bus->getHwm(0x02u, 0x09u), static_cast<std::uint8_t>(150u)); // untouched when mode != 0!
        QCOMPARE(static_cast<std::uint8_t>(bus->getHwm(0x02u, 0x02u) >> 4), static_cast<std::uint8_t>(4u));
        QCOMPARE(bus->getHwm(0x02u, 0x35u), static_cast<std::uint8_t>(95u));
        QCOMPARE(bus->getHwm(0x02u, 0x66u), static_cast<std::uint8_t>(0x93u));

        // Confirmed fan-apply in mode 0 writes manual duty 0x09!
        panel.findChild<QSpinBox *>(QStringLiteral("fanModeSpin"))->setValue(0);
        panel.findChild<QCheckBox *>(QStringLiteral("fanSmartFan4Check"))->setChecked(false);
        QVERIFY(panel.applyFanChannelAction());
        QCOMPARE(bus->getHwm(0x02u, 0x09u), static_cast<std::uint8_t>(200u));
        QCOMPARE(static_cast<std::uint8_t>(bus->getHwm(0x02u, 0x02u) >> 4), static_cast<std::uint8_t>(0u));

        // 7x24 .fan CSV round-trip save/load (import performs ZERO hardware writes).
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        const QString fanPath = tmpDir.filePath(QStringLiteral("curve.fan"));
        QVERIFY(panel.saveFanProfileCsvFile(fanPath));
        const int hwmWritesBeforeImport = bus->hwmWriteCount;
        QVERIFY(panel.loadFanProfileCsvFile(fanPath));
        QCOMPARE(bus->hwmWriteCount, hwmWritesBeforeImport);

        // Confirmed apply of 7-channel CSV.
        QVERIFY(panel.applyFanProfileCsvAction());
        QVERIFY(bus->hwmWriteCount > hwmWritesBeforeImport);
    }

    void tuningAdlArlNvlMbAndOfflineCaptures() {
        auto ec = std::make_shared<MockEc>();
        auto smbus = std::make_shared<MockSmbus>();
        auto bus = std::make_shared<MockSioAndMsrBus>();
        auto vrm1 = std::make_shared<MockVrm>(R8VrmFamily::Vrm1356, 0x40u);
        auto vrm2 = std::make_shared<MockVrm>(R8VrmFamily::Vrm2901, 0x48u);
        auto vrm3 = std::make_shared<MockVrm>(R8VrmFamily::Vrm2901, 0x4cu);

        vrm1->regs[MockVrm::key(0u, VrmReg::kTargetVcore)] = 1260u;
        vrm1->regs[MockVrm::key(0u, VrmReg::kLoadline)] = 4u;
        vrm1->regs[MockVrm::key(0u, VrmReg::kOcpLimit)] = 300u;
        vrm2->regs[MockVrm::key(1u, VrmReg::kTargetVcore)] = 1150u;
        vrm3->regs[MockVrm::key(0u, VrmReg::kTargetVcore)] = 780u;

        // Seed NVL 0x40:0x39 == 0x8469 (hide-6 quiet rails!) & cascaded 1.8V_SOC.
        smbus->words[MockSmbus::key(0x40u, 0x39u)] = 0x8469u;
        smbus->bytes[MockSmbus::key(0x20u, 3u)] = 0x6eu; // 2900 mV
        smbus->bytes[MockSmbus::key(0x22u, 2u)] = 0x14u; // +200 mV -> 3100 mV

        const R9PanelLiveContext ctx = makeMockContext(ec, smbus, bus);
        R9D04BoardVrmTuningPanel panel(ctx);
        panel.setVrmControllerOverrides(vrm1, vrm2, vrm3);
        panel.setConfirmHook([](const QString &, const QString &) { return true; });

        // 10. ADL MB: TX VDDQ visibility toggles with board kind.
        auto *adlCombo = panel.findChild<QComboBox *>(QStringLiteral("adlBoardKindCombo"));
        adlCombo->setCurrentIndex(0); // MAXIMUS
        QVERIFY(!panel.findChild<QLineEdit *>(QStringLiteral("adlRailEdit_8"))->isHidden());
        adlCombo->setCurrentIndex(2); // PRIME
        QVERIFY(panel.findChild<QLineEdit *>(QStringLiteral("adlRailEdit_8"))->isHidden());
        adlCombo->setCurrentIndex(0);
        QVERIFY(panel.readAdlMbAction());
        panel.findChild<QLineEdit *>(QStringLiteral("adlRailEdit_0"))->setText(QStringLiteral("1300"));
        QVERIFY(panel.applyAdlMbVoltagesAction());
        QCOMPARE(vrm1->regs[MockVrm::key(0u, VrmReg::kTargetVcore)], static_cast<std::uint32_t>(1300u));
        panel.findChild<QLineEdit *>(QStringLiteral("adlTuningEdit_0"))->setText(QStringLiteral("6"));
        QVERIFY(panel.applyAdlMbTuningAction());

        // 11. ARL MB: Safe mode writes 1.8V_SOC to (0x20, 3), NOT (0x20, 1) MC Volt!
        smbus->bytes[MockSmbus::key(0x20u, 1u)] = 0x05u; // MC Volt sentinel
        QVERIFY(panel.readArlMbAction());
        panel.findChild<QLineEdit *>(QStringLiteral("arlRailEdit_4"))->setText(QStringLiteral("1850"));
        QVERIFY(panel.applyArlMbVoltagesAction());
        QCOMPARE(smbus->bytes[MockSmbus::key(0x20u, 3u)], static_cast<std::uint8_t>(5u));
        QCOMPARE(smbus->bytes[MockSmbus::key(0x20u, 1u)], static_cast<std::uint8_t>(0x05u)); // untouched!
        panel.findChild<QLineEdit *>(QStringLiteral("arlTuningEdit_1"))->setText(QStringLiteral("5"));
        QVERIFY(panel.applyArlMbTuningAction());

        // 12. NVL MB: Probe 0x8469 hides all 6 quiet rail widgets & keeps EC arbitration balanced!
        panel.findChild<QSpinBox *>(QStringLiteral("nvlCheckVrmSpin"))->setValue(0x16);
        QVERIFY(panel.probeNvlMbAction());
        QVERIFY(panel.lastNvlProbe().hideQuietRails);
        QCOMPARE(ec->stopCount, ec->startCount);
        QVERIFY(panel.findChild<QLabel *>(QStringLiteral("label_24"))->isHidden());
        QVERIFY(panel.findChild<QLabel *>(QStringLiteral("label_25"))->isHidden());
        QVERIFY(panel.findChild<QLineEdit *>(QStringLiteral("lineEdit_12"))->isHidden());
        QVERIFY(panel.findChild<QLabel *>(QStringLiteral("label_37"))->isHidden());
        QVERIFY(panel.findChild<QLabel *>(QStringLiteral("label_38"))->isHidden());
        QVERIFY(panel.findChild<QLineEdit *>(QStringLiteral("lineEdit_18"))->isHidden());

        // Cascaded 1.8V_SOC readback.
        smbus->bytes[MockSmbus::key(0x20u, 3u)] = 0x6eu;
        smbus->pagedBytes[MockSmbus::pkey(0x20u, 0u, 3u)] = 0x6eu;
        smbus->bytes[MockSmbus::key(0x22u, 2u)] = 0x14u;
        smbus->pagedBytes[MockSmbus::pkey(0x22u, 0u, 2u)] = 0x14u;
        QVERIFY(panel.readNvlCascaded1v8SocAction());
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("nvlCascaded1v8SocLabel"))->text(),
                 QStringLiteral("3100 mV"));

        // NVL VRM1356 VCore write issues wr_svid_cmd(0, 0x33, 0)!
        panel.findChild<QSpinBox *>(QStringLiteral("nvlCheckVrmSpin"))->setValue(0x15);
        QVERIFY(panel.probeNvlMbAction()); // clears isVrm0xb56 & un-hides quiet rails
        QVERIFY(!panel.findChild<QLineEdit *>(QStringLiteral("lineEdit_12"))->isHidden());
        panel.findChild<QLineEdit *>(QStringLiteral("nvlRailEdit_0"))->setText(QStringLiteral("1340"));
        QVERIFY(panel.applyNvlMbVoltagesAction());
        QVERIFY(!vrm1->svidCmds.empty());
        QCOMPARE(vrm1->svidCmds.back(), static_cast<std::uint32_t>(0x003300u));

        // NVL Tuning, VLimits, .vro save/load, Tuners & VRM1356 module.
        panel.findChild<QLineEdit *>(QStringLiteral("nvlTuningEdit_1"))->setText(QStringLiteral("4"));
        QVERIFY(panel.applyNvlMbTuningAction());
        panel.findChild<QLineEdit *>(QStringLiteral("nvlVMaxEdit"))->setText(QStringLiteral("1550"));
        panel.findChild<QLineEdit *>(QStringLiteral("nvlVMinEdit"))->setText(QStringLiteral("600"));
        QVERIFY(panel.applyNvlMbVLimitsAction());

        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        const QString vroPath = tmpDir.filePath(QStringLiteral("nvl.vro"));
        QVERIFY(panel.saveNvlVroFile(vroPath));
        QVERIFY(panel.loadNvlVroFile(vroPath));

        QVERIFY(panel.readNvlTunersAction());
        QVERIFY(panel.applyNvlTunersAction());
        QVERIFY(panel.readNvlVrmModuleAction());
        QVERIFY(panel.applyNvlVrmModuleAction());

        // Offline capture JSON load & export (zero hardware writes!).
        const int ecWritesBeforeOff = ec->writeCount;
        const int smbWritesBeforeOff = smbus->writeCount;
        const QString nvlCapture = QStringLiteral(
            "{\"schema\":1,\"board\":\"nvl\",\"action\":\"nvl-mb\",\"pci_vendor\":32902,"
            "\"inputs\":{\"checkvrm\":22,\"word_0x39\":33897}}");
        QVERIFY(panel.loadOfflineCaptureJson(nvlCapture));
        QCOMPARE(ec->writeCount, ecWritesBeforeOff);
        QCOMPARE(smbus->writeCount, smbWritesBeforeOff);
        QCOMPARE(panel.captureTable()->rowCount(), 2);
        QVERIFY(panel.findChild<QLineEdit *>(QStringLiteral("lineEdit_12"))->isHidden());

        const QString capJsonPath = tmpDir.filePath(QStringLiteral("cap.json"));
        const QString capCsvPath = tmpDir.filePath(QStringLiteral("cap.csv"));
        QVERIFY(panel.exportCaptureJson(capJsonPath));
        QVERIFY(panel.exportCaptureCsv(capCsvPath));
    }

    void liveFactoryBridgeWithoutOverrides() {
        auto ec = std::make_shared<MockEc>();
        auto smbus = std::make_shared<MockSmbus>();
        auto bus = std::make_shared<MockSioAndMsrBus>();

        // Seed real PMBus telemetry on 0x40 page 0 for live factory R8Vrm3701 + D04LiveVrmAdapter.
        smbus->pagedWords[MockSmbus::pkey(0x40u, 0u, 0x8bu)] = 201u; // Vout = 201*5 + 245 = 1250 mV
        smbus->pagedWords[MockSmbus::pkey(0x40u, 0u, 0x8cu)] = 45u;  // Iout LINEAR11 (exp=0, mant=45) = 45 A
        smbus->pagedWords[MockSmbus::pkey(0x40u, 0u, 0x96u)] = 112u; // Pout = 112 * 0.5 = 56 W
        smbus->pagedWords[MockSmbus::pkey(0x40u, 0u, 0x8du)] = 44u;  // Temp = 44 C
        smbus->pagedWords[MockSmbus::pkey(0x40u, 0u, 0x88u)] = 375u; // Vin = 375 * 32 = 12000 mV
        smbus->pagedWords[MockSmbus::pkey(0x40u, 0u, 0x89u)] = 5u;   // Iin = 5 A
        smbus->pagedWords[MockSmbus::pkey(0x40u, 0u, 0x97u)] = 124u; // Pin = 124 * 0.5 = 62 W

        const R9PanelLiveContext ctx = makeMockContext(ec, smbus, bus);

        // 1. Live Monitor WITHOUT setVrmControllerOverrides(): verifies scaledValue & EC arbitration!
        R9D04VrmMonitorPanel monPanel(ctx);
        monPanel.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmRead);
        monPanel.findChild<QSpinBox *>(QStringLiteral("vrmCodeSpin"))->setValue(0x17);
        QVERIFY(monPanel.pollOnce());
        QCOMPARE(monPanel.resultsTable()->rowCount(), 1);
        QCOMPARE(monPanel.resultsTable()->item(0, 1)->text(), QStringLiteral("1250mv"));
        QCOMPARE(monPanel.resultsTable()->item(0, 2)->text(), QStringLiteral("45A"));
        QCOMPARE(monPanel.resultsTable()->item(0, 3)->text(), QStringLiteral("56w"));
        QCOMPARE(monPanel.resultsTable()->item(0, 4)->text(), QStringLiteral("44C"));
        QCOMPARE(monPanel.resultsTable()->item(0, 5)->text(), QStringLiteral("12000mv"));
        QVERIFY(ec->stopCount > 0);
        QCOMPARE(ec->stopCount, ec->startCount);

        // 2. Strix Halo vs NVL probeVrmCode() parity.
        smbus->probes[0x42u] = R8BusProbeStatus::Hit;
        monPanel.findChild<QCheckBox *>(QStringLiteral("vrmProbeStrixHaloCheck"))->setChecked(true);
        monPanel.findChild<QLineEdit *>(QStringLiteral("vrmProbeMoboEdit"))->setText(QStringLiteral("Pro WS TRX"));
        QVERIFY(monPanel.probeVrmCode());
        QCOMPARE(monPanel.findChild<QSpinBox *>(QStringLiteral("vrmCodeSpin"))->value(), 0x18);
        QVERIFY(monPanel.statusText().contains(QStringLiteral("Strix Halo")));
        QCOMPARE(ec->stopCount, ec->startCount);

        smbus->probes[0x40u] = R8BusProbeStatus::Hit;
        smbus->pagedWords[MockSmbus::pkey(0x40u, 0u, 0x99u)] = 0x5254u; // vrm3701 MFR_ID
        monPanel.findChild<QCheckBox *>(QStringLiteral("vrmProbeStrixHaloCheck"))->setChecked(false);
        QVERIFY(monPanel.probeVrmCode());
        QCOMPARE(monPanel.findChild<QSpinBox *>(QStringLiteral("vrmCodeSpin"))->value(), 0x17);
        QVERIFY(monPanel.statusText().contains(QStringLiteral("NVL")));
        QCOMPARE(ec->stopCount, ec->startCount);

        // 3. Live Tuning WITHOUT setVrmControllerOverrides():
        //    - asusvrm (0x17 -> live R8Vrm3701 via D04LiveVrmAdapter) MUST encode VID (201, NOT 1250!)
        //    - loadline writes real Vrm3701 page 0x51 reg 0x02 (0x0060 for LL=4, NOT virtual 0x00e0!)
        R9D04BoardVrmTuningPanel tunePanel(ctx);
        tunePanel.setConfirmHook([](const QString &, const QString &) { return true; });
        tunePanel.findChild<QSpinBox *>(QStringLiteral("asusVrmCodeSpin"))->setValue(0x17);
        tunePanel.findChild<QLineEdit *>(QStringLiteral("asusVcoreEdit"))->setText(QStringLiteral("1250"));
        QVERIFY(tunePanel.applyAsusVrmVcore());
        QCOMPARE(smbus->pagedWords[MockSmbus::pkey(0x40u, 0u, 0x21u)], static_cast<std::uint16_t>(201u));
        QVERIFY((smbus->pagedWords[MockSmbus::pkey(0x40u, 0u, 0xcfu)] & 0x0800u) != 0u);
        QCOMPARE(ec->stopCount, ec->startCount);

        QVERIFY(tunePanel.initAndReadAsusVrm());
        QCOMPARE(tunePanel.findChild<QLabel *>(QStringLiteral("asusVcoreReadout"))->text(),
                 QStringLiteral("1250 mV"));

        tunePanel.findChild<QLineEdit *>(QStringLiteral("asusLoadlineEdit"))->setText(QStringLiteral("4"));
        QVERIFY(tunePanel.applyAsusVrmLoadline());
        QCOMPARE(smbus->pagedWords[MockSmbus::pkey(0x40u, 0x51u, 0x02u)], static_cast<std::uint16_t>(0x0060u));
        QCOMPARE(ec->stopCount, ec->startCount);

        // 4. Live NVL VRM1356 Module WITHOUT overrides: readDword/writeDword bridge 0xcd/0xce MFR blocks!
        smbus->pagedWords[MockSmbus::pkey(0x40u, 0u, 0x2bu)] = 550u;
        smbus->pagedWords[MockSmbus::pkey(0x40u, 0u, 0x24u)] = 1550u;
        smbus->mfrDwords[MockSmbus::mfrKey(0x40u, VrmReg::kMfrGamerLl)] = 51u;
        smbus->mfrDwords[MockSmbus::mfrKey(0x40u, VrmReg::kMfrIoutScale)] = 2u;
        smbus->mfrDwords[MockSmbus::mfrKey(0x40u, VrmReg::kMfrTempScale)] = 1u;
        smbus->mfrDwords[MockSmbus::mfrKey(0x40u, VrmReg::kMfrSlewRate)] = 0x35u;
        QVERIFY(tunePanel.readNvlVrmModuleAction());
        QVERIFY(smbus->mfrBlockReadCount >= 4);
        QVERIFY(tunePanel.applyNvlVrmModuleAction());
        QVERIFY(smbus->mfrBlockWriteCount >= 4);
        QCOMPARE(smbus->mfrDwords[MockSmbus::mfrKey(0x40u, VrmReg::kMfrIoutScale)], static_cast<std::uint32_t>(2u));
        QCOMPARE(ec->stopCount, ec->startCount);
    }

    void vrmMonitorAutoProbeAm5Asp2206() {
        auto ec = std::make_shared<MockEc>();
        auto smbus = std::make_shared<MockSmbus>();
        auto bus = std::make_shared<MockSioAndMsrBus>();

        // Seed AMD AM5 host (1022:14d8) + ASP2206 @ EC-SMB 0x86 with live 9950X3D2 readings:
        //   Page 0 VCore: Vout=1257.8125mV (0x0284), Iout=40.5A, Pout=0x1819 (50W), Temp=29C, Vin=12250mV
        //   Page 1 VSOC:  Vout=1257.8125mV (0x0284), Iout=13.375A, Pout=0x1821 (16.5W!), Temp=30C
        bus->pci000Id = 0x14d81022u;
        smbus->probes[0x86u] = R8BusProbeStatus::Hit;
        smbus->pagedBlocks[MockSmbus::pkey(0x86u, 0u, 0x99u)] = 0x02u;
        smbus->pagedBytes[MockSmbus::pkey(0x86u, 0u, 0x20u)] = 0x17u; // exp = -9

        smbus->pagedWords[MockSmbus::pkey(0x86u, 0u, 0x8bu)] = 0x0284u;
        smbus->pagedWords[MockSmbus::pkey(0x86u, 0u, 0x8cu)] = static_cast<std::uint16_t>((29u << 11) | 324u);
        smbus->pagedWords[MockSmbus::pkey(0x86u, 0u, 0x96u)] = 0x1819u;
        smbus->pagedWords[MockSmbus::pkey(0x86u, 0u, 0x8du)] = 29u;
        smbus->pagedWords[MockSmbus::pkey(0x86u, 0u, 0x88u)] = static_cast<std::uint16_t>((28u << 11) | 196u);
        smbus->pagedWords[MockSmbus::pkey(0x86u, 0u, 0x8eu)] = 0xe8a3u; // MP2857 20.375 A Linear11
        smbus->pagedWords[MockSmbus::pkey(0x86u, 0u, 0x93u)] = 0x181fu; // MP2857 248.0 W Linear11
        smbus->pagedWords[MockSmbus::pkey(0x86u, 0u, 0x89u)] = 0xe801u; // noise floor 0.125 A
        smbus->pagedWords[MockSmbus::pkey(0x86u, 0u, 0x97u)] = 0x0002u; // noise floor 2.0 W

        smbus->pagedWords[MockSmbus::pkey(0x86u, 1u, 0x8bu)] = 0x0284u;
        smbus->pagedWords[MockSmbus::pkey(0x86u, 1u, 0x8cu)] = static_cast<std::uint16_t>((29u << 11) | 107u);
        smbus->pagedWords[MockSmbus::pkey(0x86u, 1u, 0x96u)] = 0x1821u;
        smbus->pagedWords[MockSmbus::pkey(0x86u, 1u, 0x8du)] = 30u;

        const R9PanelLiveContext ctx = makeMockContext(ec, smbus, bus);
        R9D04VrmMonitorPanel monPanel(ctx);

        // Zero hardware I/O in constructor and mode switch!
        QCOMPARE(ec->readCount, 0);
        QCOMPARE(ec->writeCount, 0);
        QCOMPARE(smbus->probeCount, 0);
        QCOMPARE(smbus->readCount, 0);
        monPanel.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmReadAm5);
        QCOMPARE(smbus->probeCount, 0);
        QCOMPARE(smbus->readCount, 0);

        // First pollOnce() WITHOUT clicking Probe VRM auto-probes ASP2206 (0x0e / TypeVrm2206)!
        QVERIFY(monPanel.pollOnce());
        QCOMPARE(monPanel.findChild<QSpinBox *>(QStringLiteral("vrmCodeSpin"))->value(), 0x0e);
        QCOMPARE(monPanel.findChild<QComboBox *>(QStringLiteral("vrmTypeCombo"))->currentData().toInt(),
                 static_cast<int>(R8VrmFactory::TypeVrm2206));
        QCOMPARE(monPanel.resultsTable()->rowCount(), 4);
        QCOMPARE(monPanel.resultsTable()->item(0, 0)->text(), QStringLiteral("VCore"));
        QCOMPARE(monPanel.resultsTable()->item(0, 3)->text(), QStringLiteral("50w"));
        QCOMPARE(monPanel.resultsTable()->item(0, 6)->text(), QStringLiteral("20.375A"));
        QCOMPARE(monPanel.resultsTable()->item(0, 7)->text(), QStringLiteral("248w"));
        QCOMPARE(monPanel.resultsTable()->item(1, 0)->text(), QStringLiteral("VSOC"));
        QCOMPARE(monPanel.resultsTable()->item(1, 3)->text(), QStringLiteral("16.5w"));
        QVERIFY(ec->stopCount > 0);
        QCOMPARE(ec->stopCount, ec->startCount);

        // G11: Switching vrmExecModeCombo to FaithfulElfReplay exposes raw ELF quirks (264 W VSOC, 163 A / 31 W).
        auto *execCombo = monPanel.findChild<QComboBox *>(QStringLiteral("vrmExecModeCombo"));
        QVERIFY(execCombo != nullptr);
        QCOMPARE(execCombo->currentIndex(), 0);
        execCombo->setCurrentIndex(1);
        QVERIFY(monPanel.pollOnce());
        QVERIFY(monPanel.resultsTable()->item(0, 6)->text().startsWith(QStringLiteral("163")));
        QVERIFY(monPanel.resultsTable()->item(0, 7)->text().startsWith(QStringLiteral("31")));
        QVERIFY(monPanel.resultsTable()->item(1, 3)->text().startsWith(QStringLiteral("264")));
        QVERIFY(monPanel.resultsTable()->item(0, 8)->text().contains(QStringLiteral("[replay]")));
        execCombo->setCurrentIndex(0);

        // Second pollOnce() does NOT re-run checkVrm() (only probes optional AM5 VMisc/VDDIO rails).
        const int probesAfterFirst = smbus->probeCount;
        QVERIFY(monPanel.pollOnce());
        QVERIFY(smbus->probeCount - probesAfterFirst <= 3); // 0xc2, 0x1c, 0xc0 in VrmReadAm5View::init only
        QCOMPARE(ec->stopCount, ec->startCount);

        // R15: ModeVrmReadFree auto-probe on AMD AM5 ASP2206 (0 ctor I/O -> detects 0x0e/TypeVrm2206, 20.375A/248w).
        {
            R9D04VrmMonitorPanel freePanel(ctx);
            const int smbusBefore = smbus->readCount;
            freePanel.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmReadFree);
            QCOMPARE(smbus->readCount, smbusBefore);
            QVERIFY(freePanel.pollOnce());
            QCOMPARE(freePanel.findChild<QSpinBox *>(QStringLiteral("vrmCodeSpin"))->value(), 0x0e);
            QCOMPARE(freePanel.resultsTable()->rowCount(), 2);
            QCOMPARE(freePanel.resultsTable()->item(0, 0)->text(), QStringLiteral("VCore"));
            QCOMPARE(freePanel.resultsTable()->item(0, 6)->text(), QStringLiteral("20.375A"));
            QCOMPARE(freePanel.resultsTable()->item(0, 7)->text(), QStringLiteral("248w"));
            QCOMPARE(freePanel.resultsTable()->item(1, 0)->text(), QStringLiteral("VSOC"));
            QCOMPARE(freePanel.resultsTable()->item(1, 3)->text(), QStringLiteral("16.5w"));
        }

        // R15: ModeVrmReadFree probe miss -> clean -ENODEV banner, ZERO blind 0x40 telemetry reads!
        {
            auto emptySmb = std::make_shared<MockSmbus>();
            const R9PanelLiveContext missCtx = makeMockContext(ec, emptySmb, bus);
            R9D04VrmMonitorPanel missPanel(missCtx);
            missPanel.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmReadFree);
            QVERIFY(!missPanel.pollOnce());
            QVERIFY(missPanel.statusText().contains(QStringLiteral("-ENODEV")));
            QCOMPARE(emptySmb->readCount, 0);
            // Retry still fails cleanly instead of falling through to 0x40.
            QVERIFY(!missPanel.pollOnce());
            QCOMPARE(emptySmb->readCount, 0);
        }

        // R15: ModeVrmReadEcram ASP2206 Bank 4 pout_w modular unwrap (SafeHardwareWrite vs FaithfulElfReplay vs Intel).
        {
            ec->setBank4Rail(0u, 64u, 176u, 1199u, 80u);
            ec->setBank4Rail(1u, 34u, 12u, 1253u, 248u);
            R9D04VrmMonitorPanel ecramPanel(ctx);
            ecramPanel.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmReadEcram);
            ecramPanel.findChild<QLineEdit *>(QStringLiteral("vrmEcramRailsEdit"))->setText(QStringLiteral("0,1"));
            QVERIFY(ecramPanel.pollOnce());
            QCOMPARE(ecramPanel.resultsTable()->item(0, 3)->text(), QStringLiteral("212w"));
            QCOMPARE(ecramPanel.resultsTable()->item(1, 3)->text(), QStringLiteral("15.5w"));

            ec->setBank4Rail(1u, 35u, 12u, 1253u, 0u);
            QVERIFY(ecramPanel.pollOnce());
            QCOMPARE(ecramPanel.resultsTable()->item(1, 3)->text(), QStringLiteral("16w"));

            ecramPanel.findChild<QComboBox *>(QStringLiteral("vrmExecModeCombo"))->setCurrentIndex(1);
            QVERIFY(ecramPanel.pollOnce());
            QVERIFY(ecramPanel.resultsTable()->item(0, 3)->text().startsWith(QStringLiteral("80")));
            QVERIFY(ecramPanel.resultsTable()->item(1, 3)->text().startsWith(QStringLiteral("0")));

            // Intel host leaves raw BE16 untouched.
            bus->pci000Id = 0x80861234u;
            R9D04VrmMonitorPanel intelEcramPanel(ctx);
            intelEcramPanel.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmReadEcram);
            intelEcramPanel.findChild<QLineEdit *>(QStringLiteral("vrmEcramRailsEdit"))->setText(QStringLiteral("0,1"));
            QVERIFY(intelEcramPanel.pollOnce());
            QCOMPARE(intelEcramPanel.resultsTable()->item(0, 3)->text(), QStringLiteral("80w"));
            QCOMPARE(intelEcramPanel.resultsTable()->item(1, 3)->text(), QStringLiteral("0w"));
            bus->pci000Id = 0x14d81022u;
        }

        // Manual vrmCodeSpin=0 selection is never overridden by auto-probe.
        R9D04VrmMonitorPanel manualPanel(ctx);
        manualPanel.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmRead);
        manualPanel.findChild<QSpinBox *>(QStringLiteral("vrmCodeSpin"))->setValue(0);
        QVERIFY(!manualPanel.pollOnce());
        QCOMPARE(manualPanel.findChild<QSpinBox *>(QStringLiteral("vrmCodeSpin"))->value(), 0);
    }

    void tuningAmdAutoDetectFanReadAllAndIntelGuards() {
        auto ec = std::make_shared<MockEc>();
        auto smbus = std::make_shared<MockSmbus>();
        auto bus = std::make_shared<MockSioAndMsrBus>();
        bus->pci000Id = 0x14d81022u;
        bus->cpuidVendor = "AuthenticAMD";

        // Seed ASP2206 @ 0x86 (VOUT_CMD 0x21 = 201 -> 1250 mV) and AMD Bank 3 VClamp (0x36/37 = 480 -> 3000 mV).
        smbus->probes[0x86u] = R8BusProbeStatus::Hit;
        smbus->pagedBlocks[MockSmbus::pkey(0x86u, 0u, 0x99u)] = 0x02u;
        smbus->pagedWords[MockSmbus::pkey(0x86u, 0u, 0x21u)] = 201u;
        ec->setBe16(3u, 0x36u, 480u); // AMD VMax = 3000 mV
        ec->setBe16(3u, 0x38u, 160u); // AMD VMin = 1000 mV (Intel VMax = 1000 mV)
        ec->setBe16(3u, 0x3au, 16u);  // AMD CO   = 100 mV  (Intel VMin = 100 mV)

        // Seed distinct manual duties across all 7 Nuvoton SIO fan channels.
        const std::array<FanChannelInfo, 7> &ftbl = fanChannelTable();
        for (std::size_t ch = 0u; ch < 7u; ++ch) {
            bus->setHwm(ftbl[ch].bank, 0x09u, static_cast<std::uint8_t>(100u + ch * 15u));
            bus->setHwm(0x04u, ftbl[ch].rpmHiReg, 0x04u);
            bus->setHwm(0x04u, static_cast<std::uint8_t>(ftbl[ch].rpmHiReg + 1u), 0xb0u); // 1200 RPM
        }

        const R9PanelLiveContext ctx = makeMockContext(ec, smbus, bus);
        R9D04BoardVrmTuningPanel panel(ctx);
        panel.setConfirmHook([](const QString &, const QString &) { return true; });

        // Strictly zero hardware I/O in ctor on AMD host!
        QCOMPARE(ec->readCount, 0);
        QCOMPARE(ec->writeCount, 0);
        QCOMPARE(smbus->probeCount, 0);
        QCOMPARE(smbus->readCount, 0);
        QCOMPARE(bus->ioReadCount, 0);

        // G10: asusvrm auto-detects AMD + checkVrm() -> 0x0e and reads VCore=1250 mV!
        QVERIFY(panel.initAndReadAsusVrm());
        QVERIFY(panel.findChild<QCheckBox *>(QStringLiteral("asusAmdCheck"))->isChecked());
        QCOMPARE(panel.findChild<QSpinBox *>(QStringLiteral("asusVrmCodeSpin"))->value(), 0x0e);
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("asusVcoreReadout"))->text(), QStringLiteral("1250 mV"));

        // Explicit user uncheck of asusAmdCheck is respected!
        panel.findChild<QCheckBox *>(QStringLiteral("asusAmdCheck"))->setChecked(false);
        QVERIFY(panel.initAndReadAsusVrm());
        QVERIFY(!panel.findChild<QCheckBox *>(QStringLiteral("asusAmdCheck"))->isChecked());

        // vclamp auto-detects AMD and reads Bank 3 0x36/37 (VMax=3000 mV, VMin=1000 mV, CO=100 mV)!
        QVERIFY(panel.readVClamp());
        QVERIFY(panel.findChild<QCheckBox *>(QStringLiteral("vclampAmdCheck"))->isChecked());
        QCOMPARE(panel.findChild<QLineEdit *>(QStringLiteral("vclampVMaxEdit"))->text(), QStringLiteral("3000"));
        QCOMPARE(panel.findChild<QLineEdit *>(QStringLiteral("vclampVMinEdit"))->text(), QStringLiteral("1000"));
        QCOMPARE(panel.findChild<QLineEdit *>(QStringLiteral("vclampCoMitigatorEdit"))->text(), QStringLiteral("100"));

        // Explicit user uncheck of vclampAmdCheck is respected!
        panel.findChild<QCheckBox *>(QStringLiteral("vclampAmdCheck"))->setChecked(false);
        QVERIFY(panel.readVClamp());
        QVERIFY(!panel.findChild<QCheckBox *>(QStringLiteral("vclampAmdCheck"))->isChecked());
        QCOMPARE(panel.findChild<QLineEdit *>(QStringLiteral("vclampVMaxEdit"))->text(), QStringLiteral("1000"));

        // G12: Fan tab Read All 7 Channels populates fanChannelCache(0..6)!
        QVERIFY(panel.findChild<QPushButton *>(QStringLiteral("fanReadAllBtn")) != nullptr);
        QVERIFY(panel.readAllFanChannelsAction());
        for (std::size_t ch = 0u; ch < 7u; ++ch) {
            QCOMPARE(panel.fanChannelCache(ch).manualDuty, static_cast<std::uint8_t>(100u + ch * 15u));
        }
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("fanLiveRpmLabel"))->text(), QStringLiteral("1200 RPM"));

        // Tier 2 D04 Intel-only live guards on AuthenticAMD CPUID -> -ENODEV & ZERO EC/SMBus ops!
        const int ecReadsBefore = ec->readCount;
        const int ecWritesBefore = ec->writeCount;
        const int smbReadsBefore = smbus->readCount;
        const int smbWritesBefore = smbus->writeCount;

        QVERIFY(!panel.readAdlMbAction());
        QVERIFY(panel.statusText().contains(QStringLiteral("-ENODEV")));
        panel.findChild<QLineEdit *>(QStringLiteral("adlRailEdit_0"))->setText(QStringLiteral("1300"));
        QVERIFY(!panel.applyAdlMbVoltagesAction());
        QVERIFY(panel.statusText().contains(QStringLiteral("-ENODEV")));
        QVERIFY(!panel.readArlMbAction());
        QVERIFY(panel.statusText().contains(QStringLiteral("-ENODEV")));
        panel.findChild<QLineEdit *>(QStringLiteral("arlRailEdit_4"))->setText(QStringLiteral("1850"));
        QVERIFY(!panel.applyArlMbVoltagesAction());
        QVERIFY(panel.statusText().contains(QStringLiteral("-ENODEV")));
        QVERIFY(!panel.probeNvlMbAction());
        QVERIFY(panel.statusText().contains(QStringLiteral("-ENODEV")));
        QVERIFY(!panel.readNvlCascaded1v8SocAction());
        QVERIFY(panel.statusText().contains(QStringLiteral("-ENODEV")));
        panel.findChild<QLineEdit *>(QStringLiteral("nvlRailEdit_0"))->setText(QStringLiteral("1320"));
        QVERIFY(!panel.applyNvlMbVoltagesAction());
        QVERIFY(panel.statusText().contains(QStringLiteral("-ENODEV")));
        QVERIFY(!panel.readNvlTunersAction());
        QVERIFY(panel.statusText().contains(QStringLiteral("-ENODEV")));
        QVERIFY(!panel.readNvlVrmModuleAction());
        QVERIFY(panel.statusText().contains(QStringLiteral("-ENODEV")));

        QCOMPARE(ec->readCount, ecReadsBefore);
        QCOMPARE(ec->writeCount, ecWritesBefore);
        QCOMPARE(smbus->readCount, smbReadsBefore);
        QCOMPARE(smbus->writeCount, smbWritesBefore);

        // Monitor panel explicit Vrm3701 selection on AuthenticAMD -> -ENODEV & ZERO bus ops!
        R9D04VrmMonitorPanel amdMon(ctx);
        amdMon.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmRead);
        auto *typeCombo = amdMon.findChild<QComboBox *>(QStringLiteral("vrmTypeCombo"));
        typeCombo->setCurrentIndex(typeCombo->findData(static_cast<int>(R8VrmFactory::TypeVrm3701NvlI2c)));
        QVERIFY(!amdMon.pollOnce());
        QVERIFY(amdMon.statusText().contains(QStringLiteral("-ENODEV")));
        QCOMPARE(ec->readCount, ecReadsBefore);
        QCOMPARE(smbus->readCount, smbReadsBefore);
    }

    void tuningNvlMb2VzedcParity() {
        auto ec = std::make_shared<MockEc>();
        auto ecSmbus = std::make_shared<MockSmbus>();
        auto mbSmb = std::make_shared<MockSmbus>();
        auto bus = std::make_shared<MockSioAndMsrBus>();
        auto vrmE74 = std::make_shared<MockVrm>(R8VrmFamily::Vrm3701, 0x40u);

        mbSmb->bytes[MockSmbus::key(0x20u, 3u)] = 0x6eu; // 2900 mV on MB_SMB
        mbSmb->bytes[MockSmbus::key(0x22u, 2u)] = 0x0au; // +100 mV -> 3000 mV

        R9PanelLiveContext ctx = makeMockContext(ec, ecSmbus, bus);
        ctx.transports.mbSmb = mbSmb;

        R9D04BoardVrmTuningPanel panel(ctx);
        panel.setVrmControllerOverrides(vrmE74);

        auto *vzedcCheck = panel.findChild<QCheckBox *>(QStringLiteral("nvlVzedcModeCheck"));
        QVERIFY(vzedcCheck != nullptr);
        vzedcCheck->setChecked(true);

        // Read 1.8V_SOC routes over MB_SMB (zero EC-SMBus touches!).
        QVERIFY(panel.readNvlCascaded1v8SocAction());
        QCOMPARE(ecSmbus->readCount, 0);
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("nvlCascaded1v8SocLabel"))->text(),
                 QStringLiteral("3000 mV"));

        // Cancel blocks nvl_mb2 voltage apply (zero writes!).
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        panel.findChild<QLineEdit *>(QStringLiteral("nvlRailEdit_0"))->setText(QStringLiteral("1310"));
        panel.findChild<QLineEdit *>(QStringLiteral("nvlRailEdit_2"))->setText(QStringLiteral("1120"));
        panel.findChild<QLineEdit *>(QStringLiteral("nvlRailEdit_5"))->setText(QStringLiteral("1850"));
        panel.findChild<QLineEdit *>(QStringLiteral("nvlRailEdit_6"))->setText(QStringLiteral("1900"));
        panel.findChild<QLineEdit *>(QStringLiteral("nvlRailEdit_10"))->setText(QStringLiteral("1140"));
        QVERIFY(!panel.applyNvlMbVoltagesAction());
        QCOMPARE(mbSmb->writeCount, 0);
        QCOMPARE(vrmE74->writeCount, 0);

        // Confirmed VZEDC apply writes VCore (loop 0), VCCSA (Safe mode loop 2!), and MB_SMB rails only!
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        QVERIFY(panel.applyNvlMbVoltagesAction());
        QCOMPARE(ecSmbus->writeCount, 0);
        QCOMPARE(vrmE74->regs[MockVrm::key(0u, VrmReg::kTargetVcore)], static_cast<std::uint32_t>(1310u));
        QCOMPARE(vrmE74->regs[MockVrm::key(2u, VrmReg::kTargetVcore)], static_cast<std::uint32_t>(1120u));
        QCOMPARE(mbSmb->bytes[MockSmbus::key(0x22u, 1u)], static_cast<std::uint8_t>(5u));  // 1.8V_CPU = 1850
        QCOMPARE(mbSmb->bytes[MockSmbus::key(0x20u, 3u)], static_cast<std::uint8_t>(10u)); // 1.8V_SOC = 1900
        QCOMPARE(mbSmb->bytes[MockSmbus::key(0x20u, 1u)], static_cast<std::uint8_t>(4u));  // MC Volt = 1140

        // Confirmed VZEDC tuning apply.
        panel.findChild<QLineEdit *>(QStringLiteral("nvlTuningEdit_1"))->setText(QStringLiteral("5"));
        panel.findChild<QLineEdit *>(QStringLiteral("nvlTuningEdit_3"))->setText(QStringLiteral("260"));
        QVERIFY(panel.applyNvlMbTuningAction());
        QCOMPARE(vrmE74->regs[MockVrm::key(0u, VrmReg::kLoadline)], static_cast<std::uint32_t>(5u));
        QCOMPARE(vrmE74->regs[MockVrm::key(0u, VrmReg::kOcpLimit)], static_cast<std::uint32_t>(260u));

        // 11-row nvl_mb2 .vro save/load/apply round-trip over MB_SMB!
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        const QString vro11Path = tmpDir.filePath(QStringLiteral("vzedc.vro"));
        QVERIFY(panel.saveNvlVroFile(vro11Path));
        QString vroText;
        QVERIFY(r9ReadBoundedUtf8File(vro11Path, vroText));
        const QStringList lines = vroText.trimmed().split(QLatin1Char('\n'));
        QCOMPARE(lines.size(), 11);
        QVERIFY(panel.loadNvlVroFile(vro11Path));
        QCOMPARE(ecSmbus->writeCount, 0);
    }

    void addR9D04TabsMountHelper() {
        auto ec = std::make_shared<MockEc>();
        auto smbus = std::make_shared<MockSmbus>();
        auto bus = std::make_shared<MockSioAndMsrBus>();
        const R9PanelLiveContext ctx = makeMockContext(ec, smbus, bus);

        QTabWidget tabs;
        addR9D04Tabs(&tabs, ctx);
        QCOMPARE(tabs.count(), 2);
        QCOMPARE(tabs.widget(0)->objectName(), QStringLiteral("r9D04VrmMonitorPanel"));
        QCOMPARE(tabs.widget(1)->objectName(), QStringLiteral("r9D04BoardVrmTuningPanel"));
        QCOMPARE(ec->readCount, 0);
        QCOMPARE(ec->writeCount, 0);
        QCOMPARE(smbus->readCount, 0);
        QCOMPARE(bus->ioReadCount, 0);

        // W-03 regression: runtime OCTOOL_SUPPRESS_DIALOGS guards all 4 D04 QFileDialog sites!
        R9PanelLiveContext unsuppressedCtx = ctx;
        unsuppressedCtx.suppressDialogs = false;
        const bool hadEnv = qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS");
        const QByteArray prevEnv = qgetenv("OCTOOL_SUPPRESS_DIALOGS");
        qunsetenv("OCTOOL_SUPPRESS_DIALOGS");
        R9D04VrmMonitorPanel monPanel(unsuppressedCtx);
        R9D04BoardVrmTuningPanel tunePanel(unsuppressedCtx);
        qputenv("OCTOOL_SUPPRESS_DIALOGS", "1");
        QVERIFY(!monPanel.loadOfflineCaptureFile(QString()));
        QVERIFY(!tunePanel.loadFanProfileCsvFile(QString()));
        QVERIFY(!tunePanel.loadNvlVroFile(QString()));
        QVERIFY(!tunePanel.loadOfflineCaptureFile(QString()));
        if (hadEnv) qputenv("OCTOOL_SUPPRESS_DIALOGS", prevEnv);
        else qunsetenv("OCTOOL_SUPPRESS_DIALOGS");
    }

    void w790Vrm152cEcramWrapAndR16Guards() {
        auto ec = std::make_shared<MockEc>();
        auto smbus = std::make_shared<MockSmbus>();
        auto bus = std::make_shared<MockSioAndMsrBus>();
        bus->pci000Id = 0x09a28086u;
        bus->cpuidVendor = "GenuineIntel";
        bus->cpuidLeaf1Eax = 0x000806f8u; // SPR-WS 06_8F

        // Seed live Pro WS W790-ACE 0xbe (vrm152c) + 0xbc (vrm1528), 0xc4 absent!
        smbus->probes[0xbeu] = R8BusProbeStatus::Hit;
        smbus->probes[0xbcu] = R8BusProbeStatus::Hit;
        smbus->pagedBlocks[MockSmbus::pkey(0xbeu, 0u, 0xadu)] = 0x00008c03u; // [0x03, 0x8c]
        smbus->pagedBytes[MockSmbus::pkey(0xbeu, 0u, 0x20u)] = 0x17u;
        smbus->pagedWords[MockSmbus::pkey(0xbeu, 0u, 0x8bu)] = 0x0446u; // 2136.71875 mV
        smbus->pagedWords[MockSmbus::pkey(0xbeu, 0u, 0x8cu)] = 0xfa05u; // 258.5 A
        smbus->pagedWords[MockSmbus::pkey(0xbeu, 0u, 0x96u)] = 0x0229u; // 553 W
        smbus->pagedWords[MockSmbus::pkey(0xbeu, 0u, 0x8du)] = 0x0033u; // 51 C
        smbus->pagedWords[MockSmbus::pkey(0xbeu, 0u, 0x88u)] = 0xd306u; // 12093.75 mV (Safe)
        smbus->pagedWords[MockSmbus::pkey(0xbeu, 0u, 0x89u)] = 0xe2fcu; // 47.75 A
        smbus->pagedWords[MockSmbus::pkey(0xbeu, 0u, 0x97u)] = 0x023bu; // 571 W
        smbus->pagedBlocks[MockSmbus::pkey(0xbeu, 0u, 0xcdu)] = 0x20830000u; // 131 -> 1800 mV
        smbus->pagedWords[MockSmbus::pkey(0xbeu, 1u, 0x8bu)] = 0x039au; // 1800.78125 mV
        smbus->pagedWords[MockSmbus::pkey(0xbeu, 1u, 0x8cu)] = 0x000au;
        smbus->pagedWords[MockSmbus::pkey(0xbeu, 1u, 0x96u)] = 0x0012u;
        smbus->pagedWords[MockSmbus::pkey(0xbeu, 1u, 0x8du)] = 0x002bu;
        smbus->pagedWords[MockSmbus::pkey(0xbeu, 1u, 0x88u)] = 0xd306u;
        smbus->pagedWords[MockSmbus::pkey(0xbeu, 1u, 0x89u)] = 0x0002u;
        smbus->pagedWords[MockSmbus::pkey(0xbeu, 1u, 0x97u)] = 0x0014u;

        smbus->pagedBytes[MockSmbus::pkey(0xbcu, 0u, 0x20u)] = 0x17u;
        smbus->pagedWords[MockSmbus::pkey(0xbcu, 0u, 0x8bu)] = 0x0200u; // 1000 mV
        smbus->pagedWords[MockSmbus::pkey(0xbcu, 0u, 0x8cu)] = 0x0005u;
        smbus->pagedWords[MockSmbus::pkey(0xbcu, 0u, 0x96u)] = 0x0005u;
        smbus->pagedWords[MockSmbus::pkey(0xbcu, 0u, 0x8du)] = 0x0023u;
        smbus->pagedWords[MockSmbus::pkey(0xbcu, 0u, 0x88u)] = 0xd30au;
        smbus->pagedWords[MockSmbus::pkey(0xbcu, 0u, 0x89u)] = 0xa200u;
        smbus->pagedWords[MockSmbus::pkey(0xbcu, 0u, 0x97u)] = 0xb380u;
        smbus->pagedWords[MockSmbus::pkey(0xbcu, 1u, 0x8bu)] = 0x039au; // 1800.78125 mV
        smbus->pagedWords[MockSmbus::pkey(0xbcu, 1u, 0x8cu)] = 0xba00u; // 1 A
        smbus->pagedWords[MockSmbus::pkey(0xbcu, 1u, 0x96u)] = 0xbb80u; // 1.75 W
        smbus->pagedWords[MockSmbus::pkey(0xbcu, 1u, 0x8du)] = 0x0024u; // 36 C
        smbus->pagedWords[MockSmbus::pkey(0xbcu, 1u, 0x88u)] = 0xd30au;
        smbus->pagedWords[MockSmbus::pkey(0xbcu, 1u, 0x89u)] = 0xa200u;
        smbus->pagedWords[MockSmbus::pkey(0xbcu, 1u, 0x97u)] = 0xb380u;

        const R9PanelLiveContext ctx = makeMockContext(ec, smbus, bus);
        R9D04VrmMonitorPanel monPanel(ctx);
        R9D04BoardVrmTuningPanel tunePanel(ctx);

        // ZERO ctor I/O (not even cpuid!) on GenuineIntel 06_8F!
        QCOMPARE(bus->cpuidCallCount, 0);
        QCOMPARE(ec->readCount, 0);
        QCOMPARE(smbus->probeCount, 0);
        QCOMPARE(smbus->readCount, 0);

        // 1. W790 vrmread-free auto-probes 0x0f + 0xbc -> 4-rail W790 layout!
        monPanel.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmReadFree);
        QVERIFY(monPanel.pollOnce());
        QCOMPARE(monPanel.findChild<QSpinBox *>(QStringLiteral("vrmCodeSpin"))->value(), 0x0f);
        QCOMPARE(monPanel.findChild<QComboBox *>(QStringLiteral("vrmTypeCombo"))->currentData().toInt(),
                 static_cast<int>(R8VrmFactory::TypeVrm152c));
        QCOMPARE(monPanel.resultsTable()->rowCount(), 4);
        QCOMPARE(monPanel.resultsTable()->item(0, 0)->text(), QStringLiteral("VCore_1.8V"));
        QCOMPARE(monPanel.resultsTable()->item(0, 2)->text(), QStringLiteral("258.5A"));
        QCOMPARE(monPanel.resultsTable()->item(0, 3)->text(), QStringLiteral("553w"));
        QCOMPARE(monPanel.resultsTable()->item(3, 0)->text(), QStringLiteral("EHV_1.8v"));
        QCOMPARE(monPanel.resultsTable()->item(3, 3)->text(), QStringLiteral("1.75w"));
        QCOMPARE(ec->stopCount, ec->startCount);

        // 2. W790 vrmread-ecram Safe (260 A / 554 W) vs Replay (4 A / 42 W)
        ec->setBank4Rail(0u, 51u, 4u, 2136u, 42u);
        ec->setBank4Rail(1u, 36u, 1u, 1800u, 2u);
        R9D04VrmMonitorPanel ecramMon(ctx);
        ecramMon.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmReadEcram);
        ecramMon.findChild<QLineEdit *>(QStringLiteral("vrmEcramRailsEdit"))->setText(QStringLiteral("0,1"));
        QVERIFY(ecramMon.pollOnce());
        QCOMPARE(ecramMon.resultsTable()->item(0, 2)->text(), QStringLiteral("260A"));
        QCOMPARE(ecramMon.resultsTable()->item(0, 3)->text(), QStringLiteral("554w"));
        ecramMon.findChild<QComboBox *>(QStringLiteral("vrmExecModeCombo"))->setCurrentIndex(1);
        QVERIFY(ecramMon.pollOnce());
        QVERIFY(ecramMon.resultsTable()->item(0, 2)->text().startsWith(QStringLiteral("4")));
        QVERIFY(ecramMon.resultsTable()->item(0, 3)->text().startsWith(QStringLiteral("42")));

        // 3. W790 asusvrm (auto-probe 0x0f -> R8Vrm152c read/write VCore, LL, OCP)
        tunePanel.setConfirmHook([](const QString &, const QString &) { return true; });
        QVERIFY(tunePanel.initAndReadAsusVrm());
        QCOMPARE(tunePanel.findChild<QSpinBox *>(QStringLiteral("asusVrmCodeSpin"))->value(), 0x0f);
        QCOMPARE(tunePanel.findChild<QLabel *>(QStringLiteral("asusVcoreReadout"))->text(), QStringLiteral("1800 mV"));
        tunePanel.findChild<QLineEdit *>(QStringLiteral("asusLoadlineEdit"))->setText(QStringLiteral("4"));
        QVERIFY(tunePanel.applyAsusVrmLoadline());
        QCOMPARE(smbus->pagedWords[MockSmbus::pkey(0xbeu, 0u, 0x28u)], static_cast<std::uint16_t>(0xc84du));
        QVERIFY(tunePanel.disableAsusVrmOcp());
        QCOMPARE(smbus->pagedWords[MockSmbus::pkey(0xbeu, 0u, 0x46u)], static_cast<std::uint16_t>(0x0bffu));

        // 4. Symmetric AMD-only GUI guards on GenuineIntel 06_8F -> -ENODEV & ZERO EC/SMBus ops!
        const int ecR0 = ec->readCount;
        const int ecW0 = ec->writeCount;
        const int smbP0 = smbus->probeCount;
        const int smbR0 = smbus->readCount;
        const int smbW0 = smbus->writeCount;

        R9D04VrmMonitorPanel guardMon(ctx);
        guardMon.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmReadAm5);
        QVERIFY(!guardMon.probeVrmCode());
        QVERIFY(guardMon.statusText().contains(QStringLiteral("-ENODEV")));
        QVERIFY(!guardMon.pollOnce());
        QVERIFY(guardMon.statusText().contains(QStringLiteral("-ENODEV")));
        guardMon.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmZenith);
        QVERIFY(!guardMon.probeVrmCode());
        QVERIFY(!guardMon.pollOnce());
        guardMon.setCurrentMode(R9D04VrmMonitorPanel::ModeVrmRead);
        guardMon.findChild<QCheckBox *>(QStringLiteral("vrmProbeStrixHaloCheck"))->setChecked(true);
        QVERIFY(!guardMon.probeVrmCode());
        QVERIFY(!guardMon.pollOnce());

        QVERIFY(!tunePanel.readDynEdcAction());
        QVERIFY(tunePanel.statusText().contains(QStringLiteral("-ENODEV")));
        // Cancelled write runs confirmWrite BEFORE CPUID guard -> 0 CPUID & 0 EC ops!
        const int cpuidBeforeCancel = bus->cpuidCallCount;
        tunePanel.setConfirmHook([](const QString &, const QString &) { return false; });
        QVERIFY(!tunePanel.applyDynEdcAction());
        QCOMPARE(bus->cpuidCallCount, cpuidBeforeCancel);
        tunePanel.setConfirmHook([](const QString &, const QString &) { return true; });
        QVERIFY(!tunePanel.applyDynEdcAction());
        QVERIFY(tunePanel.statusText().contains(QStringLiteral("-ENODEV")));

        // 5. Intel-gen GUI guards on SPR-WS (06_8F): adl-mb, arl-mb, nvl-mb all refused (-ENODEV, 0 ops)!
        QVERIFY(!tunePanel.readAdlMbAction());
        QVERIFY(tunePanel.statusText().contains(QStringLiteral("-ENODEV")));
        tunePanel.findChild<QLineEdit *>(QStringLiteral("adlRailEdit_0"))->setText(QStringLiteral("1300"));
        QVERIFY(!tunePanel.applyAdlMbVoltagesAction());
        QVERIFY(tunePanel.statusText().contains(QStringLiteral("-ENODEV")));
        QVERIFY(!tunePanel.readArlMbAction());
        QVERIFY(tunePanel.statusText().contains(QStringLiteral("-ENODEV")));
        tunePanel.findChild<QLineEdit *>(QStringLiteral("arlRailEdit_4"))->setText(QStringLiteral("1850"));
        QVERIFY(!tunePanel.applyArlMbVoltagesAction());
        QVERIFY(tunePanel.statusText().contains(QStringLiteral("-ENODEV")));
        QVERIFY(!tunePanel.probeNvlMbAction());
        QVERIFY(tunePanel.statusText().contains(QStringLiteral("-ENODEV")));
        QVERIFY(!tunePanel.readNvlCascaded1v8SocAction());
        QVERIFY(tunePanel.statusText().contains(QStringLiteral("-ENODEV")));
        tunePanel.findChild<QLineEdit *>(QStringLiteral("nvlRailEdit_0"))->setText(QStringLiteral("1320"));
        QVERIFY(!tunePanel.applyNvlMbVoltagesAction());
        QVERIFY(tunePanel.statusText().contains(QStringLiteral("-ENODEV")));
        QVERIFY(!tunePanel.readNvlTunersAction());
        QVERIFY(tunePanel.statusText().contains(QStringLiteral("-ENODEV")));
        QVERIFY(!tunePanel.readNvlVrmModuleAction());
        QVERIFY(tunePanel.statusText().contains(QStringLiteral("-ENODEV")));

        QCOMPARE(ec->readCount, ecR0);
        QCOMPARE(ec->writeCount, ecW0);
        QCOMPARE(smbus->probeCount, smbP0);
        QCOMPARE(smbus->readCount, smbR0);
        QCOMPARE(smbus->writeCount, smbW0);
    }
};

QTEST_MAIN(R9D04GuiTest)
#include "r9_d04_gui_test.moc"
