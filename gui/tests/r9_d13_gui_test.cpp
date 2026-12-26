// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d13_i3c_widget.h"

#include <QCheckBox>
#include <QComboBox>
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
#include <QtTest/QtTest>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace octool::core;
using namespace octool::gui;

namespace {

class VirtualGuiClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        return 0;
    }
    std::uint64_t now_ = 0u;
};

struct MockRxChunk {
    std::vector<std::uint8_t> bytes;
    int err;
    MockRxChunk() : err(0) {}
    explicit MockRxChunk(const std::vector<std::uint8_t> &b) : bytes(b), err(0) {}
    explicit MockRxChunk(int e) : err(e) {}
};

class GuiMockI3cUart final : public R8I3cUartTransport {
public:
    std::vector<R8UsbSerialDevice> enumerateDevices() override {
        ++enumerateCalls;
        return devices;
    }

    int openPort(const std::string &devPath,
                 std::uint32_t baudRate,
                 std::uint32_t timeoutMs) override {
        ++openCalls;
        lastDevPath = devPath;
        lastBaud = baudRate;
        lastTimeoutMs = timeoutMs;
        if (openError != 0) return openError;
        connected = true;
        return 9;
    }

    void closePort() override {
        ++closeCalls;
        connected = false;
    }

    bool isConnected() const override { return connected; }

    int send64(const std::uint8_t frame[64]) override {
        ++sendCalls;
        if (sendError != 0) return sendError;
        R8I3cFrame64 copy;
        std::memcpy(copy.data(), frame, 64u);
        sentFrames.push_back(copy);
        if (autoResponder) {
            R8I3cFrame64 reply;
            if (autoResponder(copy, reply)) {
                pushRxFrame(reply);
            }
        }
        return 64;
    }

    int receive64(std::uint8_t out[64], std::size_t maxLen) override {
        ++receiveCalls;
        if (rxChunks.empty()) return 0;
        MockRxChunk ch = rxChunks.front();
        rxChunks.pop_front();
        if (ch.err < 0) return ch.err;
        const std::size_t take = std::min<std::size_t>(ch.bytes.size(), maxLen);
        if (take > 0u) {
            std::memcpy(out, ch.bytes.data(), take);
        }
        if (take < ch.bytes.size()) {
            MockRxChunk rem;
            rem.bytes.assign(ch.bytes.begin() + static_cast<std::ptrdiff_t>(take),
                             ch.bytes.end());
            rxChunks.push_front(rem);
        }
        return static_cast<int>(take);
    }

    R8Clock &clock() override { return clock_; }

    void pushRxFrame(const R8I3cFrame64 &frame) {
        std::vector<std::uint8_t> v(frame.begin(), frame.end());
        rxChunks.push_back(MockRxChunk(v));
    }

    void pushRxFrameSplit(const R8I3cFrame64 &frame, std::size_t firstPartLen) {
        const std::size_t n1 = std::min<std::size_t>(firstPartLen, 64u);
        std::vector<std::uint8_t> p1(frame.begin(), frame.begin() + static_cast<std::ptrdiff_t>(n1));
        std::vector<std::uint8_t> p2(frame.begin() + static_cast<std::ptrdiff_t>(n1), frame.end());
        rxChunks.push_back(MockRxChunk(p1));
        if (!p2.empty()) rxChunks.push_back(MockRxChunk(p2));
    }

    std::vector<R8UsbSerialDevice> devices;
    int openError = 0;
    int sendError = 0;
    bool connected = false;
    unsigned enumerateCalls = 0u;
    unsigned openCalls = 0u;
    unsigned closeCalls = 0u;
    unsigned sendCalls = 0u;
    unsigned receiveCalls = 0u;
    std::string lastDevPath;
    std::uint32_t lastBaud = 0u;
    std::uint32_t lastTimeoutMs = 0u;
    std::vector<R8I3cFrame64> sentFrames;
    std::deque<MockRxChunk> rxChunks;
    std::function<bool(const R8I3cFrame64 &, R8I3cFrame64 &)> autoResponder;
    VirtualGuiClock clock_;
};

class GuiMockI2cDev final : public R8SmbusI2cTransport {
public:
    unsigned probeCalls = 0u;
    unsigned readCalls = 0u;
    unsigned writeCalls = 0u;
    std::uint8_t lastProbeAddr8 = 0u;
    std::uint8_t lastReadAddr8 = 0u;
    std::uint8_t lastWriteAddr8 = 0u;
    std::map<std::uint16_t, std::uint8_t> regs;

    static std::uint16_t k(std::uint8_t addr7, std::uint8_t cmd) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(addr7) << 8u) | cmd);
    }

    // Mirrors LinuxI2cDevTransport::selectSlave(address8) contract:
    // requires 8-bit shifted slave address (addr7 << 1u) with addr7 in [0x03, 0x77].
    static int decodeAddr8ToAddr7(std::uint8_t addr8, std::uint8_t &addr7Out) {
        addr7Out = 0u;
        if ((addr8 & 1u) != 0u) return -EINVAL;
        const std::uint8_t a7 = static_cast<std::uint8_t>(addr8 >> 1u);
        if (a7 < 0x03u || a7 > 0x77u) return -EINVAL;
        addr7Out = a7;
        return 0;
    }

    R8BusProbeStatus probeAddress(std::uint8_t addr8, R8BusStatus *diag) override {
        ++probeCalls;
        lastProbeAddr8 = addr8;
        if (diag) *diag = R8BusStatus();
        std::uint8_t addr7 = 0u;
        const int rc = decodeAddr8ToAddr7(addr8, addr7);
        if (rc != 0) {
            if (diag) diag->error = rc;
            return R8BusProbeStatus::BusError;
        }
        return (addr7 == 0x50u || addr7 == 0x10u) ? R8BusProbeStatus::Hit : R8BusProbeStatus::Miss;
    }

    int readByte(std::uint8_t addr8, std::uint8_t cmd, std::uint8_t &out, R8BusStatus *diag) override {
        ++readCalls;
        lastReadAddr8 = addr8;
        if (diag) *diag = R8BusStatus();
        std::uint8_t addr7 = 0u;
        const int rc = decodeAddr8ToAddr7(addr8, addr7);
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
        const auto it = regs.find(k(addr7, cmd));
        out = (it != regs.end()) ? it->second : 0x5Au;
        return 0;
    }

    int writeByte(std::uint8_t addr8, std::uint8_t cmd, std::uint8_t val, R8BusStatus *diag) override {
        ++writeCalls;
        lastWriteAddr8 = addr8;
        if (diag) *diag = R8BusStatus();
        std::uint8_t addr7 = 0u;
        const int rc = decodeAddr8ToAddr7(addr8, addr7);
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
        regs[k(addr7, cmd)] = val;
        return 0;
    }

    int readWord(std::uint8_t addr8, std::uint8_t cmd, std::uint16_t &out, R8BusStatus *diag) override {
        ++readCalls;
        lastReadAddr8 = addr8;
        if (diag) *diag = R8BusStatus();
        std::uint8_t addr7 = 0u;
        const int rc = decodeAddr8ToAddr7(addr8, addr7);
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
        const std::uint8_t lo = regs.count(k(addr7, cmd)) ? regs[k(addr7, cmd)] : 0x34u;
        const std::uint8_t hi = regs.count(k(addr7, static_cast<std::uint8_t>(cmd + 1u)))
                                    ? regs[k(addr7, static_cast<std::uint8_t>(cmd + 1u))]
                                    : 0x12u;
        out = static_cast<std::uint16_t>(lo | (static_cast<std::uint16_t>(hi) << 8u));
        return 0;
    }

    int writeWord(std::uint8_t addr8, std::uint8_t cmd, std::uint16_t val, R8BusStatus *diag) override {
        ++writeCalls;
        lastWriteAddr8 = addr8;
        if (diag) *diag = R8BusStatus();
        std::uint8_t addr7 = 0u;
        const int rc = decodeAddr8ToAddr7(addr8, addr7);
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
        regs[k(addr7, cmd)] = static_cast<std::uint8_t>(val & 0xFFu);
        regs[k(addr7, static_cast<std::uint8_t>(cmd + 1u))] = static_cast<std::uint8_t>((val >> 8u) & 0xFFu);
        return 0;
    }

    int readBlock(std::uint8_t addr8, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) override {
        ++readCalls;
        lastReadAddr8 = addr8;
        if (diag) *diag = R8BusStatus();
        if (!cmd || cmdLen < 1u || !out) return -EINVAL;
        std::uint8_t addr7 = 0u;
        const int rc = decodeAddr8ToAddr7(addr8, addr7);
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
        for (std::size_t i = 0u; i < outLen; ++i) {
            const auto it = regs.find(k(addr7, static_cast<std::uint8_t>(cmd[0] + i)));
            out[i] = (it != regs.end()) ? it->second : static_cast<std::uint8_t>(0xA0u + i);
        }
        return 0;
    }

    int writeBlock(std::uint8_t addr8, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) override {
        ++writeCalls;
        lastWriteAddr8 = addr8;
        if (diag) *diag = R8BusStatus();
        if (!cmd || cmdLen < 1u) return -EINVAL;
        std::uint8_t addr7 = 0u;
        const int rc = decodeAddr8ToAddr7(addr8, addr7);
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
        for (std::size_t i = 0u; i < dataLen; ++i) {
            regs[k(addr7, static_cast<std::uint8_t>(cmd[0] + i))] = data[i];
        }
        return 0;
    }

    int resetController() override { return 0; }
};

R8I3cFrame64 makeArbFrame(std::uint8_t opcode,
                          std::uint8_t wrLen = 0u,
                          std::uint8_t rdLen = 0u,
                          std::uint8_t addrOrCmd = 0u,
                          const std::vector<std::uint8_t> &payload = std::vector<std::uint8_t>()) {
    R8I3cFrame64 f;
    f.fill(0u);
    f[0] = static_cast<std::uint8_t>('a');
    f[1] = static_cast<std::uint8_t>('r');
    f[2] = static_cast<std::uint8_t>('b');
    f[4] = opcode;
    f[5] = wrLen;
    f[6] = rdLen;
    f[7] = addrOrCmd;
    const std::size_t n = std::min<std::size_t>(payload.size(), 53u);
    if (n > 0u) std::memcpy(&f[11], payload.data(), n);
    return f;
}

R8I3cFrame64 makeMesFrame(const std::string &msg, bool nonNulPad = false) {
    R8I3cFrame64 f;
    f.fill(nonNulPad ? static_cast<std::uint8_t>('Z') : 0u);
    f[0] = static_cast<std::uint8_t>('m');
    f[1] = static_cast<std::uint8_t>('e');
    f[2] = static_cast<std::uint8_t>('s');
    f[3] = static_cast<std::uint8_t>(' ');
    const std::size_t n = std::min<std::size_t>(msg.size(), 60u);
    if (n > 0u) std::memcpy(&f[4], msg.data(), n);
    return f;
}

} // namespace

class R9D13GuiTest : public QObject {
    Q_OBJECT
private slots:
    void testCatalogParityAndZeroIoConstructor();
    void testWizardFsmAndKitRoundTrip();
    void testMasterInitAndWriteGate();
    void testMasterTxAndCccLiveAndOffline();
    void testSlaveStatusTxRxAndEvents();
    void testSpreadsheetGridFormulasAndCsvJson();
    void testDecodersOfflineCaptureAndClose();
};

void R9D13GuiTest::testCatalogParityAndZeroIoConstructor() {
    const R9ParityEntry *entry = findR9ParityByGuiObject("r9D13I3cSuitePanel");
    QVERIFY(entry != nullptr);
    QCOMPARE(QString::fromStdString(entry->featureId), QStringLiteral("r9.d13.i3c_suite"));
    QCOMPARE(QString::fromStdString(entry->domain), QStringLiteral("D13"));
    QCOMPARE(QString::fromStdString(entry->cliCommand), QStringLiteral("r9-i3c"));
    QCOMPARE(static_cast<int>(entry->cliSubcommands.size()), 10);
    QCOMPARE(entry->safety, R9WriteSafety::ExplicitApplyConfirm);

    auto uart = std::make_shared<GuiMockI3cUart>();
    uart->devices.push_back(R8UsbSerialDevice("/dev/ttyACM0", "0483", "5740"));
    auto i2c = std::make_shared<GuiMockI2cDev>();

    R9PanelLiveContext ctx;
    ctx.transports.i3cUart = uart;
    ctx.transports.i2cDev = i2c;
    ctx.suppressDialogs = true;

    R9D13I3cSuitePanel panel(ctx);
    QCOMPARE(panel.objectName(), QStringLiteral("r9D13I3cSuitePanel"));
    QVERIFY(!panel.isUartConnected());
    QVERIFY(!panel.isMonitorPollingActive());

    // Strict zero-I/O constructor invariant!
    QCOMPARE(uart->enumerateCalls, 0u);
    QCOMPARE(uart->openCalls, 0u);
    QCOMPARE(uart->closeCalls, 0u);
    QCOMPARE(uart->sendCalls, 0u);
    QCOMPARE(uart->receiveCalls, 0u);
    QCOMPARE(i2c->probeCalls, 0u);
    QCOMPARE(i2c->readCalls, 0u);
    QCOMPARE(i2c->writeCalls, 0u);

    // Tab mount helper check
    QTabWidget tabs;
    R9D13I3cSuitePanel *mounted = addR9D13Tabs(&tabs, ctx);
    QVERIFY(mounted != nullptr);
    QCOMPARE(mounted->objectName(), QStringLiteral("r9D13I3cSuitePanel"));
    QCOMPARE(tabs.count(), 1);
    QCOMPARE(uart->enumerateCalls, 0u);
    QCOMPARE(uart->openCalls, 0u);
}

void R9D13GuiTest::testWizardFsmAndKitRoundTrip() {
    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    R9D13I3cSuitePanel panel(ctx);

    // 1. Full Wizard -> Master path (0 -> 1 -> 2 -> 5 -> Finished)
    panel.resetWizard(R8I3cWizardKind::Full);
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13WizStaticStartEdit"))->setText(QStringLiteral("10"));
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13WizStaticEndEdit"))->setText(QStringLiteral("70"));
    panel.findChild<QComboBox *>(QStringLiteral("r9D13WizHjPolicyCombo"))->setCurrentIndex(2);
    panel.findChild<QComboBox *>(QStringLiteral("r9D13WizReqMasterPolicyCombo"))->setCurrentIndex(1);
    panel.findChild<QComboBox *>(QStringLiteral("r9D13WizIbiPolicyCombo"))->setCurrentIndex(3);
    panel.findChild<QCheckBox *>(QStringLiteral("r9D13WizSpikeFilterCheck"))->setChecked(true);
    panel.completeWizard();

    QVERIFY(panel.wizardSession() != nullptr);
    QVERIFY(panel.wizardSession()->isFinished());
    QCOMPARE(panel.wizardSession()->launchTarget(), R8I3cLaunchTarget::LaunchMaster);
    QCOMPARE(panel.activeKit().isMaster, static_cast<std::uint8_t>(1u));
    QCOMPARE(panel.activeKit().spikeFilter, static_cast<std::uint8_t>(1u));
    QCOMPARE(panel.activeKit().staticAddrStart7(), static_cast<std::uint8_t>(0x10u));
    QCOMPARE(panel.activeKit().staticAddrEnd7(), static_cast<std::uint8_t>(0x70u));
    QCOMPARE(panel.activeKit().hotJoinPolicy(), static_cast<std::uint8_t>(2u));
    QCOMPARE(panel.activeKit().reqMasterPolicy(), static_cast<std::uint8_t>(1u));
    QCOMPARE(panel.activeKit().ibiPolicy(), static_cast<std::uint8_t>(3u));

    // D13-BUG-1 regression: +0x7f padding (0x00), +0x80 slaveTimingDword (0x0a),
    // validatePage mirrors [+0x90..+0x93] -> [+0x88..+0x8b] and kit[0x00] -> kit[0x8e], kit[0x6b].
    {
        R8I3cSelectionKit pidKit = panel.activeKit();
        pidKit.pidPartId = 0x1234u;
        pidKit.pidInstanceId = 0x05u;
        pidKit.pidDescriptor = 0x0ABCu;
        const std::array<std::uint8_t, R8I3cSelectionKit::kRawStructBytes> raw = pidKit.serializeTo0x98();
        QCOMPARE(raw[0x7Fu], static_cast<std::uint8_t>(0x00u));
        QCOMPARE(raw[0x80u], static_cast<std::uint8_t>(0x0Au));
        QCOMPARE(raw[0x81u], static_cast<std::uint8_t>(0x00u));
        QCOMPARE(raw[0x82u], static_cast<std::uint8_t>(0x00u));
        QCOMPARE(raw[0x83u], static_cast<std::uint8_t>(0x00u));
        QCOMPARE(std::memcmp(&raw[0x88u], &raw[0x90u], 4u), 0);
        QCOMPARE(raw[0x8Eu], static_cast<std::uint8_t>(0x01u));
        QCOMPARE(raw[0x6Bu], static_cast<std::uint8_t>(0x01u));
        const R8I3cSelectionKit rt = R8I3cSelectionKit::deserializeFrom0x98(raw);
        QCOMPARE(rt.slaveTimingDword, static_cast<std::uint32_t>(0x0Au));
        QCOMPARE(rt.serializeTo0x98(), raw);
    }

    const QString wizJson = panel.exportWizardKitJson();
    const QJsonDocument doc = QJsonDocument::fromJson(wizJson.toUtf8());
    QVERIFY(doc.isObject());
    QCOMPARE(doc.object().value(QStringLiteral("page_path")).toString(), QStringLiteral("0->1->2->5"));
    QCOMPARE(doc.object().value(QStringLiteral("launch_target")).toString(), QStringLiteral("true_i3c_master"));

    // 2. SlaveOnly wizard (3 -> 4 -> 5) + Impersonate fields
    panel.resetWizard(R8I3cWizardKind::SlaveOnly);
    panel.findChild<QCheckBox *>(QStringLiteral("r9D13WizImpersonateCheck"))->setChecked(true);
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13WizImpersonateAddrEdit"))->setText(QStringLiteral("24"));
    panel.completeWizard();
    QCOMPARE(panel.wizardSession()->launchTarget(), R8I3cLaunchTarget::LaunchSlave);
    QCOMPARE(panel.activeKit().isMaster, static_cast<std::uint8_t>(0u));
    QCOMPARE(panel.activeKit().impersonateEn, static_cast<std::uint8_t>(1u));
    QCOMPARE(panel.activeKit().impersonateDynAddr, static_cast<std::uint8_t>(0x24u));
    panel.applyWizardKitToControllers();

    // 3. MasterOnly cancel -> LaunchTarget::None
    panel.resetWizard(R8I3cWizardKind::MasterOnly);
    panel.cancelWizard();
    QCOMPARE(panel.wizardSession()->launchTarget(), R8I3cLaunchTarget::None);

    // 4. RAII role relinquish (S10-B8) & switch-to-master wizards
    QVERIFY(panel.requestMasterRoleRelinquish());
    QCOMPARE(panel.wizardSession()->kind(), R8I3cWizardKind::SlaveOnly);
    QVERIFY(panel.beginSlaveSwitchToMaster());
    QCOMPARE(panel.wizardSession()->kind(), R8I3cWizardKind::MasterOnly);
}

void R9D13GuiTest::testMasterInitAndWriteGate() {
    auto uart = std::make_shared<GuiMockI3cUart>();
    uart->devices.push_back(R8UsbSerialDevice("/dev/ttyACM0", "0483", "5740"));
    auto i2c = std::make_shared<GuiMockI2cDev>();

    uart->autoResponder = [](const R8I3cFrame64 &tx, R8I3cFrame64 &rx) -> bool {
        const std::uint8_t op = tx[4];
        if (op == R8I3cMasterController::kOpUpdateStatus) {
            std::vector<std::uint8_t> p(8u, 0u);
            p[0] = 0x05u; // D13-G-01: bit0=ack, bit2=parError
            p[1] = 0x22u; p[2] = 0x01u; // readBytes = 0x0122
            p[4] = 0x03u; // interruptBytes = 3
            p[5] = 1u;    // staticSlaveCount
            p[6] = 2u;    // dynamicSlaveCount -> 0x10, 0x12
            rx = makeArbFrame(op, 0u, 8u, 0u, p);
            return true;
        }
        if (op == R8I3cMasterController::kOpStaticScan) {
            rx = makeArbFrame(op, 2u, 0u, 0u, {0x50u, 0x52u});
            return true;
        }
        if (op == R8I3cMasterController::kOpEntdaa) {
            rx = makeArbFrame(op, 0u, 2u, 0u);
            return true;
        }
        if (op == R8I3cMasterController::kOpGetBusChar) {
            // D13-G-02: p[2..3]=maxWrLen/maxRdLen, p[4..5]=staticStart<<1 / staticEnd<<1
            std::vector<std::uint8_t> p(10u, 0u);
            p[2] = 0x40u; // maxWrLen = 64
            p[3] = 0x80u; // maxRdLen = 128
            p[4] = 0x20u; // static start << 1 (0x10)
            p[5] = 0xC0u; // static end << 1 (0x60)
            p[6] = 0x12u; // policies
            p[7] = 0x07u; // bcr
            p[8] = 0x13u; // dcr
            rx = makeArbFrame(op, 0u, 10u, 0u, p);
            return true;
        }
        if (op == R8I3cMasterController::kOpI3cScan) {
            rx = makeArbFrame(op, 2u, 0u, 0u, {0x10u, 0x12u});
            return true;
        }
        return false;
    };

    R9PanelLiveContext ctx;
    ctx.transports.i3cUart = uart;
    ctx.transports.i2cDev = i2c;
    ctx.suppressDialogs = true;

    R9D13I3cSuitePanel panel(ctx);
    panel.setAckWaitBudget(20000u, 1000u);

    QCOMPARE(panel.scanUartDevices(), 0);
    QCOMPARE(uart->enumerateCalls, 1u);
    QCOMPARE(panel.connectUart(), 0);
    QVERIFY(panel.isUartConnected());
    QCOMPARE(uart->lastBaud, static_cast<std::uint32_t>(R8I3cUartTransport::kBaudRate));

    // 1. Write gate DENIED -> ZERO frames transmitted across ALL master-init writes!
    int confirmCount = 0;
    panel.setConfirmHook([&confirmCount](const QString &, const QString &) {
        ++confirmCount;
        return false;
    });
    QCOMPARE(panel.runMasterConfigure(), -ECANCELED);
    QCOMPARE(panel.runMasterInitialize(), -ECANCELED);
    QCOMPARE(panel.runMasterBusInit34(), -ECANCELED);
    QCOMPARE(panel.runMasterCccReset(), -ECANCELED);
    QCOMPARE(panel.runMasterSetAasa(), -ECANCELED);
    QCOMPARE(panel.runMasterEntdaa(), -ECANCELED);
    QCOMPARE(panel.runMasterResetStaticCount(), -ECANCELED);
    QCOMPARE(panel.runMasterForceMode(true), -ECANCELED);
    QCOMPARE(panel.runMasterUpdateHjRoleIbi(), -ECANCELED);
    QCOMPARE(confirmCount, 9);
    QCOMPARE(uart->sendCalls, 0u);

    // 2. Read-only queries succeed WITHOUT triggering confirmHook!
    const int confirmsBeforeRo = confirmCount;
    QCOMPARE(panel.runMasterGetBusChar(), 0);
    QCOMPARE(panel.lastMasterBusChar().maxWrLen, static_cast<std::uint16_t>(0x40u));
    QCOMPARE(panel.lastMasterBusChar().maxRdLen, static_cast<std::uint16_t>(0x80u));
    QCOMPARE(panel.lastMasterBusChar().staticAddrStart, static_cast<std::uint8_t>(0x10u));
    QCOMPARE(panel.lastMasterBusChar().staticAddrEnd, static_cast<std::uint8_t>(0x60u));
    QCOMPARE(panel.lastMasterBusChar().dcr, 0x13u);
    QCOMPARE(panel.runMasterUpdateStatus(), 0);
    QVERIFY(panel.lastMasterStatus().ack);
    QVERIFY(!panel.lastMasterStatus().slaveStopPrematurely);
    QVERIFY(panel.lastMasterStatus().parError);
    QVERIFY(!panel.lastMasterStatus().crcError);
    QCOMPARE(panel.lastMasterStatus().readBytes, static_cast<std::uint16_t>(0x0122u));
    QCOMPARE(panel.lastMasterStatus().interruptBytes, static_cast<std::uint8_t>(0x03u));
    QCOMPARE(panel.lastMasterStatus().dynamicSlaveCount, static_cast<std::uint8_t>(2u));
    QCOMPARE(panel.runMasterStaticScan(), 0);
    QCOMPARE(panel.runMasterI3cScan(), 0);
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13MasterAddrEdit"))->setText(QStringLiteral("50"));
    QCOMPARE(panel.runI2cDevProbe(), 0);
    QCOMPARE(i2c->probeCalls, 1u);
    QCOMPARE(i2c->lastProbeAddr8, static_cast<std::uint8_t>(0xA0u));
    QVERIFY(panel.statusText().contains(QStringLiteral("Hit")));
    QCOMPARE(confirmCount, confirmsBeforeRo);

    // 3. Write gate APPROVED -> Configure + Init + 34-Step Bus Init all succeed!
    // D13-BUG-2 regression: even with spikeFilter=1, updateBus (opcode 0x1f) writes frame[20] == 0x00!
    panel.resetWizard(R8I3cWizardKind::MasterOnly);
    panel.findChild<QCheckBox *>(QStringLiteral("r9D13WizSpikeFilterCheck"))->setChecked(true);
    panel.completeWizard();
    panel.applyWizardKitToControllers();
    QCOMPARE(panel.activeKit().spikeFilter, static_cast<std::uint8_t>(1u));

    panel.setConfirmHook([&confirmCount](const QString &, const QString &) {
        ++confirmCount;
        return true;
    });
    QCOMPARE(panel.runMasterConfigure(), 0);
    QCOMPARE(panel.runMasterInitialize(), 0);
    QVERIFY(!uart->sentFrames.empty());
    QCOMPARE(uart->sentFrames.back()[4], static_cast<std::uint8_t>(R8I3cMasterController::kOpUpdateBus));
    QCOMPARE(uart->sentFrames.back()[20], static_cast<std::uint8_t>(0x00u));
    QCOMPARE(panel.runMasterBusInit34(), 0);
    QCOMPARE(panel.lastMasterStatus().dynamicSlaveCount, static_cast<std::uint8_t>(2u));
    QVERIFY(uart->sendCalls > 34u);
}

void R9D13GuiTest::testMasterTxAndCccLiveAndOffline() {
    auto uart = std::make_shared<GuiMockI3cUart>();
    uart->devices.push_back(R8UsbSerialDevice("/dev/ttyACM0", "0483", "5740"));
    auto i2c = std::make_shared<GuiMockI2cDev>();

    uart->autoResponder = [](const R8I3cFrame64 &tx, R8I3cFrame64 &rx) -> bool {
        if (tx[4] == R8I3cMasterController::kOpHdrDdrRead) {
            // Aligned big-endian words 0x1234, 0xABCD starting at rx[11] (S10-B4 fix!)
            rx = makeArbFrame(tx[4], 0u, 4u, tx[7], {0x12u, 0x34u, 0xABu, 0xCDu});
            return true;
        }
        return false;
    };

    R9PanelLiveContext ctx;
    ctx.transports.i3cUart = uart;
    ctx.transports.i2cDev = i2c;
    ctx.suppressDialogs = true;

    R9D13I3cSuitePanel panel(ctx);
    panel.setAckWaitBudget(20000u, 1000u);

    // 1. Offline TX & CCC preview -> ZERO UART calls
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13MasterAddrEdit"))->setText(QStringLiteral("10"));
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13MasterWrPayloadEdit"))->setText(QStringLiteral("AA BB"));
    const QString txPreview = panel.previewMasterTxFrame();
    QVERIFY(txPreview.startsWith(QStringLiteral("61 72 62 69"))); // "arbi"

    // Select GETPID_DIRECT_CCC (index 41 in 57-CCC catalog) -> auto Wr=0, Rd=6, Addr=10!
    auto *cccCombo = panel.findChild<QComboBox *>(QStringLiteral("r9D13MasterCccCombo"));
    QCOMPARE(cccCombo->count(), 57);
    cccCombo->setCurrentIndex(41);
    QCOMPARE(panel.findChild<QLineEdit *>(QStringLiteral("r9D13MasterCccAddrEdit"))->text(), QStringLiteral("10"));
    QCOMPARE(panel.findChild<QSpinBox *>(QStringLiteral("r9D13MasterCccRdLenSpin"))->value(), 6);
    const QString cccPreview = panel.previewMasterCccFrame();
    QVERIFY(cccPreview.startsWith(QStringLiteral("61 72 62 69 03"))); // opcode 0x03 Direct CCC Read
    QCOMPARE(uart->sendCalls, 0u);

    // 2. Connect & verify invalid address rejected BEFORE confirmHook
    QCOMPARE(panel.connectUart(), 0);
    int confirmCalls = 0;
    panel.setConfirmHook([&confirmCalls](const QString &, const QString &) {
        ++confirmCalls;
        return false;
    });
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13MasterAddrEdit"))->setText(QStringLiteral("ZZ"));
    QCOMPARE(panel.executeMasterTx(), -EINVAL);
    QCOMPARE(confirmCalls, 0);

    // 3. Valid address, confirmHook returns false -> ZERO UART & I2C writes
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13MasterAddrEdit"))->setText(QStringLiteral("10"));
    QCOMPARE(panel.executeMasterTx(), -ECANCELED);
    QCOMPARE(panel.executeMasterCcc(), -ECANCELED);
    QCOMPARE(confirmCalls, 2);
    QCOMPARE(uart->sendCalls, 0u);
    QCOMPARE(i2c->writeCalls, 0u);

    // 4. Confirm approved: Defining-Byte CCC (opcode 0x01 Read)
    panel.setConfirmHook([](const QString &, const QString &) { return true; });
    panel.findChild<QCheckBox *>(QStringLiteral("r9D13MasterUseDefByteCheck"))->setChecked(true);
    panel.findChild<QComboBox *>(QStringLiteral("r9D13MasterDefByteCombo"))->setCurrentIndex(13); // TESTPAT 0x5A
    QCOMPARE(panel.executeMasterCcc(), 0);
    QCOMPARE(uart->sentFrames.back()[4], static_cast<std::uint8_t>(R8I3cMasterController::kOpDefByteRead));
    QCOMPARE(uart->sentFrames.back()[9], static_cast<std::uint8_t>(1u));
    QCOMPARE(uart->sentFrames.back()[10], static_cast<std::uint8_t>(0x5Au));

    // 5. Mode 8 HDR-DDR Read (S10-B4 + D13-G-09 preview/exec parity!) -> populates Master Rd grid!
    panel.findChild<QComboBox *>(QStringLiteral("r9D13MasterModeCombo"))->setCurrentIndex(8);
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13MasterCmdEdit"))->setText(QStringLiteral("07"));
    panel.findChild<QSpinBox *>(QStringLiteral("r9D13MasterRdLenSpin"))->setValue(4);
    const QString ddrPreview = panel.previewMasterTxFrame();
    QVERIFY(ddrPreview.startsWith(QStringLiteral("61 72 62 69 05 01 04 20 87"))); // cmd|0x80 at ccc & payload[0]
    QCOMPARE(panel.executeMasterTx(), 0);
    QCOMPARE(uart->sentFrames.back()[4], static_cast<std::uint8_t>(R8I3cMasterController::kOpHdrDdrRead));
    QCOMPARE(panel.findChild<QLineEdit *>(QStringLiteral("r9D13MasterFramePreviewEdit"))->text(), ddrPreview);
    const std::vector<std::uint8_t> rdBytes = panel.registerGrid(R9D13I3cSuitePanel::GridMasterRd).dumpBytes();
    QCOMPARE(rdBytes[0], static_cast<std::uint8_t>(0x12u));
    QCOMPARE(rdBytes[1], static_cast<std::uint8_t>(0x34u));
    QCOMPARE(rdBytes[2], static_cast<std::uint8_t>(0xABu));
    QCOMPARE(rdBytes[3], static_cast<std::uint8_t>(0xCDu));

    // 5b. D13-G-09 preview parity for Mode 1 (0x17), Mode 15 SMBus Block Write (count byte), Mode 19 (GETACCMST 0x91)
    panel.findChild<QComboBox *>(QStringLiteral("r9D13MasterModeCombo"))->setCurrentIndex(1);
    QVERIFY(panel.previewMasterTxFrame().startsWith(QStringLiteral("61 72 62 69 17")));
    panel.findChild<QComboBox *>(QStringLiteral("r9D13MasterModeCombo"))->setCurrentIndex(15);
    panel.findChild<QSpinBox *>(QStringLiteral("r9D13MasterRdLenSpin"))->setValue(0);
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13MasterCmdEdit"))->setText(QStringLiteral("09"));
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13MasterWrPayloadEdit"))->setText(QStringLiteral("AA BB"));
    // opcode 0x0A, wrLen=4, rdLen=0, addr=0x20, ..., payload[0]=0x09, payload[1]=0x02 (count!), AA, BB
    QVERIFY(panel.previewMasterTxFrame().startsWith(QStringLiteral("61 72 62 69 0A 04 00 20 00 00 00 09 02 AA BB")));

    // 5c. D13-G-05 Role Handover Mode 19: bad parity rejects 0x23; valid odd parity sends 0x91 then 0x23!
    panel.findChild<QComboBox *>(QStringLiteral("r9D13MasterModeCombo"))->setCurrentIndex(19);
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13MasterAddrEdit"))->setText(QStringLiteral("11")); // odd parity = 0x23
    QVERIFY(panel.previewMasterTxFrame().startsWith(QStringLiteral("61 72 62 69 03 00 01 22 91")));
    const std::size_t sendsBeforeBadParity = uart->sentFrames.size();
    uart->pushRxFrame(makeArbFrame(R8I3cMasterController::kOpDirectCccRead, 0u, 1u, 0x22u, {0x22u})); // bad parity!
    QVERIFY(panel.executeMasterTx() < 0);
    QCOMPARE(uart->sentFrames.size(), sendsBeforeBadParity + 1u); // ONLY 0x91 sent; NO 0x23!
    QCOMPARE(uart->sentFrames.back()[4], static_cast<std::uint8_t>(R8I3cMasterController::kOpDirectCccRead));

    uart->pushRxFrame(makeArbFrame(R8I3cMasterController::kOpDirectCccRead, 0u, 1u, 0x22u, {0x23u})); // valid odd parity!
    QCOMPARE(panel.executeMasterTx(), 0);
    QCOMPARE(uart->sentFrames.back()[4], static_cast<std::uint8_t>(R8I3cMasterController::kOpRoleHandover));
    QCOMPARE(panel.wizardSession()->kind(), R8I3cWizardKind::SlaveOnly);

    // 6. Switch transport to Linux I2C-Dev -> gated writeByte & readByte enforce 8-bit shifted address!
    panel.findChild<QComboBox *>(QStringLiteral("r9D13MasterTransportCombo"))->setCurrentIndex(1);
    panel.findChild<QComboBox *>(QStringLiteral("r9D13MasterModeCombo"))->setCurrentIndex(16); // I2C Byte
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13MasterAddrEdit"))->setText(QStringLiteral("50"));
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13MasterCmdEdit"))->setText(QStringLiteral("05"));
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13MasterWrPayloadEdit"))->setText(QStringLiteral("7C"));
    panel.findChild<QSpinBox *>(QStringLiteral("r9D13MasterWrLenSpin"))->setValue(1);
    panel.findChild<QSpinBox *>(QStringLiteral("r9D13MasterRdLenSpin"))->setValue(0);
    QCOMPARE(panel.executeMasterTx(), 0);
    QCOMPARE(i2c->writeCalls, 1u);
    QCOMPARE(i2c->lastWriteAddr8, static_cast<std::uint8_t>(0xA0u));
    QCOMPARE(i2c->regs[GuiMockI2cDev::k(0x50u, 0x05u)], static_cast<std::uint8_t>(0x7Cu));

    panel.findChild<QSpinBox *>(QStringLiteral("r9D13MasterRdLenSpin"))->setValue(1);
    QCOMPARE(panel.executeMasterTx(), 0);
    QCOMPARE(i2c->readCalls, 1u);
    QCOMPARE(i2c->lastReadAddr8, static_cast<std::uint8_t>(0xA0u));
    QCOMPARE(panel.registerGrid(R9D13I3cSuitePanel::GridMasterRd).dumpBytes()[0], static_cast<std::uint8_t>(0x7Cu));
}

void R9D13GuiTest::testSlaveStatusTxRxAndEvents() {
    auto uart = std::make_shared<GuiMockI3cUart>();
    uart->devices.push_back(R8UsbSerialDevice("/dev/ttyACM0", "0483", "5740"));

    uart->autoResponder = [](const R8I3cFrame64 &tx, R8I3cFrame64 &rx) -> bool {
        if (tx[4] == R8I3cSlaveController::kOpUpdateStatus) {
            // b0=0xC5 (addressAssigned|i3cMode|slaveReadDone|slaveInWrite), b1=0, curOff=0x04, addr=0x22
            // bytesSent=0x0010, bytesWritten=0x0020, totalSlaves=3, odr=5, maxWr=64, maxRd=64, ibi=8
            const std::vector<std::uint8_t> st = {
                0xC5u, 0x00u, 0x04u, 0x22u,
                0x10u, 0x00u, 0x20u, 0x00u,
                0x03u, 0x05u, 0x40u, 0x00u,
                0x40u, 0x00u, 0x08u, 0x00u
            };
            rx = makeArbFrame(tx[4], 0u, 16u, 0u, st);
            return true;
        }
        if (tx[4] == R8I3cSlaveController::kOpGetRxBuffer) {
            const std::uint8_t off = tx[7];
            const std::uint8_t len = tx[6];
            std::vector<std::uint8_t> data(len, 0u);
            for (std::uint8_t i = 0u; i < len; ++i) {
                data[i] = static_cast<std::uint8_t>((off + i) ^ 0x55u);
            }
            rx = makeArbFrame(tx[4], 0u, len, off, data);
            return true;
        }
        return false;
    };

    R9PanelLiveContext ctx;
    ctx.transports.i3cUart = uart;
    ctx.suppressDialogs = true;

    R9D13I3cSuitePanel panel(ctx);
    panel.setAckWaitBudget(20000u, 1000u);

    // 1. Offline 16-byte status decode (no UART required)
    QVERIFY(panel.decodeOfflineSlaveStatusHex(
        QStringLiteral("C1 00 02 18 05 00 09 00 02 04 40 00 40 00 10 00")));
    QCOMPARE(panel.lastSlaveStatus().newAssignedAddress, static_cast<std::uint8_t>(0x18u));
    QVERIFY(panel.lastSlaveStatus().addressAssigned);
    QVERIFY(panel.lastSlaveStatus().i3cMode);
    QCOMPARE(panel.slaveStatusTable()->rowCount(), 22);
    QCOMPARE(uart->sendCalls, 0u);

    // 2. Connect and test Read-Only Live Slave Status (`0x28`)
    QCOMPARE(panel.connectUart(), 0);
    int confirmCalls = 0;
    panel.setConfirmHook([&confirmCalls](const QString &, const QString &) {
        ++confirmCalls;
        return false;
    });
    QCOMPARE(panel.readLiveSlaveStatus(), 0);
    QCOMPARE(confirmCalls, 0);
    QCOMPARE(panel.lastSlaveStatus().newAssignedAddress, static_cast<std::uint8_t>(0x22u));
    QCOMPARE(panel.lastSlaveStatus().bytesSent, static_cast<std::uint16_t>(16u));

    // 3. Write gate denies ALL Slave writes (`slave-tx`, config, HJ, ReqMaster)
    const unsigned sendsBeforeDenied = uart->sendCalls;
    QCOMPARE(panel.executeSlaveTxChunk(), -ECANCELED);
    QCOMPARE(panel.executeSlaveWriteFullTx256(), -ECANCELED);
    QCOMPARE(panel.runSlaveConfigure(), -ECANCELED);
    QCOMPARE(panel.runSlaveInitConfig(), -ECANCELED);
    QCOMPARE(panel.runSlaveHotJoin(true), -ECANCELED);
    QCOMPARE(panel.runSlaveRequestMastership(), -ECANCELED);
    QCOMPARE(uart->sendCalls, sendsBeforeDenied);

    // 4. Write gate approved -> Slave TX `0x29` places payload at frame[11..] (S10-B5 fix!)
    panel.setConfirmHook([](const QString &, const QString &) { return true; });
    panel.findChild<QSpinBox *>(QStringLiteral("r9D13SlaveTxOffsetSpin"))->setValue(0x10);
    panel.findChild<QLineEdit *>(QStringLiteral("r9D13SlaveTxPayloadEdit"))->setText(QStringLiteral("CA FE BA BE"));
    QCOMPARE(panel.executeSlaveTxChunk(), 0);
    const R8I3cFrame64 &tx29 = uart->sentFrames.back();
    QCOMPARE(tx29[4], static_cast<std::uint8_t>(R8I3cSlaveController::kOpSetTxBuffer));
    QCOMPARE(tx29[5], static_cast<std::uint8_t>(4u));
    QCOMPARE(tx29[7], static_cast<std::uint8_t>(0x10u));
    QCOMPARE(tx29[11], static_cast<std::uint8_t>(0xCAu));
    QCOMPARE(tx29[12], static_cast<std::uint8_t>(0xFEu));
    QCOMPARE(tx29[13], static_cast<std::uint8_t>(0xBAu));
    QCOMPARE(tx29[14], static_cast<std::uint8_t>(0xBEu));
    QCOMPARE(panel.registerGrid(R9D13I3cSuitePanel::GridSlaveTx).dumpBytes()[0x10u], static_cast<std::uint8_t>(0xCAu));

    // 5. Read-only Slave RX chunk (`0x2A`) and full 256-B RX grid
    panel.findChild<QSpinBox *>(QStringLiteral("r9D13SlaveRxOffsetSpin"))->setValue(0x20);
    panel.findChild<QSpinBox *>(QStringLiteral("r9D13SlaveRxLenSpin"))->setValue(4);
    QCOMPARE(panel.readSlaveRxChunk(), 0);
    QCOMPARE(panel.registerGrid(R9D13I3cSuitePanel::GridSlaveRx).dumpBytes()[0x20u],
             static_cast<std::uint8_t>(0x20u ^ 0x55u));
    QCOMPARE(panel.readSlaveFullRx256(), 0);
    QCOMPARE(panel.registerGrid(R9D13I3cSuitePanel::GridSlaveRx).dumpBytes()[0xFFu],
             static_cast<std::uint8_t>(0xFFu ^ 0x55u));

    // 6. Split-chunk partial UART RX reassembly (S10-B2) + HotJoin event (0x2B)
    const R8I3cFrame64 hjEvt = makeArbFrame(R8I3cSlaveController::kOpHotJoin, 0u, 0u, 0x36u);
    uart->pushRxFrameSplit(hjEvt, 23u);
    QCOMPARE(panel.pollSlaveEventsOnce(), 0); // first 23 bytes buffered
    QCOMPARE(panel.pollSlaveEventsOnce(), 0); // remaining 41 bytes complete frame!
    QCOMPARE(panel.lastSlaveStatus().newAssignedAddress, static_cast<std::uint8_t>(0x36u));
    QVERIFY(panel.busLogText().contains(QStringLiteral("Hot Join Acked")));
}

void R9D13GuiTest::testSpreadsheetGridFormulasAndCsvJson() {
    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    R9D13I3cSuitePanel panel(ctx);

    // 1. Load bytes & verify lossless Byte -> Word -> Dword LE repacking on 64-B Master Wr grid
    panel.setGridBufferIndex(R9D13I3cSuitePanel::GridMasterWr);
    QVERIFY(panel.loadGridHexBytes(QStringLiteral("10 20 30 40")));
    QCOMPARE(panel.gridTable()->rowCount(), 4);
    QCOMPARE(panel.gridTable()->columnCount(), 16);
    QCOMPARE(panel.gridTable()->item(0, 0)->text(), QStringLiteral("10"));

    panel.setGridViewMode(R8I3cGridViewMode::Word);
    QCOMPARE(panel.gridTable()->columnCount(), 8);
    QCOMPARE(panel.gridTable()->item(0, 0)->text(), QStringLiteral("2010"));
    QCOMPARE(panel.gridTable()->item(0, 1)->text(), QStringLiteral("4030"));

    panel.setGridViewMode(R8I3cGridViewMode::Dword);
    QCOMPARE(panel.gridTable()->columnCount(), 4);
    QCOMPARE(panel.gridTable()->item(0, 0)->text(), QStringLiteral("40302010"));

    // Return to Byte mode for formula tests
    panel.setGridViewMode(R8I3cGridViewMode::Byte);
    QCOMPARE(panel.gridTable()->item(0, 0)->text(), QStringLiteral("10"));
    QCOMPARE(panel.gridTable()->item(0, 1)->text(), QStringLiteral("20"));
    QCOMPARE(panel.gridTable()->item(0, 2)->text(), QStringLiteral("30"));
    QCOMPARE(panel.gridTable()->item(0, 3)->text(), QStringLiteral("40"));

    // 2. Formula evaluation: SUM, XOR, AVG, chained dependencies, bitwise shifts, RC notation
    // A1=0x10 (16), B1=0x20 (32), C1=0x30 (48), D1=0x40 (64)
    QVERIFY(panel.setGridCellInput(0, 4, QStringLiteral("=SUM(A1:D1)")));  // 160 = 0xA0
    QCOMPARE(panel.gridTable()->item(0, 4)->text(), QStringLiteral("A0"));
    QCOMPARE(panel.registerGrid(R9D13I3cSuitePanel::GridMasterWr).dumpBytes()[4], static_cast<std::uint8_t>(0xA0u));

    QVERIFY(panel.setGridCellInput(0, 5, QStringLiteral("=XOR(A1:D1)")));  // 0x10^0x20^0x30^0x40 = 0x40
    QCOMPARE(panel.gridTable()->item(0, 5)->text(), QStringLiteral("40"));

    QVERIFY(panel.setGridCellInput(0, 6, QStringLiteral("=AVG(A1:D1)")));  // 40 = 0x28
    QCOMPARE(panel.gridTable()->item(0, 6)->text(), QStringLiteral("28"));

    QVERIFY(panel.setGridCellInput(0, 7, QStringLiteral("=(R0C0 >> 4) | (R0C1 & 0xF0)"))); // 0x01 | 0x20 = 0x21
    QCOMPARE(panel.gridTable()->item(0, 7)->text(), QStringLiteral("21"));

    // Chained dependency: I1 = =E1+1 -> 0xA1; mutating A1 from 0x10 to 0x15 updates E1->0xA5 and I1->0xA6!
    QVERIFY(panel.setGridCellInput(0, 8, QStringLiteral("=E1 + 1")));
    QCOMPARE(panel.gridTable()->item(0, 8)->text(), QStringLiteral("A1"));
    QVERIFY(panel.setGridCellInput(0, 0, QStringLiteral("15")));
    QCOMPARE(panel.gridTable()->item(0, 4)->text(), QStringLiteral("A5"));
    QCOMPARE(panel.gridTable()->item(0, 8)->text(), QStringLiteral("A6"));

    // 3. Error guards: #DIV/0!, #CYCLE!, #REF!, #SYNTAX!
    const R9D13FormulaResult div0 = panel.evaluateFormulaForActiveGrid(QStringLiteral("=10 / 0"));
    QVERIFY(!div0.ok);
    QCOMPARE(div0.errorCode, QStringLiteral("#DIV/0!"));

    const R9D13FormulaResult refErr = panel.evaluateFormulaForActiveGrid(QStringLiteral("=P99 + 1"));
    QVERIFY(!refErr.ok);
    QCOMPARE(refErr.errorCode, QStringLiteral("#REF!"));

    const R9D13FormulaResult synErr = panel.evaluateFormulaForActiveGrid(QStringLiteral("=1 + * 2"));
    QVERIFY(!synErr.ok);
    QCOMPARE(synErr.errorCode, QStringLiteral("#SYNTAX!"));

    // Direct cycle detection in grid cells (Row 1: A2 = =B2+1, B2 = =A2+1)
    QVERIFY(panel.setGridCellInput(1, 0, QStringLiteral("=B2 + 1")));
    QVERIFY(!panel.setGridCellInput(1, 1, QStringLiteral("=A2 + 1")));
    QCOMPARE(panel.gridTable()->item(1, 1)->text(), QStringLiteral("#CYCLE!"));
    // Clear cycle cells before CSV/JSON round-trip
    QVERIFY(panel.setGridCellInput(1, 0, QStringLiteral("0")));
    QVERIFY(panel.setGridCellInput(1, 1, QStringLiteral("0")));

    // Put a comma-containing formula to verify RFC-4180 CSV quoting round-trip
    QVERIFY(panel.setGridCellInput(0, 9, QStringLiteral("=SUM(A1, B1)"))); // 0x15 + 0x20 = 0x35
    QCOMPARE(panel.gridTable()->item(0, 9)->text(), QStringLiteral("35"));

    // 4. CSV & JSON file export/import round-trip in QTemporaryDir
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString csvPath = tmp.path() + QStringLiteral("/grid.csv");
    const QString jsonPath = tmp.path() + QStringLiteral("/grid.json");
    QVERIFY(panel.exportGridToCsvFile(csvPath));
    QVERIFY(panel.exportGridToJsonFile(jsonPath));

    // Clear grid and restore from CSV
    QVERIFY(panel.loadGridHexBytes(QStringLiteral("00")));
    QCOMPARE(panel.gridTable()->item(0, 0)->text(), QStringLiteral("0"));
    QVERIFY(panel.importGridFromCsvFile(csvPath));
    QCOMPARE(panel.gridTable()->item(0, 0)->text(), QStringLiteral("15"));
    QCOMPARE(panel.gridTable()->item(0, 4)->text(), QStringLiteral("A5"));
    QCOMPARE(panel.gridTable()->item(0, 9)->text(), QStringLiteral("35"));
    QCOMPARE(panel.cellFormula(R9D13I3cSuitePanel::GridMasterWr, 0, 9), QStringLiteral("=SUM(A1, B1)"));

    // Clear grid and restore from JSON
    QVERIFY(panel.loadGridHexBytes(QStringLiteral("00")));
    QVERIFY(panel.importGridFromJsonFile(jsonPath));
    QCOMPARE(panel.gridTable()->item(0, 0)->text(), QStringLiteral("15"));
    QCOMPARE(panel.gridTable()->item(0, 8)->text(), QStringLiteral("A6"));
    QCOMPARE(panel.cellFormula(R9D13I3cSuitePanel::GridMasterWr, 0, 4), QStringLiteral("=SUM(A1:D1)"));
}

void R9D13GuiTest::testDecodersOfflineCaptureAndClose() {
    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    R9D13I3cSuitePanel panel(ctx);

    // 1. Error mask decode: SafeHardwareWrite vs FaithfulElfReplay (S10-B7 / D13-G-06)
    panel.setProtocolMode(R84S10Mode::SafeHardwareWrite);
    QVERIFY(panel.decodeErrorMaskHex(QStringLiteral("0x00200010")));
    QCOMPARE(static_cast<int>(panel.lastErrorDecode().messages.size()), 2);
    QCOMPARE(QString::fromStdString(panel.lastErrorDecode().messages[0]), QStringLiteral("Ill Format CCC"));
    QCOMPARE(QString::fromStdString(panel.lastErrorDecode().messages[1]), QStringLiteral("I3C Not Allowed"));
    QVERIFY(QString::fromStdString(panel.lastErrorDecode().combinedLog).startsWith(QStringLiteral("I3C Error ")));
    QVERIFY(!panel.lastErrorDecode().legacyMultiBitFanoutWitnessed);
    QVERIFY(!panel.lastErrorDecode().legacyNonNulBleedWitnessed);

    panel.setProtocolMode(R84S10Mode::FaithfulElfReplay);
    QVERIFY(panel.decodeErrorMaskHex(QStringLiteral("0x00200010")));
    QVERIFY(panel.lastErrorDecode().legacyMultiBitFanoutWitnessed);
    QVERIFY(panel.lastErrorDecode().legacyNonNulBleedWitnessed);

    // 2. ENTDAA decode (both 18-byte payload and 64-byte frame; Safe vs Faithful D13-G-06 clobber witness)
    panel.setProtocolMode(R84S10Mode::SafeHardwareWrite);
    // 18 bytes [11..28]: speed=1, ibiReq=1, ibiPay=1, off=0, virt=0, adv=1, role=0, pad=0,
    //                    dcr=0x13 00 00 00, mipiMid=0x04 01, idtsel=0, partId=0x34 12, mipiId=0x02
    QVERIFY(panel.decodeEntdaaHex(
        QStringLiteral("01 01 01 00 00 01 00 00 13 00 00 00 04 01 00 34 12 02")));
    QCOMPARE(panel.lastEntdaaDecode().dcr, 0x13u);
    QCOMPARE(panel.lastEntdaaDecode().mipiMid, static_cast<std::uint16_t>(0x0104u));
    QCOMPARE(panel.lastEntdaaDecode().partId, static_cast<std::uint16_t>(0x1234u));
    QVERIFY(!panel.lastEntdaaDecode().legacyEntdaaBcrDcrClobberedWitnessed);
    QVERIFY(!panel.lastEntdaaDecode().legacyVClamp2BleedWitnessed);
    QCOMPARE(panel.entdaaTable()->rowCount(), 13);

    panel.setProtocolMode(R84S10Mode::FaithfulElfReplay);
    QVERIFY(panel.decodeEntdaaHex(
        QStringLiteral("01 01 01 00 00 01 00 00 13 00 00 00 04 01 00 34 12 02")));
    QVERIFY(panel.lastEntdaaDecode().legacyEntdaaBcrDcrClobberedWitnessed);
    QVERIFY(panel.lastEntdaaDecode().legacyVClamp2BleedWitnessed);
    QVERIFY(QString::fromStdString(panel.lastEntdaaDecode().formattedLog).startsWith(QStringLiteral("PID MIPIMID ")));

    // 2b. W-03: runtime OCTOOL_SUPPRESS_DIALOGS env var must suppress all 3 QFileDialog sites
    // even if setSuppressDialogs(false) was called!
    {
        const bool hadEnv = qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS");
        const QByteArray oldEnv = hadEnv ? qgetenv("OCTOOL_SUPPRESS_DIALOGS") : QByteArray();
        qputenv("OCTOOL_SUPPRESS_DIALOGS", "1");
        panel.setSuppressDialogs(false);
        QVERIFY(!panel.importGridFromCsvFile(QString()));
        QCOMPARE(panel.lastError(), -EINVAL);
        QVERIFY(!panel.importGridFromJsonFile(QString()));
        QCOMPARE(panel.lastError(), -EINVAL);
        QVERIFY(!panel.loadOfflineCaptureFile(QString()));
        QCOMPARE(panel.lastError(), -EINVAL);
        panel.setSuppressDialogs(true);
        if (hadEnv) qputenv("OCTOOL_SUPPRESS_DIALOGS", oldEnv);
        else qunsetenv("OCTOOL_SUPPRESS_DIALOGS");
    }

    // 3. Raw 64-byte non-NUL "mes" frame decode (S10-B6 bounded <=60 B)
    panel.setProtocolMode(R84S10Mode::SafeHardwareWrite);
    const R8I3cFrame64 mes = makeMesFrame("I3C_READY", true);
    QStringList mesHex;
    for (std::size_t i = 0u; i < mes.size(); ++i) {
        mesHex.push_back(QString::number(mes[i], 16).toUpper().rightJustified(2, QLatin1Char('0')));
    }
    QVERIFY(panel.decodeRawRxFrameHex(mesHex.join(QLatin1Char(' '))));
    QVERIFY(panel.findChild<QPlainTextEdit *>(QStringLiteral("r9D13RawRxResultEdit"))
                ->toPlainText()
                .contains(QStringLiteral("I3C_READY")));

    // 4. Offline capture JSON load & suite snapshot export
    const QString captureJson = QStringLiteral(
        "{"
        "  \"policy\": \"safe\","
        "  \"wizard_kind\": \"slave\","
        "  \"error_mask\": \"0x00020100\","
        "  \"bytes\": [17, 34, 51, 68]"
        "}");
    QVERIFY(panel.loadOfflineCaptureJson(captureJson));
    QCOMPARE(static_cast<int>(panel.lastErrorDecode().messages.size()), 2); // TIMEOUT + Addr Nack
    QCOMPARE(panel.registerGrid(R9D13I3cSuitePanel::GridMasterWr).dumpBytes()[0], static_cast<std::uint8_t>(17u));

    const QJsonDocument snapDoc = QJsonDocument::fromJson(panel.exportSuiteSnapshotJson().toUtf8());
    QVERIFY(snapDoc.isObject());
    QCOMPARE(snapDoc.object().value(QStringLiteral("feature_id")).toString(), QStringLiteral("r9.d13.i3c_suite"));
    QCOMPARE(snapDoc.object().value(QStringLiteral("cli_command")).toString(), QStringLiteral("r9-i3c"));

    // 5. Clean close stops monitor & closes cleanly (S10-B10 safe even without open UART)
    panel.close();
    QVERIFY(!panel.isMonitorPollingActive());
}

QTEST_MAIN(R9D13GuiTest)
#include "r9_d13_gui_test.moc"
