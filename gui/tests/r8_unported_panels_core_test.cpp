// SPDX-License-Identifier: GPL-2.0-only
#include "r8_unported_panels.h"
#include "board_panel.h"
#include "bounded_json.h"

#include <array>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace octool::core;

namespace {

class TestClock final : public R8Clock {
public:
    std::uint64_t now = 0;
    unsigned delayCalls = 0;
    int failAfterDelays = -1;
    std::uint64_t nowUs() const override { return now; }
    int delayUs(std::uint32_t us) override {
        ++delayCalls;
        if (failAfterDelays >= 0 && static_cast<int>(delayCalls) > failAfterDelays) {
            return -ECANCELED;
        }
        now += us;
        return 0;
    }
};

class MockIgclBackend final : public R8IgclBackend {
public:
    int initErr = 0;
    std::uint32_t initCtlRc = 0;
    std::vector<R8ArcAdapterInfo> adapters;
    std::vector<std::uint32_t> waiverCalls;
    R8ArcTelemetrySnapshot nextSnapshot;
    int readErr = 0;
    unsigned closeCalls = 0;

    int init(std::uint32_t &ctlResult) override {
        ctlResult = initCtlRc;
        return initErr;
    }
    int enumerateAdapters(std::vector<R8ArcAdapterInfo> &out) override {
        out = adapters;
        return 0;
    }
    int setOverclockWaiver(std::uint32_t adapterIndex) override {
        waiverCalls.push_back(adapterIndex);
        return 0;
    }
    int readTelemetrySample(std::uint32_t, R8ArcTelemetrySnapshot &out) override {
        if (readErr != 0) return readErr;
        out = nextSnapshot;
        return 0;
    }
    void close() override { ++closeCalls; }
};

class MockCryoTransport final : public R8CryoTransport {
public:
    int openErr = 0;
    unsigned closeCalls = 0;
    bool corruptRxHeader = false;
    bool corruptRxCmd = false;
    bool corruptRxCrc = false;
    R8CryoCrcMode replyCrcMode = R8CryoCrcMode::SafeUnsigned;
    std::map<std::uint8_t, std::uint32_t> readReplies;
    std::vector<std::pair<std::uint8_t, std::uint32_t>> sentLog;

    int openDevice(const std::string &) override { return openErr; }
    int exchangeFrame(const std::uint8_t tx[8], std::uint8_t rx[8]) override {
        const std::uint8_t cmd = tx[1];
        const std::uint32_t payload =
            static_cast<std::uint32_t>(tx[2]) |
            (static_cast<std::uint32_t>(tx[3]) << 8) |
            (static_cast<std::uint32_t>(tx[4]) << 16) |
            (static_cast<std::uint32_t>(tx[5]) << 24);
        sentLog.push_back(std::make_pair(cmd, payload));

        std::uint32_t respPayload = 0;
        const auto it = readReplies.find(cmd);
        if (it != readReplies.end()) respPayload = it->second;

        rx[0] = corruptRxHeader ? 0x55u : 0xAAu;
        if (cmd == 0x00u) {
            rx[1] = 0x00u;
        } else {
            const std::uint8_t good = static_cast<std::uint8_t>((cmd + 0x7Fu) & 0xFFu);
            rx[1] = corruptRxCmd ? static_cast<std::uint8_t>(good ^ 1u) : good;
        }
        rx[2] = static_cast<std::uint8_t>(respPayload & 0xFFu);
        rx[3] = static_cast<std::uint8_t>((respPayload >> 8) & 0xFFu);
        rx[4] = static_cast<std::uint8_t>((respPayload >> 16) & 0xFFu);
        rx[5] = static_cast<std::uint8_t>((respPayload >> 24) & 0xFFu);
        std::uint16_t crc = r8CryoCrc16Ccitt(rx, 6, replyCrcMode);
        if (corruptRxCrc) crc ^= 0x0001u;
        rx[6] = static_cast<std::uint8_t>(crc & 0xFFu);
        rx[7] = static_cast<std::uint8_t>((crc >> 8) & 0xFFu);
        return 0;
    }
    void closeDevice() override { ++closeCalls; }
};

struct SmbOp {
    std::string kind;
    std::uint8_t addr;
    std::uint8_t cmd;
    std::uint16_t val;
    SmbOp(const std::string &k = std::string(), std::uint8_t a = 0,
          std::uint8_t c = 0, std::uint16_t v = 0)
        : kind(k), addr(a), cmd(c), val(v) {}
};

class MockSmbusTransport final : public R8SmbusI2cTransport {
public:
    std::map<std::uint8_t, R8BusProbeStatus> probeMap;
    std::map<std::uint8_t, bool> auraPresent;
    std::vector<SmbOp> ops;
    int failOnWriteOpIndex = -1;
    int writeCount = 0;

    R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *diag) override {
        const auto it = probeMap.find(address);
        const R8BusProbeStatus st = (it != probeMap.end()) ? it->second : R8BusProbeStatus::Miss;
        if (diag) diag->error = (st == R8BusProbeStatus::BusError) ? -EIO : 0;
        return st;
    }
    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, R8BusStatus *) override {
        out = 0;
        ops.push_back({"rb", address, command, 0});
        const auto it = auraPresent.find(address);
        if (it != auraPresent.end() && it->second) {
            out = 0x5Au;
            return 0;
        }
        return -ENXIO;
    }
    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, R8BusStatus *) override {
        ++writeCount;
        if (failOnWriteOpIndex >= 0 && writeCount >= failOnWriteOpIndex) return -EIO;
        ops.push_back({"wb", address, command, value});
        return 0;
    }
    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *) override {
        out = 0;
        return -ENOSYS;
    }
    int writeWord(std::uint8_t address, std::uint8_t command,
                  std::uint16_t value, R8BusStatus *) override {
        ++writeCount;
        if (failOnWriteOpIndex >= 0 && writeCount >= failOnWriteOpIndex) return -EIO;
        ops.push_back({"ww", address, command, value});
        return 0;
    }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                  std::uint8_t *, std::size_t, R8BusStatus *) override {
        return -ENOSYS;
    }
    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *, std::size_t, R8BusStatus *) override {
        ++writeCount;
        if (failOnWriteOpIndex >= 0 && writeCount >= failOnWriteOpIndex) return -EIO;
        const std::uint8_t c = (cmd && cmdLen > 0) ? cmd[0] : 0u;
        ops.push_back({"sb", address, c, 0});
        return 0;
    }
    int resetController() override { return 0; }
};

class MockSerialTransport final : public R8SerialTransport {
public:
    std::vector<std::string> ports;
    std::string openedPort;
    std::uint32_t openedTx = 0;
    std::uint32_t openedRx = 0;
    std::vector<std::uint8_t> writtenBytes;
    std::vector<std::uint8_t> rxQueue;
    std::vector<std::uint8_t> boundCapture;
    std::size_t lastPackSize = 0;
    unsigned closeCalls = 0;

    std::vector<std::string> enumeratePorts() override { return ports; }
    int openPort(const std::string &port, std::uint32_t txBaud, std::uint32_t rxBaud) override {
        openedPort = port;
        openedTx = txBaud;
        openedRx = rxBaud;
        return 0;
    }
    int writeBytes(const std::uint8_t *data, std::size_t len) override {
        writtenBytes.insert(writtenBytes.end(), data, data + len);
        return 0;
    }
    int readAvailable(std::vector<std::uint8_t> &out) override {
        out = rxQueue;
        rxQueue.clear();
        return 0;
    }
    int captureBound(std::size_t packSize, std::vector<std::uint8_t> &out) override {
        lastPackSize = packSize;
        out = boundCapture;
        return 0;
    }
    void closePort() override { ++closeCalls; }
};

class MockWheaSource final : public R8WheaLogSource {
public:
    std::vector<std::string> xmlLines;
    std::vector<std::string> mceLines;
    R8LinuxRasSummary rasSummary;
    bool enableRasSummary = false;
    std::map<std::uint32_t, int> apicMap;
    std::map<std::uint32_t, std::string> pidMap;

    int fetchEventXmlLines(std::vector<std::string> &linesOut) override {
        linesOut = xmlLines;
        return 0;
    }
    int resolveApicToThread(std::uint32_t apicId, int &threadIdOut) override {
        const auto it = apicMap.find(apicId);
        if (it == apicMap.end()) return -ENOENT;
        threadIdOut = it->second;
        return 0;
    }
    int resolvePidToName(std::uint32_t pid, std::string &nameOut) override {
        const auto it = pidMap.find(pid);
        if (it == pidMap.end()) return -ENOENT;
        nameOut = it->second;
        return 0;
    }
    int fetchLinuxMceFallback(std::vector<std::string> &mceLinesOut) override {
        if (mceLines.empty()) return -ENOENT;
        mceLinesOut = mceLines;
        return 0;
    }
    int fetchLinuxRasSummary(R8LinuxRasSummary &summaryOut) override {
        if (!enableRasSummary) {
            summaryOut = R8LinuxRasSummary();
            return -ENOENT;
        }
        summaryOut = rasSummary;
        return 0;
    }
};

class MockEcTransport final : public R8EcTransport {
public:
    std::array<std::array<std::uint8_t, 256>, 8> pages;
    bool failStop = false;
    bool failStart = false;
    int forceReadErr = 0;
    int forceWriteErr = 0;
    unsigned stopCalls = 0;
    unsigned startCalls = 0;
    bool stopped = false;

    std::vector<std::uint8_t> statusScript;
    std::size_t statusPos = 0;
    std::uint8_t defaultSmbStatus = 0x80u;
    bool preserveStaleDataOnError = false;
    bool forceSmbTimeout = false;
    int timeoutOnTriggerNumber = -1;
    int triggerCounter = 0;

    std::map<std::uint32_t, std::array<std::uint8_t, 4>> regs;
    std::map<std::uint32_t, std::uint16_t> mfrSubs;
    std::vector<std::uint8_t> addressedTargets;
    std::vector<std::array<std::uint8_t, 4>> mfrWriteLog;
    std::vector<std::uint8_t> ecWriteBankLog;
    std::uint8_t activePage = 0;
    std::uint8_t lastMfrSub = 0;

    MockEcTransport() {
        for (std::size_t i = 0; i < pages.size(); ++i) pages[i].fill(0);
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        out = 0;
        if (forceReadErr != 0) return forceReadErr;
        if (bank >= pages.size()) return -EINVAL;
        if (bank == 0 && offset == 0x01) {
            if (forceSmbTimeout ||
                (timeoutOnTriggerNumber > 0 && triggerCounter == timeoutOnTriggerNumber)) {
                out = 0x00u;
                return 0;
            }
            if (statusPos < statusScript.size()) {
                out = statusScript[statusPos++];
                return 0;
            }
            out = defaultSmbStatus;
            return 0;
        }
        out = pages[bank][offset];
        return 0;
    }

    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        if (forceWriteErr != 0) return forceWriteErr;
        if (bank >= pages.size()) return -EINVAL;
        pages[bank][offset] = value;
        ecWriteBankLog.push_back(bank);
        if (bank == 0 && offset == 0x00) {
            ++triggerCounter;
            handleSmb(value);
        }
        return 0;
    }

    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        out = 0;
        std::uint8_t lo = 0, hi = 0;
        int rc = readEcRamByte(bank, offset, lo);
        if (rc) return rc;
        rc = readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), hi);
        if (rc) return rc;
        out = static_cast<std::uint16_t>(static_cast<unsigned>(lo) | (static_cast<unsigned>(hi) << 8));
        return 0;
    }

    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        int rc = writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xFFu));
        if (rc) return rc;
        return writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u),
                              static_cast<std::uint8_t>((value >> 8) & 0xFFu));
    }

    int stopEc() override {
        if (failStop) return -EIO;
        ++stopCalls;
        stopped = true;
        pages[4][0x00] = 0x00;
        return 0;
    }

    int startEc() override {
        if (failStart) return -EIO;
        ++startCalls;
        stopped = false;
        pages[4][0x00] = 0x02;
        return 0;
    }

    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOSYS; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOSYS; }

    void setRegByte(std::uint8_t muxOrPage, std::uint8_t addr, std::uint8_t reg, std::uint8_t v) {
        const std::uint32_t k = (static_cast<std::uint32_t>(muxOrPage) << 16) |
                                (static_cast<std::uint32_t>(addr) << 8) | reg;
        regs[k][0] = v;
    }
    void setRegWord(std::uint8_t page, std::uint8_t addr, std::uint8_t reg, std::uint16_t v) {
        const std::uint32_t k = (static_cast<std::uint32_t>(page) << 16) |
                                (static_cast<std::uint32_t>(addr) << 8) | reg;
        regs[k][0] = static_cast<std::uint8_t>(v & 0xFFu);
        regs[k][1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    }
    void setMfrSub(std::uint8_t page, std::uint8_t addr, std::uint8_t sub, std::uint16_t v) {
        const std::uint32_t k = (static_cast<std::uint32_t>(page) << 16) |
                                (static_cast<std::uint32_t>(addr) << 8) | sub;
        mfrSubs[k] = v;
    }

private:
    void handleSmb(std::uint8_t op) {
        const std::uint8_t addr = pages[0][0x02];
        const std::uint8_t reg = pages[0][0x03];
        const std::uint8_t mux = pages[0][0x28];
        addressedTargets.push_back(addr);

        if (preserveStaleDataOnError) {
            const std::uint8_t nextSt =
                (statusPos < statusScript.size()) ? statusScript[statusPos] : defaultSmbStatus;
            if ((nextSt & 0x80u) != 0u && (nextSt & 0x1Fu) != 0u) {
                return;
            }
        }

        const std::uint8_t bank = (mux != 0) ? mux : activePage;
        const std::uint32_t key = (static_cast<std::uint32_t>(bank) << 16) |
                                  (static_cast<std::uint32_t>(addr) << 8) | reg;

        if (op == 0x06) {
            if (reg == 0x00) activePage = pages[0][0x04];
            regs[key][0] = pages[0][0x04];
        } else if (op == 0x07) {
            auto it = regs.find(key);
            pages[0][0x04] = (it != regs.end()) ? it->second[0] : 0;
        } else if (op == 0x08) {
            regs[key][0] = pages[0][0x04];
            regs[key][1] = pages[0][0x05];
        } else if (op == 0x09) {
            auto it = regs.find(key);
            if (it != regs.end()) {
                pages[0][0x04] = it->second[0];
                pages[0][0x05] = it->second[1];
            } else {
                pages[0][0x04] = 0;
                pages[0][0x05] = 0;
            }
        } else if (op == 0x0A && reg == 0xCD) {
            std::array<std::uint8_t, 4> pkt = {{
                pages[0][0x04], pages[0][0x05], pages[0][0x06], pages[0][0x07]
            }};
            mfrWriteLog.push_back(pkt);
            if (pkt[0] == 0x01u) {
                const std::uint32_t mk = (static_cast<std::uint32_t>(activePage) << 16) |
                                         (static_cast<std::uint32_t>(addr) << 8) | pkt[1];
                mfrSubs[mk] = static_cast<std::uint16_t>(
                    static_cast<unsigned>(pkt[2]) | (static_cast<unsigned>(pkt[3]) << 8));
            } else if (pkt[0] == 0x00u && pkt[1] != 0x00u) {
                lastMfrSub = pkt[1];
            }
        } else if (op == 0x0B && reg == 0xCD) {
            const std::uint32_t mk = (static_cast<std::uint32_t>(activePage) << 16) |
                                     (static_cast<std::uint32_t>(addr) << 8) | lastMfrSub;
            const auto it = mfrSubs.find(mk);
            const std::uint16_t val = (it != mfrSubs.end()) ? it->second : 0;
            pages[0][0x04] = 0x00u;
            pages[0][0x05] = lastMfrSub;
            pages[0][0x06] = static_cast<std::uint8_t>(val & 0xFFu);
            pages[0][0x07] = static_cast<std::uint8_t>((val >> 8) & 0xFFu);
        }
    }
};

void testBody1ArcMonitor() {
    {
        MockIgclBackend igcl;
        igcl.initCtlRc = 0x40000026u;
        R8ArcMonitorController ctrl(&igcl);
        const R8ArcOpenResult r = ctrl.open();
        assert(r.error == -ENODEV);
        assert(r.ctlResult == 0x40000026u);
        assert(r.processExitAvoided);
        assert(r.status == "igcl_load_error");
        assert(r.dialogMessage == "No Device!");
        assert(!ctrl.isOpen());
        assert(igcl.closeCalls == 0);
    }

    {
        MockIgclBackend igcl;
        igcl.adapters.push_back({0, 2u, "Non-GPU"});
        R8ArcMonitorController ctrl(&igcl);
        const R8ArcOpenResult r = ctrl.open();
        assert(r.error == -ENODEV);
        assert(r.dialogMessage == "No Device!");
        assert(igcl.closeCalls == 1u);
    }

    {
        MockIgclBackend igcl;
        igcl.adapters.push_back({0, 1u, "Arc A770"});
        R8ArcTelemetrySnapshot s;
        s.power.valid = true;
        s.power.gpuEnergyJ = 100.0;
        s.power.vramEnergyJ = 20.0;
        s.power.gpuVoltageV = 1.05;
        s.power.vramVoltageV = 1.35;
        s.power.gpuFreqMhz = 2400.0;
        s.power.vramFreqMts = 17500.0;
        s.power.vramEffFreqMts = 17500.0;
        s.power.gpuTempC = 62.5;
        s.power.vramTempC = 68.0;
        s.power.gpuActivityPct = 95.0;
        s.power.renderActivityPct = 90.0;
        s.power.mediaActivityPct = 5.0;
        s.power.fanSpeedRpm = 1850.0;
        s.power.vramReadBwGibs = 256.5;
        s.power.vramWriteBwGibs = 128.25;
        s.power.vramFreqUnit = 1u; // GT/s
        s.power.vramEffFreqUnit = 2u; // MT/s
        s.frequencies.push_back(R8ArcFrequencyDomain(
            "Gpu_Hand", true, 2400.0, 2400.0, 2100.0, 300.0, 2400.0, 300.0, 0x09u,
            true, 2350.0, 2500.0, 123u, 1.05, 2600.0));
        s.frequencies.push_back({"Mem_Hand", false, 0, 0, 0, 0, 0, 0, 0});
        s.memoryModules.push_back({"Device", true, 256u, 16ULL * 1073741824ULL, 16ULL * 1073741824ULL, R8ArcMemoryType::Gddr6});
        s.engines.push_back({"Gt_Engine", true, 92.0});
        s.powerDomains.push_back(R8ArcPowerDomain(
            "PwrHandle0", true, 30000.0, 225000.0, 250000.0, 28.0, true, 240000.0, 300000.0, 280000.0));
        s.temperatures.push_back({"Gpu_TSTS", true, 62.5});
        s.fans.push_back({"Fan0", false, 0.0});
        s.pci.available = true;
        s.pci.domain = 0u;
        s.pci.maxGen = 4;
        s.pci.maxWidth = 16;
        s.pci.maxBwGibs = 32.0;
        s.pci.currentGen = 4;
        s.pci.currentWidth = 16;
        s.pci.currentMaxBwGibs = 32.0;
        igcl.nextSnapshot = s;

        {
            R8ArcMonitorController ctrl(&igcl);
            const R8ArcOpenResult o = ctrl.open();
            assert(o.error == 0 && o.status == "ok");
            assert(igcl.waiverCalls.size() == 1u && igcl.waiverCalls[0] == 0u);

            const R8ArcRefreshResult t0 = ctrl.refresh(0, 1000000000LL);
            assert(t0.error == 0);
            assert(t0.gpuPowerW == 0.0 && t0.vramPowerW == 0.0);

            igcl.nextSnapshot.power.gpuEnergyJ = 200.0;
            igcl.nextSnapshot.power.vramEnergyJ = 35.0;
            const R8ArcRefreshResult t1 = ctrl.refresh(0, 1500000000LL);
            assert(t1.error == 0);
            assert(std::fabs(t1.gpuPowerW - 200.0) < 1e-6);
            assert(std::fabs(t1.vramPowerW - 30.0) < 1e-6);
            assert(t1.formattedText.find("200.00 W") != std::string::npos);
            assert(t1.formattedText.find("30.00 W") != std::string::npos);
            assert(t1.formattedText.find("GDDR6") != std::string::npos);
            assert(t1.formattedText.find("GT/s") != std::string::npos);
            assert(t1.formattedText.find("Yes") != std::string::npos);
            assert(t1.formattedText.find("PL1|TjMax") != std::string::npos);
            assert(t1.formattedText.find("Domain0") != std::string::npos);
            assert(t1.formattedText.find("N/A") != std::string::npos);

            assert(ctrl.computeGpuPowerW(210.0, 1500000000LL) == 0.0);
            assert(ctrl.computeGpuPowerW(50.0, 2000000000LL) == 0.0);
            ctrl.close();
            ctrl.close();
            assert(igcl.closeCalls == 1u);
        }
        assert(igcl.closeCalls == 1u);
    }

    // D02-02 regression: IGCL ctl_mem_type_t exact enum alignment starting at Hbm = 0..Unknown = 15.
    assert(static_cast<int>(R8ArcMemoryType::Hbm) == 0);
    assert(static_cast<int>(R8ArcMemoryType::Ddr) == 1);
    assert(static_cast<int>(R8ArcMemoryType::Gddr6) == 12);
    assert(static_cast<int>(R8ArcMemoryType::Unknown) == 15);
    assert(std::string(r8ArcMemoryTypeName(R8ArcMemoryType::Hbm)) == "HBM");
    assert(std::string(r8ArcMemoryTypeName(R8ArcMemoryType::Gddr7)) == "GDDR7");
    assert(std::string(r8ArcMemoryTypeName(R8ArcMemoryType::Unknown)) == "UNKNOWN");
}

void testBody2CryoCooler() {
    {
        R8CryoCoolerController ctrl(nullptr);
        assert(ctrl.connect("/dev/ttyACM0") == -ENODEV);
        assert(!ctrl.isConnected());
        R8CryoTelemetry t;
        assert(ctrl.pollTelemetry(t) == -ENODEV);
        assert(ctrl.setEnableCryo(true) == -ENODEV);
    }

    {
        const std::uint8_t sample[6] = {0xAAu, 0x23u, 0x01u, 0x00u, 0x00u, 0x00u};
        std::uint32_t rawSafe = 0, rawLegacy = 0;
        const std::uint16_t crcSafe = r8CryoCrc16Ccitt(sample, 6, R8CryoCrcMode::SafeUnsigned, &rawSafe);
        const std::uint16_t crcLegacy = r8CryoCrc16Ccitt(sample, 6, R8CryoCrcMode::LegacySignedCharQuirk, &rawLegacy);
        assert(crcSafe == crcLegacy);
        assert((rawSafe >> 16) == 0u);
        assert((rawLegacy >> 16) != 0u);

        std::uint8_t tx[8] = {0};
        r8CryoEncodeFrame(0x23u, 1u, tx, R8CryoCrcMode::SafeUnsigned);
        assert(tx[0] == 0xAAu && tx[1] == 0x23u && tx[2] == 0x01u);
        const std::uint16_t embedded = static_cast<std::uint16_t>(tx[6] | (tx[7] << 8));
        assert(embedded == crcSafe);
        // F-09 regression: null output buffer is safely ignored (no dereference).
        r8CryoEncodeFrame(0x23u, 1u, nullptr, R8CryoCrcMode::SafeUnsigned);
    }

    assert(std::fabs(r8CryoDecodeTecVoltage(211u) - 10.0) < 1e-6);
    assert(std::fabs(r8CryoDecodeTecCurrent(93u) - (93.0 / 4.6545)) < 1e-6);
    assert(r8CryoFormatFwVersion(0x0501u) == "1.005");
    assert(r8CryoFormatFwVersion(0x0000u) == "0.000");
    assert(r8CryoFormatFwVersion(0x7802u) == "2.120");
    assert(r8CryoTelemetryFieldNames().size() == 16u);
    assert(r8CryoHeartbeatFlagNames().size() == 18u);

    {
        MockCryoTransport tr;
        const std::uint32_t hbMask = (1u << 0) | (1u << 1) | (1u << 12) | (1u << 15) | (1u << 17);
        tr.readReplies[0x00u] = hbMask;
        tr.readReplies[0x09u] = 3u;
        tr.readReplies[0x0Au] = 0x0C02u;
        tr.readReplies[0x01u] = r8CryoFloatToBits(-12.5f);
        tr.readReplies[0x1Fu] = r8CryoFloatToBits(31.25f);
        tr.readReplies[0x02u] = r8CryoFloatToBits(45.0f);
        tr.readReplies[0x03u] = r8CryoFloatToBits(10.5f);
        tr.readReplies[0x23u] = 211u;
        tr.readReplies[0x24u] = 47u;
        tr.readReplies[0x1Bu] = r8CryoFloatToBits(1.25f);
        tr.readReplies[0x08u] = 200u;
        tr.readReplies[0x04u] = r8CryoFloatToBits(-5.0f);
        tr.readReplies[0x05u] = r8CryoFloatToBits(100.0f);
        tr.readReplies[0x06u] = r8CryoFloatToBits(1.0f);
        tr.readReplies[0x07u] = r8CryoFloatToBits(0.5f);

        R8CryoCoolerController ctrl(&tr, R8CryoCrcMode::SafeUnsigned, true);
        assert(ctrl.connect("COM4") == 0);
        assert(ctrl.isConnected());

        R8CryoTelemetry tel;
        assert(ctrl.pollTelemetry(tel) == 0);
        assert(tel.hwVersion == 3u);
        assert(tel.fwVersion == "2.012");
        assert(std::fabs(tel.tecTempC - (-12.5f)) < 1e-4f);
        assert(std::fabs(tel.pcbTempC - 31.25f) < 1e-4f);
        assert(std::fabs(tel.tecVoltageV - 10.0) < 1e-5);
        assert(tel.heartbeatFlags[0] && tel.heartbeatFlags[1] && tel.heartbeatFlags[12] &&
               tel.heartbeatFlags[15] && tel.heartbeatFlags[17]);
        assert(!tel.heartbeatFlags[5] && !tel.heartbeatFlags[16]);
        assert(tel.lowPowerMode == 0u && tel.tempSensorMode == 1u);

        assert(ctrl.setRealtimeTelemetry(true) == 0 && ctrl.realtimeTelemetryEnabled());

        tr.sentLog.clear();
        assert(ctrl.setEnableCryo(true) == 0 && ctrl.cryoEnabled());
        assert(tr.sentLog.size() == 3u);
        assert(tr.sentLog[0].first == 0x15u && r8CryoBitsToFloat(tr.sentLog[0].second) == 100.0f);
        assert(tr.sentLog[1].first == 0x16u && r8CryoBitsToFloat(tr.sentLog[1].second) == 1.0f);
        assert(tr.sentLog[2].first == 0x17u && r8CryoBitsToFloat(tr.sentLog[2].second) == 0.0f);

        tr.sentLog.clear();
        assert(ctrl.setEnableCryo(false) == 0 && !ctrl.cryoEnabled());
        assert(tr.sentLog[0].first == 0x15u && r8CryoBitsToFloat(tr.sentLog[0].second) == 0.0f);

        tr.sentLog.clear();
        assert(ctrl.setUnregulated(true) == 0 && ctrl.unregulatedActive());
        assert(tr.sentLog.size() == 9u);
        const std::uint8_t expectedUnreg[9] = {0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1C, 0x1D};
        for (std::size_t i = 0; i < 9; ++i) assert(tr.sentLog[i].first == expectedUnreg[i]);
        assert(r8CryoBitsToFloat(tr.sentLog[0].second) == -30.0f);
        assert(r8CryoBitsToFloat(tr.sentLog[5].second) == -50.0f);
        assert(tr.sentLog[8].second == 255u);

        tr.sentLog.clear();
        R8CryoSettings custom;
        custom.powerLevel = 120u;
        assert(ctrl.applySettings(custom) == 0 && !ctrl.unregulatedActive());
        // D02-05 regression: applySettings() MUST send SetPowerLevel (0x1D) LAST (exact ELF order).
        assert(tr.sentLog.size() == 9u);
        for (std::size_t i = 0; i < 9; ++i) assert(tr.sentLog[i].first == expectedUnreg[i]);
        assert(tr.sentLog[8].first == 0x1Du && tr.sentLog[8].second == 120u);

        // F-09 regression: non-finite IEEE-754 RX float rejected with -EBADMSG.
        {
            const std::uint32_t savedTecTemp = tr.readReplies[0x01u];
            tr.readReplies[0x01u] = 0x7FC00000u; // quiet NaN
            R8CryoTelemetry nanTel;
            assert(ctrl.pollTelemetry(nanTel) == -EBADMSG);
            tr.readReplies[0x01u] = 0x7F800000u; // +Inf
            assert(ctrl.pollTelemetry(nanTel) == -EBADMSG);
            tr.readReplies[0x01u] = savedTecTemp;
        }

        tr.sentLog.clear();
        R8CryoSettings bad;
        bad.powerLevel = 300u;
        assert(ctrl.applySettings(bad) == -EINVAL);
        assert(tr.sentLog.empty());

        tr.corruptRxHeader = true;
        std::uint32_t out = 0;
        assert(ctrl.sendCommand(R8CryoCmd::GetTecTemp, 1, out) == -EBADMSG);
        tr.corruptRxHeader = false;
        tr.corruptRxCmd = true;
        assert(ctrl.sendCommand(R8CryoCmd::GetTecTemp, 1, out) == -EBADMSG);
        tr.corruptRxCmd = false;
        tr.corruptRxCrc = true;
        assert(ctrl.sendCommand(R8CryoCmd::GetTecTemp, 1, out) == -EBADMSG);
        tr.corruptRxCrc = false;

        ctrl.disconnect();
        assert(tr.closeCalls == 1u);
    }
}

void testBody3DramRgb() {
    {
        MockSmbusTransport bus;
        TestClock clk;
        R8DramRgbController ctrl(&bus, &clk);
        const R8DramRgbProbeResult p = ctrl.probeSlots();
        assert(p.error == -ENODEV);
        assert(p.boundary == "unsupported");
        assert(p.dialogMessage == "Not Supported!");
        assert(bus.writeCount == 0);
    }

    {
        MockSmbusTransport bus;
        TestClock clk;
        bus.probeMap[0xA0u] = R8BusProbeStatus::BusError;
        R8DramRgbController ctrl(&bus, &clk);
        const R8DramRgbProbeResult p = ctrl.probeSlots();
        assert(p.error == -EIO && p.busFault && p.boundary == "bus_fault");
        assert(bus.writeCount == 0);
    }

    {
        MockSmbusTransport bus;
        TestClock clk;
        bus.probeMap[0xA0u] = R8BusProbeStatus::Hit;
        bus.probeMap[0xA4u] = R8BusProbeStatus::Hit;
        bus.auraPresent[0xE0u] = true;
        bus.auraPresent[0xE4u] = true;

        R8DramRgbController legacyCtrl(&bus, &clk, R8DramRgbPreambleMode::LegacySlotIndexQuirk);
        const R8DramRgbProbeResult lp = legacyCtrl.probeSlots();
        assert(lp.error == 0 && lp.dimmSlots.size() == 2u);
        assert(lp.dimmSlots[0].label == "Dimm 0" && lp.dimmSlots[1].label == "Dimm 1");
        bus.ops.clear();
        assert(legacyCtrl.applyDark(lp.dimmSlots[0]) == 0);
        assert(bus.ops[0].addr == 0x00u && bus.ops[0].cmd == 0x0Bu);
        // BUG-11 ELF parity (DRAM_RGB::set_dark): 0x0081 + 24 zeros BEFORE and AFTER 0x2080!
        assert(bus.ops.size() == 69u);
        assert(bus.ops[2].kind == "ww" && bus.ops[2].val == 0x0081u);
        assert(bus.ops[27].kind == "ww" && bus.ops[27].val == 0x2080u);
        assert(bus.ops[44].kind == "ww" && bus.ops[44].val == 0x0081u);
        for (std::size_t z = 0; z < 24u; ++z) {
            assert(bus.ops[3u + z].kind == "wb" && bus.ops[3u + z].cmd == 0x01u && bus.ops[3u + z].val == 0x00u);
            assert(bus.ops[45u + z].kind == "wb" && bus.ops[45u + z].cmd == 0x01u && bus.ops[45u + z].val == 0x00u);
        }

        bus.ops.clear();
        R8DramRgbController ctrl(&bus, &clk, R8DramRgbPreambleMode::SafeControllerAddress);
        const R8DramRgbProbeResult sp = ctrl.probeSlots();
        assert(sp.error == 0 && sp.dimmSlots.size() == 2u);
        assert(sp.dimmSlots[0].label == "Dimm e0" && sp.dimmSlots[1].label == "Dimm e4");
        const auto labels = ctrl.targetLabels();
        assert(labels.size() == 3u && labels[2] == "Synch");

        bus.ops.clear();
        assert(ctrl.applyMode(0, R8DramRgbMode::Static, R8DramRgbLed{0x11u, 0x22u, 0x33u}) == 0);
        assert(bus.ops[0].addr == 0xE0u && bus.ops[0].cmd == 0x0Bu && bus.ops[0].val == 0x00u);
        assert(bus.ops[1].kind == "sb" && bus.ops[1].addr == 0xE0u && bus.ops[1].cmd == 0x80u);
        assert(bus.ops[2].kind == "ww" && bus.ops[2].val == 0x0081u);
        assert(bus.ops[27].kind == "ww" && bus.ops[27].val == 0x2080u);
        assert(bus.ops[28].val == 0x01u && bus.ops[43].val == 0x01u);
        assert(bus.ops[44].kind == "ww" && bus.ops[44].val == 0x0081u);
        assert(bus.ops[45].val == 0x11u);
        assert(bus.ops[46].val == 0x33u);
        assert(bus.ops[47].val == 0x22u);

        assert(ctrl.applyMode(0, R8DramRgbMode::StaticPulsate, R8DramRgbLed{255, 0, 0}) == 0);
        assert(ctrl.animationActive());
        bus.ops.clear();
        assert(ctrl.stepAnimation() == 0);
        assert(bus.ops.size() == 25u && bus.ops[0].kind == "ww" && bus.ops[0].val == 0x0081u);

        ctrl.seedPrng(42u);
        assert(ctrl.applyMode(-1, R8DramRgbMode::RunningRandom, R8DramRgbLed{0, 0, 0}) == 0);
        assert(ctrl.animationActive());
        bus.failOnWriteOpIndex = bus.writeCount + 5;
        assert(ctrl.stepAnimation() == -EIO);
        assert(!ctrl.animationActive());
    }
}

void testBody4SerialMon() {
    {
        MockSerialTransport tr;
        R8SerialMonController ctrl(&tr);
        assert(ctrl.initialize() == 0);
        assert(ctrl.activePortIndex() == 0xFFu);
        assert(ctrl.txBaud() == 2000000u && ctrl.rxBaud() == 8000000u);
        assert(ctrl.sendText("AT") == -ENODEV);
    }

    {
        MockSerialTransport tr;
        tr.ports = {"COM3", "COM4"};
        R8SerialMonController ctrl(&tr);
        assert(ctrl.initialize() == 0);
        assert(ctrl.activePortIndex() == 0u && tr.openedPort == "COM3");
        assert(ctrl.setTxBaudText("abc") == -EINVAL);
        assert(ctrl.setRxBaudText("0") == -EINVAL);
        assert(ctrl.setTxBaudText("115200") == 0 && tr.openedTx == 115200u);

        assert(ctrl.sendText("PING") == 0 && tr.writtenBytes.size() == 4u);
        tr.rxQueue = {'O', 'K', '\n'};
        assert(ctrl.pollReceive() == 0 && ctrl.logText() == "OK\n");

        ctrl.setPaused(true);
        tr.rxQueue = {'X'};
        assert(ctrl.pollReceive() == 0 && ctrl.logText() == "OK\n");
        ctrl.setPaused(false);

        std::string dlg;
        assert(ctrl.buildSaveLogContent(dlg) == "OK\n" && dlg == "log.txt Saved!");

        tr.boundCapture = {10u, 20u, 30u};
        const R8SerialRecordResult rec = ctrl.runRecord();
        assert(rec.error == 0 && tr.lastPackSize == 210000u);
        assert(rec.recordCsv == "10,\n20,\n30,\n");
        assert(rec.dialogMessage == "record.csv Saved!");

        assert(ctrl.runSviDecode("").error == -ENODATA);
        assert(ctrl.runSviDecode("not_numbers").error == -ENODATA);
        // F-09 regressions: reject mixed garbage, embedded NUL, and safely handle negative ints.
        assert(ctrl.runSviDecode("0,garbage,4").error == -ENODATA);
        assert(ctrl.runSviDecode(std::string("7,\0,7", 5u)).error == -ENODATA);
        assert(ctrl.runSviDecode("-1,-2,-3,-4").error == 0);

        // D02-01 regression: 41 SVI3 register name table spot checks.
        assert(std::string(r8Svi3RegisterName(0x01u)) == "SVI3 Ver");
        assert(std::string(r8Svi3RegisterName(0x11u)) == "Nack Satus");
        assert(std::string(r8Svi3RegisterName(0x27u)) == "OCP_THRESH");
        assert(std::string(r8Svi3RegisterName(0x46u)) == "DEBUG_OUTPUT_OVERRIDE");
        assert(std::string(r8Svi3RegisterName(0x57u)) == "GEN_PURPOSE_7");
        assert(std::string(r8Svi3RegisterName(0xFFu)).empty());

        // Helper for real 3-wire SVI3 waveforms: bit 2 = SVC (clock), bit 0 = SVD, bit 1 = SVT.
        auto mirrorU16 = [](std::uint16_t v, int bits) -> std::uint16_t {
            unsigned out = 0u;
            unsigned cur = static_cast<unsigned>(v);
            for (int i = 0; i < bits; ++i) {
                out = (out << 1u) | (cur & 1u);
                cur >>= 1u;
            }
            return static_cast<std::uint16_t>(out);
        };
        auto emitClk = [](std::ostringstream &os, int svd, int svt) {
            const int low = (svd & 1) | ((svt & 1) << 1);
            const int high = low | 4; // SVC = bit 2
            os << low << ",\n" << high << ",\n";
        };
        auto emitBitsSvd = [&](std::ostringstream &os, std::uint16_t value, int bits) {
            const std::uint16_t wire = mirrorU16(value, bits);
            for (int b = 0; b < bits; ++b) emitClk(os, (wire >> b) & 1, 1);
        };
        auto emitAckSvt = [&](std::ostringstream &os, std::uint8_t statusCode) {
            emitClk(os, 0, 0);
            emitClk(os, 0, 0); // 2 consecutive SVT=0 -> "Slave Ack"
            const std::uint8_t wire = static_cast<std::uint8_t>(mirrorU16(statusCode, 2));
            emitClk(os, 0, wire & 1u);
            emitClk(os, 0, (wire >> 1u) & 1u);
        };

        // 1) Write Cmd (type=2 -> wire cmd byte 0x08), Reg 0x27 (OCP_THRESH), Data 0xA5, CRC 0x5, End 0x1, Completed Ack (1)
        // 2) Read Cmd (type=3 -> wire cmd byte 0x18), Reg 0x11 (Nack Satus), CRC 0x3, End 0x2, Nack Invalid Cmd (2)
        // 3) VID Cmd (addr=0x15, 9-bit VID=0x1A5 = 421), CRC 0x6, End 0x0, Completed Ack (1)
        // 4) ADR_SEL (addr=0x2A), CRC 0x2, End 0x3, Nack Comm Error (3)
        // 5) Global Command Initialization (type=7, val=0 -> wire cmd 0x1C), Slave Enum (3 slaves)
        // 6) Partial packet interrupted by 501 idle-high samples (value 7) -> FSM resets cleanly!
        std::ostringstream sviCsv;
        // Packet 1: Write Cmd
        emitClk(sviCsv, 0, 1);
        emitClk(sviCsv, 1, 1); // Start bit
        {
            const std::uint8_t cmdWrite = static_cast<std::uint8_t>(mirrorU16(2u, 3) << 2u);
            for (int b = 0; b < 8; ++b) emitClk(sviCsv, (cmdWrite >> b) & 1, 1);
        }
        emitBitsSvd(sviCsv, 0x27u, 8);
        emitBitsSvd(sviCsv, 0xA5u, 8);
        emitBitsSvd(sviCsv, 0x5u, 3);
        emitBitsSvd(sviCsv, 0x1u, 2);
        emitAckSvt(sviCsv, 1u);

        // Packet 2: Read Cmd + Nack Invalid Cmd
        emitClk(sviCsv, 0, 1);
        emitClk(sviCsv, 1, 1);
        {
            const std::uint8_t cmdRead = static_cast<std::uint8_t>(mirrorU16(3u, 3) << 2u);
            for (int b = 0; b < 8; ++b) emitClk(sviCsv, (cmdRead >> b) & 1, 1);
        }
        emitBitsSvd(sviCsv, 0x11u, 8);
        emitBitsSvd(sviCsv, 0x3u, 3);
        emitBitsSvd(sviCsv, 0x2u, 2);
        emitAckSvt(sviCsv, 2u);

        // Packet 3: VID Cmd with 9-bit VID = 0x1A5 (421 > 255!)
        emitClk(sviCsv, 0, 1);
        emitClk(sviCsv, 1, 1);
        {
            const std::uint16_t vidWire = mirrorU16(0x1A5u, 9);
            const std::uint8_t addrWire = static_cast<std::uint8_t>(mirrorU16(0x15u, 6));
            const std::uint8_t cmdVid = static_cast<std::uint8_t>(
                1u | ((addrWire & 0x3Fu) << 1u) | ((vidWire & 1u) << 7u));
            for (int b = 0; b < 8; ++b) emitClk(sviCsv, (cmdVid >> b) & 1, 1);
            for (int b = 1; b < 9; ++b) emitClk(sviCsv, (vidWire >> b) & 1, 1);
        }
        emitBitsSvd(sviCsv, 0x6u, 3);
        emitBitsSvd(sviCsv, 0x0u, 2);
        emitAckSvt(sviCsv, 1u);

        // Packet 4: ADR_SEL + Nack Comm Error
        emitClk(sviCsv, 0, 1);
        emitClk(sviCsv, 1, 1);
        {
            const std::uint8_t addrWire = static_cast<std::uint8_t>(mirrorU16(0x2Au, 6));
            const std::uint8_t cmdAdr = static_cast<std::uint8_t>(2u | ((addrWire & 0x3Fu) << 2u));
            for (int b = 0; b < 8; ++b) emitClk(sviCsv, (cmdAdr >> b) & 1, 1);
        }
        emitBitsSvd(sviCsv, 0x2u, 3);
        emitBitsSvd(sviCsv, 0x3u, 2);
        emitAckSvt(sviCsv, 3u);

        // Partial garbage frame aborted by 501 idle-high samples (SVC=1,SVD=1,SVT=1 -> 7)
        emitClk(sviCsv, 0, 1);
        emitClk(sviCsv, 1, 1);
        emitClk(sviCsv, 0, 1);
        for (int idle = 0; idle < 501; ++idle) sviCsv << "7,\n";

        // Packet 5: Global Command Initialization + 3 slaves enumerated
        emitClk(sviCsv, 0, 1);
        emitClk(sviCsv, 1, 1);
        {
            const std::uint8_t cmdInit = static_cast<std::uint8_t>(
                (mirrorU16(7u, 3) << 2u) | (mirrorU16(0u, 3) << 5u));
            for (int b = 0; b < 8; ++b) emitClk(sviCsv, (cmdInit >> b) & 1, 1);
        }
        emitBitsSvd(sviCsv, 0x7u, 3);
        emitBitsSvd(sviCsv, 0x1u, 2);
        emitClk(sviCsv, 0, 0);
        emitClk(sviCsv, 0, 1); // SLAVE_START_PACKET
        emitClk(sviCsv, 0, 0);
        emitClk(sviCsv, 0, 0);
        emitClk(sviCsv, 0, 0); // 3 slaves
        emitClk(sviCsv, 0, 1); // End slave count

        const R8SerialSviResult svi = ctrl.runSviDecode(sviCsv.str());
        assert(svi.error == 0 && svi.packets.size() == 5u);
        assert(svi.packets[0].cmdType == "Write Cmd" && svi.packets[0].regIndex == 0x27u &&
               svi.packets[0].regName == "OCP_THRESH" && svi.packets[0].data == 0xA5u &&
               svi.packets[0].crc == 0x5u && svi.packets[0].endPacket == 0x1u &&
               svi.packets[0].slaveAck && svi.packets[0].ackStatus == "Completed Ack");
        assert(svi.packets[1].cmdType == "Read Cmd" && svi.packets[1].regIndex == 0x11u &&
               svi.packets[1].regName == "Nack Satus" && !svi.packets[1].slaveAck &&
               svi.packets[1].ackStatus == "Nack Invalid Cmd");
        assert(svi.packets[2].cmdType == "VID Cmd" && svi.packets[2].address == 0x15u &&
               svi.packets[2].vid == 0x1A5u && svi.packets[2].slaveAck);
        assert(svi.packets[3].cmdType == "ADR_SEL" && svi.packets[3].address == 0x2Au &&
               !svi.packets[3].slaveAck && svi.packets[3].ackStatus == "Nack Comm Error");
        assert(svi.packets[4].cmdType == "Global Command" && svi.packets[4].data == 3u);
        assert(svi.debugMessageTxt.find("Start bit") != std::string::npos);
        assert(svi.debugMessageTxt.find("SLAVE_START_PACKET") != std::string::npos);
        assert(svi.debugMessageTxt.find("Number of Slaves 3") != std::string::npos);
        assert(svi.sviResultsCsv.find("Reg Indx: 0x27 , Data : 0xa5") != std::string::npos);
        assert(svi.dialogMessage == "svi_d Saved!");

        // Global Telemetry Request -> TELE_TIMEOUT after >8 clocks with SVT=1
        {
            std::ostringstream teleCsv;
            emitClk(teleCsv, 0, 1);
            emitClk(teleCsv, 1, 1);
            const std::uint8_t cmdTele = static_cast<std::uint8_t>(
                (mirrorU16(7u, 3) << 2u) | (mirrorU16(1u, 3) << 5u));
            for (int b = 0; b < 8; ++b) emitClk(teleCsv, (cmdTele >> b) & 1, 1);
            emitBitsSvd(teleCsv, 0x1u, 3);
            emitBitsSvd(teleCsv, 0x0u, 2);
            emitAckSvt(teleCsv, 1u);
            for (int c = 0; c < 10; ++c) emitClk(teleCsv, 0, 1);
            const R8SerialSviResult tRes = ctrl.runSviDecode(teleCsv.str());
            assert(tRes.error == 0 && tRes.packets.size() == 1u);
            assert(tRes.packets[0].ackStatus == "TELE_TIMEOUT");
            assert(tRes.debugMessageTxt.find("TELE_TIMEOUT") != std::string::npos);
        }

        tr.boundCapture = {0x01u};
        assert(ctrl.runSlewRate().error == -ENODATA);
        tr.boundCapture = {0x34u, 0x12u, 0xCDu, 0xABu};
        const R8SerialSlewResult slew = ctrl.runSlewRate();
        assert(slew.error == 0 && tr.lastPackSize == 180000u);
        assert(slew.samples.size() == 2u);
        assert(slew.samples[0].timeNs == 440.0 && slew.samples[0].rawCode == static_cast<double>(0x1234u));
        assert(slew.samples[1].timeNs == 880.0 && slew.samples[1].rawCode == static_cast<double>(0xABCDu));
        assert(slew.plotTitle == "Slew Rate" && slew.xAxisLabel == "Time in ns" && slew.yAxisLabel == "Voltage");
        // D02-08 optional trailing 2-byte hardware trailer drop
        const R8SerialSlewResult slewTrim = r8DecodeSlewRateBytes({0x34u, 0x12u, 0xCDu, 0xABu, 0xEEu, 0xFFu}, true);
        assert(slewTrim.error == 0 && slewTrim.samples.size() == 2u);
        assert(r8DecodeSlewRateBytes({0x34u, 0x12u}, true).error == -ENODATA);
    }
}

void testBody5WheaMonitor() {
    {
        MockWheaSource src;
        R8WheaMonitorController ctrl(&src);
        const R8WheaReport r = ctrl.poll();
        assert(r.error == 0 && !r.hasBootEvent && r.status == "no_boot_event");
    }

    {
        MockWheaSource src;
        src.mceLines = {"mce: [Hardware Error]: CPU 4: Bank 5"};
        R8WheaMonitorController ctrl(&src);
        const R8WheaReport r = ctrl.poll();
        assert(r.linuxMceFallbackUsed && r.status == "linux_mce_fallback");
        assert(r.formattedText.find("Bank 5") != std::string::npos);
    }

    {
        MockWheaSource src;
        src.apicMap[8u] = 4;
        src.pidMap[1234u] = "prime95.exe";
        src.xmlLines.push_back(
            "<Event><System><EventID>12</EventID><TimeCreated SystemTime='2026-12-25T10:00:00.000Z'/></System></Event>");
        src.xmlLines.push_back("<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-25T09:00:01.000Z' 'ApicId'>8< Execution ProcessID='1234'</Event>");
        src.xmlLines.push_back("<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-25T09:00:01.000Z' 'ApicId'>8< Execution ProcessID='1234'</Event>");
        src.xmlLines.push_back("<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-25T09:00:02.000Z' 'ApicId'>8< Execution ProcessID='1234'</Event>");
        src.xmlLines.push_back("<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-25T09:00:03.000Z' 'ApicId'>8< Execution ProcessID='1234'</Event>");
        src.xmlLines.push_back("<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-25T09:00:04.000Z' 'ApicId'>99< Execution ProcessID='9999'</Event>");
        for (int i = 0; i < 12; ++i) {
            std::string sec = (i < 10 ? "0" : "") + std::to_string(i);
            src.xmlLines.push_back(
                "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-25T10:05:" + sec +
                ".000Z' 'ApicId'>8< Execution ProcessID='1234'</Event>");
        }
        src.xmlLines.push_back("<Event>Microsoft-Windows-WHEA-Logger SystemTime='BAD' 'ApicId'>8< Execution ProcessID='1'</Event>");
        src.xmlLines.push_back("<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-25T10:06:00.000Z' Execution ProcessID='1'</Event>");

        R8WheaMonitorController ctrl(&src);
        const R8WheaReport r = ctrl.poll();
        assert(r.status == "ok" && r.hasBootEvent);
        assert(r.totalRecentBootErrors == 12u);
        assert(r.recentBoot.size() == 10u);
        assert(r.previousBoot.size() == 3u);
        assert(r.malformedRecordsSkipped == 2u);
        // D02-07: newest-first ordering (ELF backwards scan)
        assert(r.recentBoot[0].timestamp.timeStr == "10:05:11.000");
        assert(r.recentBoot[9].timestamp.timeStr == "10:05:02.000");
        assert(r.recentBoot[0].threadId == 4 && r.recentBoot[0].processName == "prime95.exe");
        assert(r.previousBoot[0].threadId == -1 && r.previousBoot[0].processName == "Unknown (9999)");
        assert(r.formattedText.find("Total WHEA Errors this boot: 12") != std::string::npos);
        assert(r.formattedText.find("Previous Boot WHEA Loggers: ") != std::string::npos);

        // D02-07 regression: strict '>' boot boundary (equal timestamp -> previousBoot) & optional ProcessID.
        const std::vector<std::string> edgeLines = {
            "<Event><System><EventID>12</EventID><TimeCreated SystemTime='2026-12-25T10:00:00.000Z'/></System></Event>",
            "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-25T10:00:00.000Z' 'ApicId'>4< Execution ProcessID='5'</Event>",
            "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-25T10:00:01.000Z' 'ApicId'>8<</Event>"
        };
        const R8WheaReport edgeRep = R8WheaMonitorController::parseLines(edgeLines, &src);
        assert(edgeRep.status == "ok" && edgeRep.malformedRecordsSkipped == 0u);
        assert(edgeRep.totalRecentBootErrors == 1u && edgeRep.recentBoot.size() == 1u);
        assert(edgeRep.recentBoot[0].pid == 0u && edgeRep.recentBoot[0].processName == "Unknown");
        assert(edgeRep.previousBoot.size() == 1u && edgeRep.previousBoot[0].timestamp.timeStr == "10:00:00.000");
    }

    // R16 Linux RAS / EDAC / APEI / /dev/kmsg parser: EL8 skx_edac "0 CE" + APEI {N} correlation
    {
        R8LinuxRasSummary ras;
        ras.kmsgAccessible = true;
        R8LinuxKmsgParseState st;

        // Real EL8 /dev/kmsg & dmesg samples:
        // - Partial ring-head APEI block {128} (event severity scrolled off, error_type infers corrected)
        // - Full APEI block {129} (fru_text + physical_address + error_type + DIMM location)
        // - Verbose 6-line skx_edac sub-lines (must NOT multiply 1 error 7x or count as MCE)
        // - "EDAC MC0: 0 CE memory read error ..." (must count max(1, 0) == 1!)
        // - Dictionary continuation lines starting with ' ' (must be skipped)
        // - 5-field /dev/kmsg CSV prefix with caller=T123
        const std::vector<std::string> kmsgLines = {
            "[ 3070.797574] {128}[Hardware Error]:   node: 0 card: 0 module: 0 rank: 0 bank: 2 device: 5 row: 9496 column: 1040 ",
            "[ 3070.797575] {128}[Hardware Error]:   error_type: 13, scrub corrected error",
            "[ 3070.797576] {128}[Hardware Error]:   DIMM location: NODE 0 CPU0_DIMM_A1 ",
            "[ 3070.797582] core: [Hardware Error]: Machine check events logged",
            "7,46360,643060638,-;EDAC skx MC0: HANDLING MCE MEMORY ERROR",
            " SUBSYSTEM=edac",
            " DEVICE=+edac:mc0",
            "7,46361,643060638,-;EDAC skx MC0: CPU 0: Machine Check Event: 0x0 Bank 255: 0x940000000000009f",
            "7,46362,643060639,-;EDAC skx MC0: TSC 0x0 ",
            "7,46363,643060639,-;EDAC skx MC0: ADDR 0x349fe9a80 ",
            "7,46364,643060639,-;EDAC skx MC0: MISC 0x0 ",
            "7,46365,643060640,-;EDAC skx MC0: PROCESSOR 0:0x806f8 TIME 1798868177 SOCKET 0 APIC 0x0",
            "4,46366,643060641,-;EDAC MC0: 0 CE memory read error on CPU_SrcID#0_MC#0_Chan#0_DIMM#0 (channel:0 slot:0 page:0x349fe9 offset:0xa80 grain:32 syndrome:0x0 -  err_code:0x0000:0x009f  SystemAddress:0x349fe9a80 ProcessorSocketId:0x0 MemoryControllerId:0x0)",
            "6,46370,643098000,-,caller=T42;{129}[Hardware Error]: Hardware error from APEI Generic Hardware Error Source: 0",
            "6,46371,643098001,-,caller=T42;{129}[Hardware Error]: It has been corrected by h/w and requires no further action",
            "6,46372,643098002,-,caller=T42;{129}[Hardware Error]: event severity: corrected",
            "6,46373,643098003,-,caller=T42;{129}[Hardware Error]:  Error 0, type: corrected",
            "6,46374,643098004,-,caller=T42;{129}[Hardware Error]:  fru_text: Card01, ChnA, DIMM0",
            "6,46375,643098005,-,caller=T42;{129}[Hardware Error]:   section_type: memory error",
            "6,46376,643098006,-,caller=T42;{129}[Hardware Error]:   physical_address: 0x0000000300d1cf80",
            "6,46377,643098007,-,caller=T42;{129}[Hardware Error]:   error_type: 13, scrub corrected error",
            "6,46378,643098008,-,caller=T42;{129}[Hardware Error]:   DIMM location: NODE 0 CPU0_DIMM_A1 ",
            "4,46379,643098010,-;core: [Hardware Error]: Machine check events logged",
            "4,46380,643098100,-;EDAC MC0: 0 CE memory read error on CPU_SrcID#0_MC#0_Chan#0_DIMM#0 (channel:0 slot:0 page:0x300d1c offset:0xf80 grain:32 syndrome:0x0 -  err_code:0x0000:0x009f  SystemAddress:0x300d1cf80)"
        };
        for (std::size_t i = 0; i < kmsgLines.size(); ++i) {
            r8ParseLinuxKmsgLine(kmsgLines[i], ras, st);
        }
        r8FinalizeLinuxRasSummary(ras, st);

        assert(ras.populated);
        assert(ras.kmsgRecordsScanned == 22u); // 24 lines minus 2 continuation lines starting with ' '
        assert(ras.kmsgApeiCorrectedCount == 2u);
        assert(ras.kmsgApeiUncorrectedCount == 0u);
        assert(ras.kmsgEdacCeEvents == 2u);
        assert(ras.kmsgEdacCeCountSum == 2u);
        assert(ras.kmsgEdacUeEvents == 0u);
        assert(ras.kmsgMceEvents == 2u);
        // No double-counting across APEI, EDAC, and MCE!
        assert(ras.totalCeErrors == 2u);
        assert(ras.totalUeErrors == 0u);
        assert(ras.dimmLabelsWithErrors.size() == 2u);
        assert(ras.dimmLabelsWithErrors[0] == "CPU_SrcID#0_MC#0_Chan#0_DIMM#0" ||
               ras.dimmLabelsWithErrors[1] == "CPU_SrcID#0_MC#0_Chan#0_DIMM#0");
        assert(ras.dimmLabelsWithErrors[0] == "NODE 0 CPU0_DIMM_A1" ||
               ras.dimmLabelsWithErrors[1] == "NODE 0 CPU0_DIMM_A1");
        assert(ras.recentEvents.size() == 6u);
        assert(ras.recentEvents[0].source == "edac");
        assert(ras.recentEvents[0].kmsgSeq == 46380u);
        assert(ras.recentEvents[0].physAddr == "0x300d1cf80");
        assert(ras.recentEvents[0].dimmLabel == "CPU_SrcID#0_MC#0_Chan#0_DIMM#0");
        assert(ras.recentEvents[0].errorCount == 1u);

        // Verify R8WheaMonitorController::poll() keeps backward-compatible status & prepends RAS summary
        MockWheaSource src;
        src.enableRasSummary = true;
        src.rasSummary = ras;
        src.mceLines = {"edac/mc0 name=Intel_10nm Socket#0 IMC#0 ce_count=0 ue_count=0"};
        R8WheaMonitorController ctrl(&src);
        const R8WheaReport rep = ctrl.poll();
        assert(rep.error == 0);
        assert(rep.linuxMceFallbackUsed);
        assert(rep.status == "linux_mce_fallback");
        assert(rep.totalRecentBootErrors == 2u);
        assert(rep.linuxRas.populated);
        assert(rep.linuxRas.totalCeErrors == 2u);
        assert(rep.formattedText.find("Linux RAS / EDAC / kmsg Summary:") != std::string::npos);
        assert(rep.formattedText.find("NODE 0 CPU0_DIMM_A1") != std::string::npos);
        assert(rep.formattedText.find("Linux MCE Fallback (1 entries):") != std::string::npos);
        assert(rep.formattedText.find("edac/mc0") != std::string::npos);
    }

    // R16 No double-counting across sysfs + kmsg + UE/Fatal + MCE CPU/Bank + recentEvents 32-cap
    {
        R8LinuxRasSummary ras;
        ras.kmsgAccessible = true;
        R8LinuxEdacMcInfo mc0;
        mc0.id = "mc0";
        mc0.mcName = "amd64_edac";
        mc0.ceCount = 5u;
        mc0.ueCount = 1u;
        R8LinuxEdacDimmInfo d0;
        d0.id = "dimm0";
        d0.label = "DIMM_B2";
        d0.ceCount = 5u;
        d0.ueCount = 1u;
        mc0.dimms.push_back(d0);
        ras.memoryControllers.push_back(mc0);

        R8LinuxKmsgParseState st;
        r8ParseLinuxKmsgLine(
            "3,100,1000000,-;EDAC MC0: 3 CE memory read error on DIMM_B2 (page:0x100 offset:0x40 grain:64)",
            ras, st);
        r8ParseLinuxKmsgLine(
            "2,101,1000010,-;EDAC MC1: 3 UE memory read error on DIMM_C1 (page:0x200 offset:0x80 grain:64)",
            ras, st);
        r8ParseLinuxKmsgLine(
            "2,102,1000020,-;{7}[Hardware Error]: Hardware error from APEI Generic Hardware Error Source: 1",
            ras, st);
        r8ParseLinuxKmsgLine(
            "2,103,1000021,-;{7}[Hardware Error]: event severity: fatal",
            ras, st);
        r8ParseLinuxKmsgLine(
            "2,104,1000022,-;{7}[Hardware Error]:  fru_text: Card02, ChnC, DIMM1",
            ras, st);
        r8ParseLinuxKmsgLine(
            "2,105,1000030,-;mce: [Hardware Error]: CPU 4: Machine Check Exception: 4 Bank 2: 0xba000000",
            ras, st);
        r8ParseLinuxKmsgLine(
            "2,106,1000031,-;mce: [Hardware Error]: TSC 0x123456",
            ras, st);
        r8FinalizeLinuxRasSummary(ras, st);

        // Sysfs CE=5 vs kmsg EDAC CE=3 vs APEI CE=0 -> max == 5
        assert(ras.edacSysfsCeTotal == 5u);
        assert(ras.totalCeErrors == 5u);
        // Sysfs UE=1 vs kmsg EDAC UE=3 vs APEI Fatal=1 -> max == 3
        assert(ras.edacSysfsUeTotal == 1u);
        assert(ras.kmsgApeiUncorrectedCount == 1u);
        assert(ras.totalUeErrors == 3u);
        // MCE CPU/Bank counted once (TSC sub-line skipped)
        assert(ras.kmsgMceEvents == 1u);
        assert(ras.recentEvents[0].source == "mce" && ras.recentEvents[0].cpu == 4 &&
               ras.recentEvents[0].severity == "uncorrected");

        // Verify page+offset physAddr synthesis when SystemAddress absent
        bool sawPageAddr = false;
        bool sawFruFallback = false;
        for (std::size_t i = 0; i < ras.recentEvents.size(); ++i) {
            if (ras.recentEvents[i].source == "edac" && ras.recentEvents[i].mcId == 1) {
                assert(ras.recentEvents[i].physAddr == "0x200080");
                sawPageAddr = true;
            }
            if (ras.recentEvents[i].source == "apei_ghes") {
                assert(ras.recentEvents[i].dimmLabel == "Card02, ChnC, DIMM1");
                assert(ras.recentEvents[i].severity == "fatal");
                sawFruFallback = true;
            }
        }
        assert(sawPageAddr && sawFruFallback);

        MockWheaSource src;
        src.enableRasSummary = true;
        src.rasSummary = ras;
        R8WheaMonitorController ctrl(&src);
        const R8WheaReport rep = ctrl.poll();
        assert(rep.totalRecentBootErrors == 8u); // max(5 + 3, 1) == 8
    }

    // R16 Clean host (0 errors) & recentEvents 32-event newest-first cap & pure MCE fallback
    {
        R8LinuxRasSummary clean;
        clean.kmsgAccessible = true;
        R8LinuxKmsgParseState st;
        r8ParseLinuxKmsgLine("6,1,100,-;Linux version 6.8.0", clean, st);
        r8ParseLinuxKmsgLine("6,2,200,-;EDAC MC: Ver: 3.0.0", clean, st);
        r8FinalizeLinuxRasSummary(clean, st);
        assert(clean.populated && clean.totalCeErrors == 0u && clean.totalUeErrors == 0u);
        assert(clean.kmsgMceEvents == 0u && clean.dimmLabelsWithErrors.empty());
        assert(clean.recentEvents.empty());

        R8LinuxRasSummary burst;
        burst.kmsgAccessible = true;
        R8LinuxKmsgParseState bst;
        for (unsigned i = 1u; i <= 45u; ++i) {
            r8ParseLinuxKmsgLine(
                "4," + std::to_string(i) + "," + std::to_string(i * 1000u) +
                ",-;core: [Hardware Error]: Machine check events logged",
                burst, bst);
        }
        r8FinalizeLinuxRasSummary(burst, bst);
        assert(burst.kmsgMceEvents == 45u);
        assert(burst.recentEvents.size() == 32u);
        assert(burst.recentEvents[0].kmsgSeq == 45u);
        assert(burst.recentEvents[31].kmsgSeq == 14u);

        MockWheaSource mceOnlySrc;
        mceOnlySrc.enableRasSummary = true;
        mceOnlySrc.rasSummary = burst;
        R8WheaMonitorController ctrl(&mceOnlySrc);
        const R8WheaReport rep = ctrl.poll();
        assert(rep.totalRecentBootErrors == 45u); // max(0 + 0, 45) == 45
    }
}

void testBody6ForceSensorCompat() {
    assert(r8ForceSensorMenuVisible(R8ForceSensorEdition::LegacyLinuxElf, "ROG EDITION 20"));
    assert(!r8ForceSensorMenuVisible(R8ForceSensorEdition::LegacyLinuxElf, "ROG MAXIMUS Z990 APEX"));
    assert(r8ForceSensorMenuVisible(R8ForceSensorEdition::LinuxElfR8, "ROG MAXIMUS Z990 APEX"));
    assert(r8ForceSensorMenuVisible(R8ForceSensorEdition::LinuxElfR8, "ROG MAXIMUS Z990 EXTREME"));
    assert(!r8ForceSensorMenuVisible(R8ForceSensorEdition::LinuxElfR8, "ROG EDITION 20"));

    const auto legSpec = r8ForceSensorDispatch(R8ForceSensorEdition::LegacyLinuxElf);
    assert(std::string(legSpec.widgetClass) == "PressureChartWidget");
    assert(legSpec.zoneCount == 4u && legSpec.overlayVectorSize == 4u && legSpec.supportsLedMode);

    const auto nvlSpec = r8ForceSensorDispatch(R8ForceSensorEdition::LinuxElfR8);
    assert(std::string(nvlSpec.widgetClass) == "NVLPressureChartWidget");
    assert(std::string(nvlSpec.windowTitle) == "Mount Compass");
    assert(nvlSpec.zoneCount == 8u && nvlSpec.overlayVectorSize == 8u && !nvlSpec.supportsLedMode);

    int mv = 0, pct = 0;
    std::int64_t gf = 0;
    r8ForceSensorLegacyConvert(0u, mv, pct, gf);
    assert(mv == 2400 && pct == 100 && gf == 489630LL);
    r8ForceSensorLegacyConvert(65535u, mv, pct, gf);
    assert(mv == 3200 && pct == 0 && gf == 10584LL);

    // BUG-12 ELF parity: r8ForceSensorWarmthColor applies QColor::lighter(108)
    const auto cBlue = r8ForceSensorWarmthColor(R8ForceSensorProtocol::Nvl8ZoneEcPage2, 0);
    assert(cBlue.r == 20 && cBlue.g == 20 && cBlue.b == 255);
    const auto cCyan = r8ForceSensorWarmthColor(R8ForceSensorProtocol::Nvl8ZoneEcPage2, 25);
    assert(cCyan.r == 20 && cCyan.g == 177 && cCyan.b == 255);
    const auto c37 = r8ForceSensorWarmthColor(R8ForceSensorProtocol::Nvl8ZoneEcPage2, 37);
    assert(c37.r == 62 && c37.g == 176 && c37.b == 248);
    const auto c87 = r8ForceSensorWarmthColor(R8ForceSensorProtocol::Nvl8ZoneEcPage2, 87);
    assert(c87.r == 255 && c87.g == 88 && c87.b == 93);
    // BUG-C4 Qt 5.15 centidegree hue quantization parity:
    const auto c94 = r8ForceSensorWarmthColor(R8ForceSensorProtocol::Nvl8ZoneEcPage2, 94);
    assert(c94.r == 255 && c94.g == 51 && c94.b == 52);
    const auto cRed = r8ForceSensorWarmthColor(R8ForceSensorProtocol::Nvl8ZoneEcPage2, 100);
    assert(cRed.r == 255 && cRed.g == 20 && cRed.b == 20);
    const auto cLegBlue = r8ForceSensorWarmthColor(R8ForceSensorProtocol::Legacy4ZoneEcPage3, 0);
    assert(cLegBlue.r == 20 && cLegBlue.g == 20 && cLegBlue.b == 255);

    {
        MockEcTransport ec;
        ec.pages[3][0x00] = 0x00; ec.pages[3][0x01] = 0x00;
        ec.pages[3][0x02] = 0x03; ec.pages[3][0x03] = 0x64;
        ec.pages[3][0x0C] = 0x03; ec.pages[3][0x0D] = 0xA2;
        ec.pages[3][0x26] = 0x04; ec.pages[3][0x27] = 0x00;
        ec.pages[1][0xA0] = 2u;

        R8ForceSensorCompatController leg(&ec, R8ForceSensorEdition::LegacyLinuxElf);
        const auto p = leg.poll();
        assert(p.error == 0 && p.zones.size() == 4u && p.ledMode == 2);
        assert(p.zones[0].percent == 100 && p.zones[3].percent == 0);
        assert(leg.writeLedMode(3) == 0 && ec.pages[1][0xA0] == 3u);

        for (std::uint8_t i = 0; i < 8u; ++i) ec.pages[2][0x0Bu + i] = static_cast<std::uint8_t>(10u * (i + 1u));
        R8ForceSensorCompatController nvl(&ec, R8ForceSensorEdition::LinuxElfR8);
        const auto np = nvl.poll();
        assert(np.error == 0 && np.zones.size() == 8u && np.ledMode == -1);
        assert(np.zones[0].percent == 10 && np.zones[7].percent == 80);

        ec.ecWriteBankLog.clear();
        assert(nvl.writeLedMode(1) == -EOPNOTSUPP);
        assert(ec.ecWriteBankLog.empty());

        ec.forceReadErr = -ETIMEDOUT;
        assert(nvl.poll().error == -ETIMEDOUT);
    }

    // R16 Force Sensor unpopulated 0xFFFF / 0xFF EC sentinel tests (Layer 1)
    {
        // Legacy 4-zone: all 4 Bank-3 pairs == 0xFFFF -> -ENODEV, empty zones, ledMode == -1
        MockEcTransport ec;
        ec.pages[3][0x00] = 0xFFu; ec.pages[3][0x01] = 0xFFu;
        ec.pages[3][0x02] = 0xFFu; ec.pages[3][0x03] = 0xFFu;
        ec.pages[3][0x0C] = 0xFFu; ec.pages[3][0x0D] = 0xFFu;
        ec.pages[3][0x26] = 0xFFu; ec.pages[3][0x27] = 0xFFu;
        ec.pages[1][0xA0] = 0x02u;

        R8ForceSensorCompatController leg(&ec, R8ForceSensorEdition::LegacyLinuxElf);
        const auto floatingLeg = leg.poll();
        assert(floatingLeg.error == -ENODEV);
        assert(floatingLeg.zones.empty());
        assert(floatingLeg.ledMode == -1);

        // One valid zone among 0xFFFF -> NOT all floating, succeeds cleanly
        ec.pages[3][0x02] = 0x03u; ec.pages[3][0x03] = 0x64u;
        const auto partialLeg = leg.poll();
        assert(partialLeg.error == 0 && partialLeg.zones.size() == 4u && partialLeg.ledMode == 2);

        // Pure converter r8ForceSensorLegacyConvert(65535u) remains completely untouched!
        int mvCheck = 0, pctCheck = 0;
        std::int64_t gfCheck = 0;
        r8ForceSensorLegacyConvert(65535u, mvCheck, pctCheck, gfCheck);
        assert(mvCheck == 3200 && pctCheck == 0 && gfCheck == 10584LL);

        // NVL 8-zone: all 8 Bank-2 bytes == 0xFF -> -ENODEV, empty zones
        for (std::uint8_t i = 0; i < 8u; ++i) ec.pages[2][0x0Bu + i] = 0xFFu;
        R8ForceSensorCompatController nvl(&ec, R8ForceSensorEdition::LinuxElfR8);
        const auto floatingNvl = nvl.poll();
        assert(floatingNvl.error == -ENODEV);
        assert(floatingNvl.zones.empty());
        assert(floatingNvl.ledMode == -1);

        // One non-0xFF zone (e.g. 120) -> NOT all floating, succeeds cleanly
        ec.pages[2][0x0Bu] = 120u;
        const auto partialNvl = nvl.poll();
        assert(partialNvl.error == 0 && partialNvl.zones.size() == 8u && partialNvl.zones[0].percent == 120);
    }
}

void testBody7Am5Tuners() {
    assert(r8Am5TunersEncodeSignedMag(0) == 0x00u);
    assert(r8Am5TunersEncodeSignedMag(1) == 0x81u);
    assert(r8Am5TunersEncodeSignedMag(127) == 0xFFu);
    assert(r8Am5TunersEncodeSignedMag(-1) == 0x01u);
    assert(r8Am5TunersEncodeSignedMag(-127) == 0x7Fu);
    assert(r8Am5TunersDecodeSignedMag(0x00u) == 0);
    assert(r8Am5TunersDecodeSignedMag(0x80u) == 0);
    assert(r8Am5TunersDecodeSignedMag(0x81u) == 1);
    assert(r8Am5TunersDecodeSignedMag(0xFFu) == 127);
    assert(r8Am5TunersDecodeSignedMag(0x01u) == -1);
    assert(r8Am5TunersDecodeSignedMag(0x7Fu) == -127);

    const auto &fmeta = r8Am5TunerFlagsMeta();
    assert(fmeta[0].hiddenByDefault && std::string(fmeta[0].label) == "EC_TEST1");
    assert(fmeta[8].hiddenByDefault && std::string(fmeta[8].label) == "EC_A_VSS_40");
    assert(fmeta[9].hiddenByDefault && std::string(fmeta[9].label) == "ZX_BW_EC");
    assert(fmeta[10].inverted && std::string(fmeta[10].label) == "Raise RComp");

    {
        MockEcTransport ec;
        TestClock clk;
        ec.pages[2][0x5Du] = 0xA9u;

        R8Am5TunersState want;
        want.values = {{-127, -1, 0, 1, 42, -55, 100, 127, -10, 0, 15}};
        want.flags[1] = true;
        want.flags[4] = true;
        want.flags[10] = true;

        R8Am5TunersController ctrl(&ec, &clk);
        const R8Am5TunersOpResult r = ctrl.apply(want, true);
        assert(r.error == 0 && r.writeAttempted && r.muxRestored);
        assert(ec.pages[0][0x28u] == 0u);
        assert(ec.pages[2][0x58u] == 0xFEu);
        assert(ec.pages[2][0x59u] == 0x18u);
        assert(ec.pages[2][0x5Cu] == 0x12u);
        assert(ec.pages[2][0x5Du] == 0xA1u);
        for (std::size_t i = 0; i < 11; ++i) assert(r.state.values[i] == want.values[i]);
        assert(r.state.flags[1] && r.state.flags[4] && r.state.flags[10]);

        want.flags[1] = false;
        want.flags[10] = false;
        const R8Am5TunersOpResult r2 = ctrl.apply(want, true);
        assert(r2.error == 0 && ec.pages[2][0x59u] == 0x10u);
        assert((ec.pages[2][0x5Du] & 0x10u) != 0u);
        assert(!r2.state.flags[10]);

        want.values[0] = 128;
        const R8Am5TunersOpResult bad = ctrl.apply(want, true);
        assert(bad.error == -ERANGE && !bad.writeAttempted);
    }

    {
        MockEcTransport ec;
        TestClock clk;
        ec.timeoutOnTriggerNumber = 9;
        R8Am5TunersController ctrl(&ec, &clk);
        const R8Am5TunersOpResult r = ctrl.refresh();
        assert(r.error == -ETIMEDOUT);
        assert(r.muxRestored);
        assert(ec.pages[0][0x28u] == 0u);
    }

    {
        MockEcTransport ec;
        TestClock clk;
        ec.setRegByte(0, 0x28u, 0x01u, 0x85u);
        ec.statusScript.assign(50, 0x00u);
        ec.statusScript.push_back(0x80u);
        ec.statusScript.push_back(0x80u);
        std::uint8_t val = 0;
        R8EcSmbStats stats;
        assert(r8EcSmbReadByte(ec, clk, 0x28u, 0x01u, val, &stats) == 0);
        assert(val == 0x85u && stats.launches == 2u && stats.retriedAtPoll50);
    }

    // R11 EC-SMBus NACK / error status regression (real hardware EC[0,0x01]=0x90 + stale EC[0,0x04]=0x54).
    {
        // 1) EC[0,0x01] = 0x90 (Done + NACK) with stale EC[0,0x04] = 0x54 -> -ENXIO and out == 0.
        MockEcTransport ec;
        TestClock clk;
        ec.preserveStaleDataOnError = true;
        ec.pages[0][0x04u] = 0x54u;
        ec.statusScript = {0x90u};
        std::uint8_t val = 0xAAu;
        R8EcSmbStats stats;
        assert(r8EcSmbReadByte(ec, clk, 0x28u, 0x01u, val, &stats) == -ENXIO);
        assert(val == 0u);
        assert(stats.launches == 1u && stats.polls == 1u && !stats.retriedAtPoll50);

        // 2) EC[0,0x01] = 0x84 (Done + non-NACK SMBus error bit) with stale EC[0,0x04] = 0x54 -> -EIO and out == 0.
        ec.statusPos = 0;
        ec.statusScript = {0x84u, 0x81u, 0x82u, 0x88u, 0x94u};
        val = 0xBBu;
        assert(r8EcSmbReadByte(ec, clk, 0x28u, 0x01u, val, &stats) == -EIO);
        assert(val == 0u && stats.launches == 1u && stats.polls == 1u && !stats.retriedAtPoll50);
        val = 0xBBu;
        assert(r8EcSmbReadByte(ec, clk, 0x28u, 0x01u, val, &stats) == -EIO && val == 0u);
        val = 0xBBu;
        assert(r8EcSmbReadByte(ec, clk, 0x28u, 0x01u, val, &stats) == -EIO && val == 0u);
        val = 0xBBu;
        assert(r8EcSmbReadByte(ec, clk, 0x28u, 0x01u, val, &stats) == -EIO && val == 0u);
        // Combined NACK + error bit (0x94 = 0x80|0x10|0x04) prioritizes -ENXIO.
        val = 0xBBu;
        assert(r8EcSmbReadByte(ec, clk, 0x28u, 0x01u, val, &stats) == -ENXIO && val == 0u);

        // 3) EC[0,0x01] = 0x80 (Done, zero error bits) succeeds and reads EC[0,0x04].
        ec.setRegByte(0, 0x28u, 0x01u, 0x54u);
        ec.statusPos = 0;
        ec.statusScript = {0x80u};
        val = 0u;
        assert(r8EcSmbReadByte(ec, clk, 0x28u, 0x01u, val, &stats) == 0);
        assert(val == 0x54u && stats.launches == 1u && stats.polls == 1u && !stats.retriedAtPoll50);

        // 4) Error status on poll #50 fails immediately without blind reissue.
        ec.pages[0][0x04u] = 0x54u;
        ec.statusPos = 0;
        ec.statusScript.assign(50, 0x00u);
        ec.statusScript.push_back(0x90u);
        val = 0xCCu;
        assert(r8EcSmbReadByte(ec, clk, 0x28u, 0x01u, val, &stats) == -ENXIO);
        assert(val == 0u && stats.launches == 1u && stats.polls == 51u && !stats.retriedAtPoll50);

        // 5) WriteByte, ReadWord, WriteWord, ReadBlock, WriteBlock all propagate NACK/error cleanly.
        ec.pages[0][0x04u] = 0x54u;
        ec.pages[0][0x05u] = 0x55u;
        ec.pages[0][0x06u] = 0x56u;
        ec.pages[0][0x07u] = 0x57u;
        ec.statusPos = 0;
        ec.statusScript = {0x90u, 0x84u, 0x90u, 0x84u, 0x90u, 0x84u, 0x90u, 0x84u, 0x90u, 0x84u};
        assert(r8EcSmbWriteByte(ec, clk, 0x28u, 0x01u, 0x01u) == -ENXIO);
        assert(r8EcSmbWriteByte(ec, clk, 0x28u, 0x01u, 0x01u) == -EIO);
        std::uint16_t wOut = 0xFFFFu;
        assert(r8EcSmbReadWord(ec, clk, 0x84u, 0x2Bu, wOut) == -ENXIO && wOut == 0u);
        wOut = 0xFFFFu;
        assert(r8EcSmbReadWord(ec, clk, 0x84u, 0x2Bu, wOut) == -EIO && wOut == 0u);
        assert(r8EcSmbWriteWord(ec, clk, 0x84u, 0x2Bu, 0x1234u) == -ENXIO);
        assert(r8EcSmbWriteWord(ec, clk, 0x84u, 0x2Bu, 0x1234u) == -EIO);
        std::uint8_t blkRx[4] = {0xAAu, 0xBBu, 0xCCu, 0xDDu};
        assert(r8EcSmbReadBlock(ec, clk, 0x84u, 0xCDu, blkRx, 4u) == -ENXIO);
        assert(blkRx[0] == 0u && blkRx[1] == 0u && blkRx[2] == 0u && blkRx[3] == 0u);
        blkRx[0] = 0xAAu;
        assert(r8EcSmbReadBlock(ec, clk, 0x84u, 0xCDu, blkRx, 4u) == -EIO);
        assert(blkRx[0] == 0u && blkRx[1] == 0u && blkRx[2] == 0u && blkRx[3] == 0u);
        const std::uint8_t blkTx[4] = {0x00u, 0x07u, 0x00u, 0x00u};
        assert(r8EcSmbWriteBlock(ec, clk, 0x84u, 0xCDu, blkTx, 4u) == -ENXIO);
        assert(r8EcSmbWriteBlock(ec, clk, 0x84u, 0xCDu, blkTx, 4u) == -EIO);
    }

    // R11 R8Am5TunersController::refresh() on NACK: fails cleanly with -ENXIO (never fake -84) and restores mux.
    {
        // Unmuxed NACK (board without TRX50 tuner devices; EC[0,0x01]=0x90, stale EC[0,0x04]=0x54).
        MockEcTransport ec;
        TestClock clk;
        ec.preserveStaleDataOnError = true;
        ec.defaultSmbStatus = 0x90u;
        ec.pages[0][0x04u] = 0x54u;

        R8Am5TunersController ctrl(&ec, &clk);
        const R8Am5TunersOpResult r = ctrl.refresh();
        assert(r.error == -ENXIO);
        assert(r.muxRestored);
        assert(ec.pages[0][0x28u] == 0u);
        assert(r.detail.find("NACK") != std::string::npos);
        assert(r.detail.find("absent") != std::string::npos);
        assert(r.detail.find("D5_A_TEST") != std::string::npos);
        for (std::size_t i = 0; i < 11u; ++i) {
            assert(r.state.values[i] == 0);
        }
    }

    {
        // Muxed NACK (first 8 unmuxed reads succeed, 9th muxed read P_25_TEST returns 0x90 + stale 0x54).
        MockEcTransport ec;
        TestClock clk;
        ec.preserveStaleDataOnError = true;
        ec.setRegByte(0, 0x28u, 0x01u, 0x85u);
        ec.pages[0][0x04u] = 0x54u;
        ec.statusScript = {0x80u, 0x80u, 0x80u, 0x80u, 0x80u, 0x80u, 0x80u, 0x80u, 0x90u};

        R8Am5TunersController ctrl(&ec, &clk);
        const R8Am5TunersOpResult r = ctrl.refresh();
        assert(r.error == -ENXIO);
        assert(r.muxRestored);
        assert(ec.pages[0][0x28u] == 0u);
        assert(r.detail.find("NACK") != std::string::npos);
        assert(r.detail.find("P_25_TEST") != std::string::npos);
        for (std::size_t i = 0; i < 11u; ++i) {
            assert(r.state.values[i] == 0);
        }
    }

    {
        // Muxed write NACK in apply(): Am5TunersMuxGuard restores mux and updates muxRestored before return.
        MockEcTransport ec;
        TestClock clk;
        ec.preserveStaleDataOnError = true;
        ec.statusScript = {0x80u, 0x80u, 0x80u, 0x80u, 0x80u, 0x80u, 0x80u, 0x80u, 0x90u};

        R8Am5TunersState want;
        R8Am5TunersController ctrl(&ec, &clk);
        const R8Am5TunersOpResult r = ctrl.apply(want, true);
        assert(r.error == -ENXIO);
        assert(r.writeAttempted);
        assert(r.muxRestored);
        assert(ec.pages[0][0x28u] == 0u);
        assert(r.detail.find("NACK") != std::string::npos);
        assert(r.detail.find("P_25_TEST") != std::string::npos);
    }
}

void testBody8Am5VrmModule() {
    assert(r8Vrm192cDecodeExponent(0x17u) == -9);
    assert(r8Vrm192cDecodeExponent(0x18u) == -8);
    // D-01 ELF parity: float32 cvttss2si truncation in r8Vrm192cDecodeLinear16Mv.
    assert(r8Vrm192cDecodeLinear16Mv(1u, -10) == 0);
    assert(r8Vrm192cDecodeLinear16Mv(777u, -9) == 1517);
    assert(r8Vrm192cDecodeLinear16Mv(1542u, -10) == 1505);
    assert(r8Vrm192cDecodeFrequencyKhz(0x08FAu) == 500);
    assert(r8Vrm192cEncodeFrequencyKhz(500) == 0x08FAu);
    assert(r8Vrm192cEncodeGamerLl(25.0) == 0x03FEu);
    assert(r8Vrm192cDecodeGamerLl(0x03FFu) == 19.98);

    {
        MockEcTransport ec;
        TestClock clk;
        ec.setRegByte(0, 0x80u, 0x20u, 0x18u);
        ec.setRegByte(0, 0x84u, 0x20u, 0x17u);
        ec.setRegByte(0, 0x90u, 0x20u, 0x16u);

        ec.setRegWord(0, 0x84u, 0x2Bu, r8Vrm192cEncodeLinear16Mv(800, -9));
        ec.setRegWord(0, 0x84u, 0x24u, r8Vrm192cEncodeLinear16Mv(1450, -9));
        ec.setRegWord(0, 0x84u, 0x33u, r8Vrm192cEncodeFrequencyKhz(600));
        ec.setMfrSub(0, 0x84u, 0x07u, r8Vrm192cEncodeGamerLl(2.5));
        ec.setMfrSub(0, 0x84u, 0x01u, 2u);
        ec.setMfrSub(0, 0x84u, 0x02u, 1u);
        ec.setMfrSub(0, 0x84u, 0x05u, 0xB5u);

        ec.setRegWord(1, 0x84u, 0x2Bu, r8Vrm192cEncodeLinear16Mv(750, -9));
        ec.setRegWord(1, 0x84u, 0x24u, r8Vrm192cEncodeLinear16Mv(1300, -9));
        ec.setRegWord(1, 0x84u, 0x33u, r8Vrm192cEncodeFrequencyKhz(500));
        ec.setMfrSub(1, 0x84u, 0x07u, r8Vrm192cEncodeGamerLl(1.25));
        ec.setMfrSub(1, 0x84u, 0x01u, 1u);
        ec.setMfrSub(1, 0x84u, 0x02u, 0u);
        ec.setMfrSub(1, 0x84u, 0x05u, 0x42u);

        ec.mfrWriteLog.clear();
        R8Am5VrmController vcore0(&ec, &clk, r8Am5VrmVCore0Config());
        const R8Am5VrmOpResult r0 = vcore0.initialize();
        assert(r0.error == 0 && r0.resumeError == 0);
        // BUG-10 ELF parity (vrm192c): every readMfrSubBlock emits {0x00, sub, 0, 0} then {0,0,0,0}!
        assert(ec.mfrWriteLog.size() == 16u);
        for (std::size_t k = 0; k < 8u; ++k) {
            assert(ec.mfrWriteLog[k * 2][0] == 0x00u && ec.mfrWriteLog[k * 2][1] != 0x00u);
            assert(ec.mfrWriteLog[k * 2 + 1][0] == 0x00u &&
                   ec.mfrWriteLog[k * 2 + 1][1] == 0x00u &&
                   ec.mfrWriteLog[k * 2 + 1][2] == 0x00u &&
                   ec.mfrWriteLog[k * 2 + 1][3] == 0x00u);
        }
        assert(r0.state.title == "TR5 VCore0 Tuners" && r0.state.address == 0x84u);
        assert(r0.state.voutExponent == -9);
        assert(r0.state.vcore.tempScaleIdx == 1);
        assert(r0.state.vcore.slewUpIdx == 5 && r0.state.vcore.slewDownIdx == 11);
        assert(r0.state.vcore.frequencyKhz == 600);
        assert(r0.state.vsoc.slewUpIdx == 2 && r0.state.vsoc.slewDownIdx == 4);
        assert(ec.stopCalls == ec.startCalls && !ec.stopped);
        for (std::size_t i = 0; i < ec.addressedTargets.size(); ++i) {
            assert(ec.addressedTargets[i] == 0x84u);
        }

        ec.addressedTargets.clear();
        R8Am5VrmController vcore1(&ec, &clk, r8Am5VrmVCore1Config());
        const R8Am5VrmOpResult r1 = vcore1.initialize();
        assert(r1.error == 0 && r1.state.title == "TR5 VCore1 Tuners" && r1.state.address == 0x90u);
        assert(r1.state.voutExponent == -10);
        for (std::size_t i = 0; i < ec.addressedTargets.size(); ++i) {
            assert(ec.addressedTargets[i] == 0x90u);
        }

        ec.mfrWriteLog.clear();
        R8Am5VrmRailState desired;
        desired.vMinMv = 850;
        desired.vMaxMv = 1500;
        desired.gamerLlMOhms = 25.0;
        desired.ioutScaleIdx = 3;
        desired.tempScaleIdx = 1;
        desired.slewUpIdx = 9;
        desired.slewDownIdx = 6;
        desired.frequencyKhz = 700;
        const R8Am5VrmOpResult ap = vcore0.applyRail(0, desired);
        assert(ap.error == 0 && ap.resumeError == 0 && ap.writeAttempted && ap.readbackVerified);
        assert(ap.state.vcore.slewUpIdx == 9 && ap.state.vcore.slewDownIdx == 6);
        assert(ap.state.vcore.frequencyKhz == 700);
        assert(std::fabs(ap.state.vcore.gamerLlMOhms - (0x03FE * 5.0 / 256.0)) < 1e-4);
        assert(ec.stopCalls == ec.startCalls && !ec.stopped);
        assert(ec.mfrWriteLog.size() == 24u);
        for (std::size_t k = 0; k < 4; ++k) {
            assert(ec.mfrWriteLog[k * 2][0] == 0x01u);
            assert(ec.mfrWriteLog[k * 2 + 1][0] == 0x00u &&
                   ec.mfrWriteLog[k * 2 + 1][1] == 0x00u &&
                   ec.mfrWriteLog[k * 2 + 1][2] == 0x00u &&
                   ec.mfrWriteLog[k * 2 + 1][3] == 0x00u);
        }
        // Trailing 16 entries are the 8 post-apply refresh readMfrSubBlock pairs (each ending with {0,0,0,0})
        for (std::size_t k = 4; k < 12; ++k) {
            assert(ec.mfrWriteLog[k * 2][0] == 0x00u && ec.mfrWriteLog[k * 2][1] != 0x00u);
            assert(ec.mfrWriteLog[k * 2 + 1][0] == 0x00u &&
                   ec.mfrWriteLog[k * 2 + 1][1] == 0x00u &&
                   ec.mfrWriteLog[k * 2 + 1][2] == 0x00u &&
                   ec.mfrWriteLog[k * 2 + 1][3] == 0x00u);
        }

        ec.addressedTargets.clear();
        ec.failStop = true;
        const R8Am5VrmOpResult stopFail = vcore0.applyRail(0, desired);
        assert(stopFail.error == -EIO && !stopFail.writeAttempted && ec.addressedTargets.empty());
        ec.failStop = false;

        ec.failStart = true;
        const R8Am5VrmOpResult startFail = vcore0.applyRail(0, desired);
        assert(startFail.error == -EIO && startFail.resumeError == -EIO);
        ec.failStart = false;

        desired.gamerLlMOhms = -1.0;
        ec.addressedTargets.clear();
        const R8Am5VrmOpResult badIn = vcore0.applyRail(0, desired);
        assert(badIn.error == -EINVAL && !badIn.writeAttempted && ec.addressedTargets.empty());
    }

    // R11 NACK on absent TRX50 VRM192C returns -ENXIO cleanly and balances stopEc/startEc.
    {
        MockEcTransport ec;
        TestClock clk;
        ec.preserveStaleDataOnError = true;
        ec.defaultSmbStatus = 0x90u;
        ec.pages[0][0x04u] = 0x54u;

        R8Am5VrmController vcore0(&ec, &clk, r8Am5VrmVCore0Config());
        const R8Am5VrmOpResult rInit = vcore0.initialize();
        assert(rInit.error == -ENXIO && rInit.resumeError == 0);
        assert(!vcore0.isCalibrated());
        assert(rInit.detail.find("NACK") != std::string::npos);
        assert(ec.stopCalls == ec.startCalls && !ec.stopped);

        const R8Am5VrmOpResult rRef = vcore0.refresh();
        assert(rRef.error == -ENXIO && rRef.resumeError == 0);
        assert(rRef.detail.find("NACK") != std::string::npos);
        assert(ec.stopCalls == ec.startCalls && !ec.stopped);
    }
}

BoardPanelResult runRegistryAction(const char *board, const char *name, const std::string &inputsJson,
                                   const std::map<std::string, std::string> *edits = nullptr) {
    const PanelActionTable tbl = r8UnportedActions();
    const PanelAction *act = findPanelActionInTable(tbl, board, name);
    assert(act != nullptr);
    const auto parsed = capture_json::Parser(inputsJson).parse();
    BoardPanelResult res;
    res.board = board;
    res.action = name;
    act->decode(parsed, res, edits);
    return res;
}

void testRegistryActions() {
    // Exact function-pointer compatibility check with board_panel.cpp:61 `PanelActionTable (*)()`.
    PanelActionTable (*registryFn)() = r8UnportedActions;
    assert(registryFn != nullptr);
    const PanelActionTable tbl = registryFn();
    assert(tbl.entries != nullptr && tbl.count == 17u);

    auto r1 = runRegistryAction("global", "arc-monitor-refresh", "{\"ctl_init_result\":1073741862}");
    assert(r1.panel == "arc_pm0" && r1.fields[0].display == "igcl_load_error");
    auto r1ok = runRegistryAction(
        "global", "arc-monitor-refresh",
        "{\"ctl_init_result\":0,\"gpu_energy_0_j\":10,\"gpu_energy_1_j\":60,\"vram_energy_0_j\":5,\"vram_energy_1_j\":15,\"dt_ns\":500000000,\"gpu_temp_c\":55.5}");
    assert(r1ok.fields[1].display == "100.00 W" && r1ok.fields[2].display == "20.00 W");

    auto r2a = runRegistryAction("global", "cryo-cooler-poll", "{\"connected\":false}");
    assert(r2a.fields[0].display == "Device not connected");
    auto r2b = runRegistryAction(
        "global", "cryo-cooler-poll",
        "{\"connected\":true,\"heartbeat_bits\":4099,\"tec_voltage_raw\":211,\"tec_current_raw\":47,\"fw_version_raw\":1281}");
    assert(r2b.fields[0].display == "1.005");
    auto r2c = runRegistryAction("global", "cryo-cooler-apply", "{\"mode\":\"unregulated\"}");
    assert(r2c.fields[1].display == "255");

    auto r3a = runRegistryAction("global", "dram-rgb-probe", "{\"spd_hits\":[160,164]}");
    assert(r3a.fields.size() == 3u && r3a.fields[1].display == "Dimm e0");
    auto r3b = runRegistryAction("global", "dram-rgb-apply", "{\"red\":17,\"green\":34,\"blue\":51}");
    assert(r3b.fields[0].display == "113322");
    auto r3bPad = runRegistryAction("global", "dram-rgb-apply", "{\"red\":1,\"green\":2,\"blue\":3}");
    assert(r3bPad.fields[0].display == "010302");

    auto r4a = runRegistryAction("global", "serial-mon-record", "{\"samples\":[1,2,3]}");
    assert(r4a.fields[2].display == "record.csv Saved!");
    auto r4b = runRegistryAction("global", "serial-mon-svi-decode", "{\"decode_csv\":\"\"}");
    assert(r4b.fields[0].display == "empty_input");
    auto r4c = runRegistryAction("global", "serial-mon-slew-rate", "{\"bytes\":[52,18]}");
    assert(r4c.fields[0].display == "ok");

    auto r5 = runRegistryAction("global", "whea-monitor-parse", "{\"xml_lines\":[]}");
    assert(r5.fields[0].display == "no_boot_event");

    auto r6a = runRegistryAction("global", "force-sensor-compat-dispatch",
                                 "{\"edition\":\"linux-r8\",\"baseboard_product\":\"ROG MAXIMUS Z990 APEX\"}");
    assert(r6a.fields[0].display == "NVLPressureChartWidget" && r6a.fields[5].display == "true");
    auto r6b = runRegistryAction("global", "force-sensor-legacy-poll", "{\"raw_adc16\":[0,0,0,65535]}");
    assert(r6b.fields[0].display == "100% (489630gf/cm2)" && r6b.fields[3].display == "0% (10584gf/cm2)");
    auto r6c = runRegistryAction("global", "force-sensor-legacy-led", "{\"edition\":\"linux-r8\",\"led_mode\":1}");
    assert(r6c.fields[0].raw == "-EOPNOTSUPP");

    auto r7a = runRegistryAction("trx50", "am5-tuners-refresh",
                                 "{\"raw_fields\":[129,1,0,255,127,130,2,131,132,3,133],\"ec2_5c\":2,\"ec2_5d\":0}");
    assert(r7a.fields.size() == 22u && r7a.fields[0].display == "1" && r7a.fields[1].display == "-1");
    assert(!r7a.fields[11].visible && r7a.fields[21].display == "true");
    auto r7b = runRegistryAction("trx50", "am5-tuners-apply",
                                 "{\"values\":[0,1,-1,2,-2,3,-3,4,-4,5,-5],\"flags\":[false,true,false,false,false,false,false,false,false,false,true],\"initial_ec2_5d\":24}");
    assert(r7b.fields[0].display == "0xfe" && r7b.fields[1].display == "0x18");

    auto r8a = runRegistryAction(
        "trx50", "am5-vrm-refresh",
        "{\"address\":132,\"vout_mode\":23,"
        "\"vcore\":{\"vmin_raw\":410,\"vmax_raw\":717,\"freq_raw\":2298,\"gamer_ll_raw\":128,\"iout_scale\":1,\"temp_scale\":1,\"slew_raw\":181},"
        "\"vsoc\":{\"vmin_raw\":384,\"vmax_raw\":666,\"freq_raw\":2298,\"gamer_ll_raw\":64,\"iout_scale\":0,\"temp_scale\":0,\"slew_raw\":66}}");
    assert(r8a.fields[0].display == "TR5 VCore0 Tuners" && r8a.fields[2].display == "-9");
    auto r8b = runRegistryAction(
        "trx50", "am5-vrm-apply-vcore",
        "{\"address\":132,\"vout_mode\":23,\"vmin_mv\":800,\"vmax_mv\":1400,\"gamer_ll_mohms\":2.5,"
        "\"iout_scale\":1,\"temp_scale\":0,\"slew_up\":5,\"slew_down\":3,\"frequency_khz\":600}");
    assert(r8b.fields[0].display == "TR5 VCore0 Tuners");
    auto r8c = runRegistryAction(
        "trx50", "am5-vrm-apply-vsoc",
        "{\"address\":144,\"vout_mode\":23,\"vmin_mv\":750,\"vmax_mv\":1300,\"gamer_ll_mohms\":1.5,"
        "\"iout_scale\":2,\"temp_scale\":1,\"slew_up\":2,\"slew_down\":4,\"frequency_khz\":500}");
    assert(r8c.fields[0].display == "TR5 VCore1 Tuners");
}

} // namespace

int main() {
    testBody1ArcMonitor();
    testBody2CryoCooler();
    testBody3DramRgb();
    testBody4SerialMon();
    testBody5WheaMonitor();
    testBody6ForceSensorCompat();
    testBody7Am5Tuners();
    testBody8Am5VrmModule();
    testRegistryActions();
    std::cout << "r8_unported_panels core: 9 scenario groups (8 bodies + 17 registry actions) passed\n";
    return 0;
}
