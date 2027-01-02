// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d05_board_eng_widget.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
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
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;
using namespace octool::gui;

namespace {

class TestVirtualClock final : public R8Clock {
public:
    std::uint64_t now = 1000u;
    std::uint64_t nowUs() const override { return now; }
    int delayUs(std::uint32_t us) override {
        now += us;
        return 0;
    }
};

class CountingLowLevelBus final : public R8LowLevelBus {
public:
    std::atomic<unsigned> totalOps{0u};
    TestVirtualClock clk;

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override {
        totalOps.fetch_add(1u);
        out = 0u;
        return 0;
    }
    int ioWrite(std::uint16_t, int, std::uint32_t) override {
        totalOps.fetch_add(1u);
        return 0;
    }
    int ecRead(std::uint8_t, std::uint8_t &out) override {
        totalOps.fetch_add(1u);
        out = 0u;
        return 0;
    }
    int ecWrite(std::uint8_t, std::uint8_t) override {
        totalOps.fetch_add(1u);
        return 0;
    }
    int memRead(std::uint64_t, int, std::uint64_t &out) override {
        totalOps.fetch_add(1u);
        out = 0u;
        return 0;
    }
    int memWrite(std::uint64_t, int, std::uint64_t) override {
        totalOps.fetch_add(1u);
        return 0;
    }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        totalOps.fetch_add(1u);
        out = 0u;
        return 0;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override {
        totalOps.fetch_add(1u);
        return 0;
    }
    int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override {
        totalOps.fetch_add(1u);
        out = 0u;
        return 0;
    }
    int msrWrite(unsigned, std::uint32_t, std::uint64_t) override {
        totalOps.fetch_add(1u);
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override {
        totalOps.fetch_add(1u);
        return CpuIdReply();
    }
    R8Clock &clock() override { return clk; }
};

class MockEc final : public R8EcTransport {
public:
    std::map<std::uint16_t, std::uint8_t> ram;
    std::map<std::uint32_t, std::uint8_t> fivrDomRam;
    std::array<std::uint8_t, 8> adlClkBytes{{100u, 0u, 0u, 0u, 0u, 0u, 0u, 0u}};
    unsigned readCount = 0u;
    unsigned writeCount = 0u;
    unsigned i2cWriteCount = 0u;
    std::vector<std::pair<std::uint16_t, std::uint8_t>> writeLog;

    static std::uint16_t key(std::uint8_t bank, std::uint8_t off) {
        return static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | off);
    }

    void setRam(std::uint8_t bank, std::uint8_t off, std::uint8_t val) {
        ram[key(bank, off)] = val;
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t off, std::uint8_t &out) override {
        ++readCount;
        if (bank == 1u && (off == 0x28u || off == 0x29u || off == 0x2Cu || off == 0x2Du)) {
            const std::uint8_t dom = ram[key(1u, 0x37u)];
            const std::uint32_t dk = (static_cast<std::uint32_t>(dom) << 16u) | key(bank, off);
            const auto it = fivrDomRam.find(dk);
            out = (it != fivrDomRam.end()) ? it->second : 0u;
            return 0;
        }
        const auto it = ram.find(key(bank, off));
        out = (it != ram.end()) ? it->second : 0u;
        return 0;
    }

    int writeEcRamByte(std::uint8_t bank, std::uint8_t off, std::uint8_t val) override {
        ++writeCount;
        writeLog.push_back(std::make_pair(key(bank, off), val));
        ram[key(bank, off)] = val;
        if (bank == 1u && (off == 0x28u || off == 0x29u || off == 0x2Cu || off == 0x2Du)) {
            const std::uint8_t dom = ram[key(1u, 0x37u)];
            const std::uint32_t dk = (static_cast<std::uint32_t>(dom) << 16u) | key(bank, off);
            fivrDomRam[dk] = val;
        }
        return 0;
    }

    int readEcRamWord(std::uint8_t bank, std::uint8_t off, std::uint16_t &out) override {
        std::uint8_t hi = 0u, lo = 0u;
        int rc = readEcRamByte(bank, off, hi);
        if (rc == 0) rc = readEcRamByte(bank, static_cast<std::uint8_t>(off + 1u), lo);
        out = static_cast<std::uint16_t>((static_cast<unsigned>(hi) << 8u) | lo);
        return rc;
    }

    int writeEcRamWord(std::uint8_t bank, std::uint8_t off, std::uint16_t val) override {
        int rc = writeEcRamByte(bank, off, static_cast<std::uint8_t>((val >> 8u) & 0xFFu));
        if (rc == 0) rc = writeEcRamByte(bank, static_cast<std::uint8_t>(off + 1u), static_cast<std::uint8_t>(val & 0xFFu));
        return rc;
    }

    int stopEc() override { return 0; }
    int startEc() override { return 0; }

    int readEcI2c(std::uint8_t addr, std::uint8_t reg, std::uint8_t *buf, std::size_t len) override {
        if (addr == R84ClkGenController::kAdlClkI2cAddr && reg == 0xE0u && len == 8u && buf) {
            std::memcpy(buf, adlClkBytes.data(), 8u);
            return 0;
        }
        return -ENODEV;
    }

    int writeEcI2c(std::uint8_t addr, std::uint8_t reg, const std::uint8_t *buf, std::size_t len) override {
        ++i2cWriteCount;
        if (addr == R84ClkGenController::kAdlClkI2cAddr && reg == 0xE0u && len == 8u && buf) {
            std::memcpy(adlClkBytes.data(), buf, 8u);
        }
        return 0;
    }
};

class MockEcSmbus final : public IR84EcSmbusTransport {
public:
    std::map<std::uint16_t, std::uint8_t> bytes;
    std::map<std::uint16_t, std::uint16_t> words;
    std::vector<std::uint8_t> presentAddrs;
    unsigned writeCount = 0u;

    static std::uint16_t k(std::uint8_t addr, std::uint8_t cmd) {
        return static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | cmd);
    }

    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out) override {
        const auto it = bytes.find(k(addr, cmd));
        out = (it != bytes.end()) ? it->second : 0u;
        return 0;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val) override {
        ++writeCount;
        bytes[k(addr, cmd)] = val;
        return 0;
    }
    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out) override {
        const auto it = words.find(k(addr, cmd));
        out = (it != words.end()) ? it->second : 0u;
        return 0;
    }
    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val) override {
        ++writeCount;
        words[k(addr, cmd)] = val;
        return 0;
    }
    int readBlock(std::uint8_t, std::uint8_t, std::uint8_t count, std::vector<std::uint8_t> &out) override {
        out.assign(count, 0xA5u);
        return 0;
    }
    int writeBlock(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &, std::uint8_t) override {
        ++writeCount;
        return 0;
    }
    int readBlockProcess(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &,
                         std::uint8_t count, std::vector<std::uint8_t> &rxOut) override {
        rxOut.assign(count, 0x5Au);
        return 0;
    }
    int writeBlockProcess(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &,
                          std::uint8_t count, std::vector<std::uint8_t> &rxOut) override {
        ++writeCount;
        rxOut.assign(count, 0x5Au);
        return 0;
    }
    int processCallRead(std::uint8_t, std::uint8_t, std::uint16_t w, std::uint16_t &out) override {
        out = static_cast<std::uint16_t>(w ^ 0xFFFFu);
        return 0;
    }
    int processCallWrite(std::uint8_t, std::uint8_t, std::uint16_t w, std::uint16_t &out) override {
        ++writeCount;
        out = w;
        return 0;
    }
    int quickRead(std::uint8_t addr) override {
        for (std::size_t i = 0; i < presentAddrs.size(); ++i) {
            if (presentAddrs[i] == addr) return 0;
        }
        return -ENXIO;
    }
    int quickWrite(std::uint8_t) override { ++writeCount; return 0; }
    int receiveByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out) override {
        return readByte(addr, cmd, out);
    }
    int sendByte(std::uint8_t, std::uint8_t) override { ++writeCount; return 0; }
};

class MockPchSmbus final : public IR84PchSmbusTransport {
public:
    std::map<std::uint16_t, std::uint8_t> bytes;
    unsigned writeCount = 0u;

    static std::uint16_t k(std::uint8_t addr, std::uint8_t cmd) {
        return static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | cmd);
    }

    int scanValidAddresses(std::vector<std::uint8_t> &addrsOut) override {
        addrsOut.clear();
        addrsOut.push_back(0x76u);
        return 0;
    }
    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out) override {
        const auto it = bytes.find(k(addr, cmd));
        out = (it != bytes.end()) ? it->second : 0u;
        return 0;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val) override {
        ++writeCount;
        bytes[k(addr, cmd)] = val;
        return 0;
    }
    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0x1234u; return 0; }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t) override { ++writeCount; return 0; }
    int readBlock(std::uint8_t, std::uint8_t, std::uint8_t count, std::vector<std::uint8_t> &out) override {
        out.assign(count, 0x33u);
        return 0;
    }
    int writeBlock(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &, std::uint8_t) override {
        ++writeCount;
        return 0;
    }
    int readBlockProcess(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &,
                         std::uint8_t count, std::vector<std::uint8_t> &rxOut) override {
        rxOut.assign(count, 0x44u);
        return 0;
    }
    int writeBlockProcess(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &,
                          std::uint8_t count, std::vector<std::uint8_t> &rxOut) override {
        ++writeCount;
        rxOut.assign(count, 0x44u);
        return 0;
    }
    int processCallRead(std::uint8_t, std::uint8_t, std::uint16_t w, std::uint16_t &out) override {
        out = w;
        return 0;
    }
    int processCallWrite(std::uint8_t, std::uint8_t, std::uint16_t w, std::uint16_t &out) override {
        ++writeCount;
        out = w;
        return 0;
    }
    int quickRead(std::uint8_t) override { return 0; }
    int quickWrite(std::uint8_t) override { ++writeCount; return 0; }
    int receiveByte(std::uint8_t, std::uint8_t &out) override { out = 0x77u; return 0; }
    int sendByte(std::uint8_t, std::uint8_t) override { ++writeCount; return 0; }
    int i2cRead(std::uint8_t, std::uint8_t, std::uint16_t len, std::vector<std::uint8_t> &out) override {
        out.assign(len, 0x99u);
        return 0;
    }
};

class MockSio final : public IR84SioTransport {
public:
    std::map<std::uint16_t, std::uint8_t> cfg;
    std::map<std::uint16_t, std::uint8_t> hwm;
    std::map<std::uint8_t, std::uint8_t> smbCfg;
    unsigned writeCount = 0u;

    static std::uint16_t k(std::uint8_t a, std::uint8_t b) {
        return static_cast<std::uint16_t>((static_cast<unsigned>(a) << 8u) | b);
    }

    int readConfigReg(std::uint8_t ldn, std::uint8_t reg, std::uint8_t &out) override {
        const auto it = cfg.find(k(ldn, reg));
        out = (it != cfg.end()) ? it->second : 0u;
        return 0;
    }
    int writeConfigReg(std::uint8_t ldn, std::uint8_t reg, std::uint8_t val) override {
        ++writeCount;
        cfg[k(ldn, reg)] = val;
        return 0;
    }
    int readHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t &out) override {
        const auto it = hwm.find(k(bank, reg));
        out = (it != hwm.end()) ? it->second : 0u;
        return 0;
    }
    int writeHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t val) override {
        ++writeCount;
        hwm[k(bank, reg)] = val;
        return 0;
    }
    std::uint16_t smbBase() const override { return 0x0B00u; }
    int readSioSmbCfg(std::uint8_t offset, std::uint8_t &out) override {
        const auto it = smbCfg.find(offset);
        out = (it != smbCfg.end()) ? it->second : 0u;
        return 0;
    }
    int writeSioSmbCfg(std::uint8_t offset, std::uint8_t val) override {
        ++writeCount;
        smbCfg[offset] = val;
        return 0;
    }
    int readSioSmbByte(std::uint8_t, std::uint8_t, std::uint8_t &out) override { out = 0x42u; return 0; }
    int writeSioSmbByte(std::uint8_t, std::uint8_t, std::uint8_t) override { ++writeCount; return 0; }
    int readSioSmbWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0xBEEFu; return 0; }
    int writeSioSmbWord(std::uint8_t, std::uint8_t, std::uint16_t) override { ++writeCount; return 0; }
    int readSioSmbBlock4(std::uint8_t, std::uint8_t, std::uint32_t &out) override { out = 0x11223344u; return 0; }
    int scanSioSmbAddresses(std::vector<std::uint8_t> &addrsOut) override {
        addrsOut.clear();
        addrsOut.push_back(0x78u);
        return 0;
    }
};

class MockPeci final : public IR84PeciTransport {
public:
    unsigned customWriteCalls = 0u;
    unsigned initCalls = 0u;

    int stopEcPeci() override { ++initCalls; return 0; }
    int enableVirtualTemp() override { ++initCalls; return 0; }
    R84PeciReply customRead(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &, std::uint8_t) override {
        R84PeciReply r;
        r.completionCode = 0x40u;
        r.eax = 0x12345678u;
        r.edx = 0x00000001u;
        r.fcsStatus = 0x80u;
        r.shotsExecuted = 1u;
        return r;
    }
    R84PeciReply customWrite(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &) override {
        ++customWriteCalls;
        R84PeciReply r;
        r.completionCode = 0x40u;
        r.shotsExecuted = 1u;
        return r;
    }
    R84PeciReply getDib(std::uint8_t) override {
        R84PeciReply r;
        r.completionCode = 0x40u;
        r.eax = 0x00000040u;
        r.edx = 0u;
        r.fcsStatus = 0x80u;
        r.shotsExecuted = 1u;
        return r;
    }
    int getTempC(std::uint8_t, int &tempC) override {
        tempC = 55;
        return 0;
    }
    int readFcsStatus(std::uint8_t &fcsOut) override {
        fcsOut = 0x80u;
        return 0;
    }
};

class MockSbRmi final : public IR84SbRmiTransport {
public:
    unsigned writeCount = 0u;
    unsigned mailboxCount = 0u;
    unsigned processCallCount = 0u;

    int toggleTsiAgents(std::uint8_t) override { ++writeCount; return 0; }
    int readRegByte(std::uint8_t, std::uint8_t, std::uint8_t &out) override { out = 0x2Au; return 0; }
    int writeRegByte(std::uint8_t, std::uint8_t, std::uint8_t) override { ++writeCount; return 0; }
    R84SbRmiReply mailboxCmd(std::uint8_t, std::uint8_t,
                             const std::array<std::uint8_t, 4> &,
                             R84S02bMode) override {
        ++mailboxCount;
        R84SbRmiReply r;
        r.statusCode = 0x00u;
        r.statusText = "Success";
        r.payload = {0x10u, 0x20u, 0x30u, 0x40u};
        r.attempts = 1u;
        return r;
    }
    R84SbRmiReply processCall(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &) override {
        ++processCallCount;
        R84SbRmiReply r;
        r.statusCode = 0x00u;
        r.statusText = "Success";
        r.payload = {0x08u, 0x00u, 0xAAu, 0xBBu};
        r.attempts = 1u;
        return r;
    }
    int scanValidAddresses(std::vector<std::uint8_t> &addrsOut) override {
        addrsOut.clear();
        addrsOut.push_back(0x78u);
        return 0;
    }
};

class MockLegacyVrm final : public IR84LegacyVrmBackend {
public:
    unsigned writeCount = 0u;

    int checkVrmCode() const override { return 1; }
    R84LegacyVrmType detectType() const override { return R84LegacyVrmType::Vrm1405; }
    int readStatusTable(std::vector<std::pair<std::string, std::uint32_t>> &out) override {
        out.clear();
        out.push_back(std::make_pair(std::string("VOUT"), 0x0050u));
        out.push_back(std::make_pair(std::string("IOUT"), 0x0014u));
        return 0;
    }
    int writeStatusEntry(std::size_t, std::uint32_t) override {
        ++writeCount;
        return 0;
    }
    int readSaTelemetry(R84VrmTelemetry &out) override {
        out = R84VrmReadSaController::computeVrm1405Telemetry(80u, 12u, 45u, 96u, 16u);
        return 0;
    }
    int mps2971SetLoadline(int) override { ++writeCount; return 0; }
    int mps2971SetVcoreMv(int) override { ++writeCount; return 0; }
    int mps2971DisableOcp() override { ++writeCount; return 0; }
    int mps2971DisableOtp() override { ++writeCount; return 0; }
};

class MockUsbOsc final : public IR84UsbOscTransport {
public:
    bool present = true;
    unsigned setRateCalls = 0u;

    int probeComPort(int &portOut) override {
        if (!present) {
            portOut = 0xFF;
            return -ENODEV;
        }
        portOut = 3;
        return 0;
    }
    int openPort(int) override { return present ? 0 : -ENODEV; }
    int setSampleRate(double rate, std::uint32_t *prescalerOut) override {
        ++setRateCalls;
        if (prescalerOut) *prescalerOut = R84UsbOscController::prescalerForSampleRate(rate);
        return 0;
    }
    int readChannel1Mv(std::size_t sampleCount, std::vector<int> &samplesMv) override {
        samplesMv.clear();
        samplesMv.reserve(sampleCount);
        for (std::size_t i = 0; i < sampleCount; ++i) {
            samplesMv.push_back(1200 + static_cast<int>(i % 10u) * 5);
        }
        return 0;
    }
    int closePort() override { return 0; }
};

class MockGetAcLlPlatform final : public IR84GetAcLlPlatform {
public:
    bool amd = false;
    std::array<std::uint8_t, 8> msr1ad{{50u, 50u, 48u, 48u, 46u, 46u, 45u, 45u}};
    int manualVcoreMv = 0;
    unsigned msrWrites = 0u;
    unsigned vrmOffsetRestores = 0u;

    bool isAmdCpu() const override { return amd; }
    unsigned logicalCpuCount() const override { return 16u; }
    int checkVrmCode() const override { return 4; }
    int readVrmLoadlineCode(int &llCodeOut) override { llCodeOut = 4; return 0; }
    int readMsr1AD(std::array<std::uint8_t, 8> &origOut) override { origOut = msr1ad; return 0; }
    int writeMsr1AD(const std::array<std::uint8_t, 8> &ratios) override {
        ++msrWrites;
        msr1ad = ratios;
        return 0;
    }
    int isVrmManualMode(bool &manualOut) override { manualOut = false; return 0; }
    int readVrmVcoreMv(int &mvOut) override { mvOut = 1350; return 0; }
    int writeVrmVcoreMv(int mv) override { manualVcoreMv = mv; return 0; }
    int setVrmOffsetMode() override { ++vrmOffsetRestores; return 0; }
    int readVrmCurrentA(double &ampsOut) override { ampsOut = 20.0; return 0; }
    int readSioVcoreRawMv(int &rawMvOut) override { rawMvOut = 1200; return 0; }
    int runTransientBurst(unsigned,
                          unsigned,
                          std::vector<int> &oscVminsMvOut,
                          std::vector<int> &sioVcoresRawMvOut,
                          std::vector<double> &vrmCurrentsAOut) override {
        oscVminsMvOut = {1150, 1140, 1160};
        sioVcoresRawMvOut = {1080, 1070, 1090};
        vrmCurrentsAOut = {100.0, 120.0, 110.0};
        return 0;
    }
};

class LiveNonMockFlashDevice final : public IR84VirtualFlashDevice {
public:
    unsigned eraseCalls = 0u;

    bool isOfflineMockDevice() const override { return false; }
    int readCurrentVersion(std::string &, std::uint8_t &) override { return -EPERM; }
    int readImage128k(std::vector<std::uint8_t> &) override { return -EPERM; }
    int eraseAndProgram128k(const std::vector<std::uint8_t> &,
                            const std::string &, int, bool) override {
        ++eraseCalls;
        return -EPERM;
    }
};

class StatefulSioSbRmiLowLevelBus final : public R8LowLevelBus {
public:
    TestVirtualClock clk;
    int forcedErr = 0;
    unsigned ioOps = 0u;
    std::uint8_t curSioIdx = 0u;
    std::uint8_t curLdn = 0u;
    std::uint8_t curHwmIdx = 0u;
    std::uint8_t curHwmBank = 0u;
    std::uint8_t sbRmiErr = 0u;
    std::uint8_t sbRmiBusy = 0u;
    std::uint8_t sbRmiCtrl = 0u;
    std::uint8_t sbRmiTsi = 0u;
    std::uint8_t sbRmiBank = 0u;
    bool sawCustomHwmPort = false;
    bool sawCustomSbRmiPort = false;
    bool sawSbRmiClear09 = false;
    bool sawSbRmiSlaveAddr05 = false;
    bool sawSbRmiStart04 = false;
    bool sawSbRmiBusyPoll0E = false;

    int checkpoint() const override { return forcedErr; }

    int ioRead(std::uint16_t port, int, std::uint32_t &out) override {
        ++ioOps;
        out = 0u;
        if (forcedErr != 0) return forcedErr;
        if (port == 0x2Fu) {
            if (curLdn == 0x0Bu) {
                if (curSioIdx == 0x60u) out = 0x02u;      // custom HWM base 0x02A0
                else if (curSioIdx == 0x61u) out = 0xA0u;
                else if (curSioIdx == 0x62u) out = 0x0Bu; // custom SIO SMB base 0x0B40
                else if (curSioIdx == 0x63u) out = 0x40u;
                else if (curSioIdx == 0x66u) out = 0x0Bu; // custom SB-RMI base 0x0B60
                else if (curSioIdx == 0x67u) out = 0x60u;
            }
            return 0;
        }
        if (port == 0x02A6u) {
            sawCustomHwmPort = true;
            if (curHwmBank == 4u && curHwmIdx == 0x80u) out = 0x96u;
            return 0;
        }
        if (port >= 0x0B60u && port <= 0x0B6Fu) {
            sawCustomSbRmiPort = true;
            const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0B60u);
            if (off == 0x00u) out = 0x5Cu;
            else if (off == 0x04u) out = sbRmiCtrl;
            else if (off == 0x09u) out = sbRmiErr;
            else if (off == 0x0Du) out = sbRmiTsi;
            else if (off == 0x0Eu) {
                sawSbRmiBusyPoll0E = true;
                out = sbRmiBusy;
            } else if (off == 0x0Fu) out = sbRmiBank;
            return 0;
        }
        return 0;
    }

    int ioWrite(std::uint16_t port, int, std::uint32_t value) override {
        ++ioOps;
        if (forcedErr != 0) return forcedErr;
        if (port == 0x2Eu) {
            curSioIdx = static_cast<std::uint8_t>(value & 0xFFu);
        } else if (port == 0x2Fu && curSioIdx == 0x07u) {
            curLdn = static_cast<std::uint8_t>(value & 0xFFu);
        } else if (port == 0x02A5u) {
            sawCustomHwmPort = true;
            curHwmIdx = static_cast<std::uint8_t>(value & 0xFFu);
        } else if (port == 0x02A6u && curHwmIdx == 0x4Eu) {
            sawCustomHwmPort = true;
            curHwmBank = static_cast<std::uint8_t>(value & 0xFFu);
        } else if (port >= 0x0B60u && port <= 0x0B6Fu) {
            sawCustomSbRmiPort = true;
            const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0B60u);
            if (off == 0x09u && value == 0x3Eu) {
                sawSbRmiClear09 = true;
                sbRmiErr = 0x00u;
            } else if (off == 0x05u) {
                sawSbRmiSlaveAddr05 = true;
            } else if (off == 0x04u) {
                sbRmiCtrl = static_cast<std::uint8_t>(value & 0x7Fu);
                if ((value & 0x80u) != 0u) {
                    sawSbRmiStart04 = true;
                    sbRmiErr = 0x00u;
                    sbRmiBusy = 0x02u; // (st & 3) == 2 done
                }
            } else if (off == 0x0Du) {
                sbRmiTsi = static_cast<std::uint8_t>(value & 0xFFu);
            } else if (off == 0x0Fu) {
                sbRmiBank = static_cast<std::uint8_t>(value & 0x03u);
            }
        }
        return 0;
    }

    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0u; return forcedErr; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return forcedErr; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0u; return forcedErr; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return forcedErr; }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override { out = 0u; return forcedErr; }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { return forcedErr; }
    int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override { out = 0u; return forcedErr; }
    int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { return forcedErr; }
    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override {
        CpuIdReply r;
        r.error = forcedErr;
        return r;
    }
    R8Clock &clock() override { return clk; }
};

class MockR8SmbusForLegacyVrm final : public R8SmbusI2cTransport {
public:
    std::map<std::uint16_t, std::uint8_t> regs;
    std::map<std::uint32_t, std::uint16_t> words;
    std::uint8_t curPage = 0u;
    unsigned readCount = 0u;
    unsigned writeCount = 0u;
    std::uint8_t lastWriteAddr = 0u;
    std::uint8_t lastWriteCmd = 0u;
    std::uint8_t lastWriteVal = 0u;

    static std::uint16_t k(std::uint8_t addr, std::uint8_t cmd) {
        return static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | cmd);
    }
    static std::uint32_t pk(std::uint8_t addr, std::uint8_t page, std::uint8_t cmd) {
        return (static_cast<std::uint32_t>(addr) << 16u) |
               (static_cast<std::uint32_t>(page) << 8u) | cmd;
    }

    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        return R8BusProbeStatus::Hit;
    }
    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        ++readCount;
        const auto it = regs.find(k(addr, cmd));
        out = (it != regs.end()) ? it->second : static_cast<std::uint8_t>(cmd & 0xFFu);
        return 0;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        ++writeCount;
        lastWriteAddr = addr;
        lastWriteCmd = cmd;
        lastWriteVal = val;
        if (cmd == 0x00u || cmd == 0xFFu) curPage = val;
        regs[k(addr, cmd)] = val;
        return 0;
    }
    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        ++readCount;
        const auto it = words.find(pk(addr, curPage, cmd));
        out = (it != words.end()) ? it->second : 0u;
        return 0;
    }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        ++writeCount;
        return 0;
    }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t, std::uint8_t *, std::size_t, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        return -ENOTSUP;
    }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t, const std::uint8_t *, std::size_t, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        return -ENOTSUP;
    }
    int resetController() override { return 0; }
};

std::vector<std::uint8_t> makeSyntheticEcImage128k(const char *ver4, std::uint8_t brdType) {
    std::vector<std::uint8_t> img(R84FlashEcEngine::kImageSizeBytes, 0xFFu);
    static const char kTag[5] = {'M', 'B', 'E', 'C', '-'};
    std::memcpy(img.data() + R84FlashEcEngine::kFastMarkerOffsetA, kTag, 5u);
    std::memcpy(img.data() + R84FlashEcEngine::kFastMarkerOffsetA + 5u, ver4, 4u);
    img[R84FlashEcEngine::kBrdTypeOffsetA] = brdType;
    img[R84FlashEcEngine::kBrdTypeOffsetB] = brdType;
    img[R84FlashEcEngine::kDontUpdateOffset] = 0x00u;
    return img;
}

bool writeFileBytes(const QString &path, const std::vector<std::uint8_t> &bytes) {
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    const qint64 n = f.write(reinterpret_cast<const char *>(bytes.data()),
                             static_cast<qint64>(bytes.size()));
    f.close();
    return n == static_cast<qint64>(bytes.size());
}

} // namespace

class R9D05GuiTest : public QObject {
    Q_OBJECT
private slots:
    void testCatalogAndConstructorZeroIo() {
        const R9ParityEntry *engEntry = findR9ParityByFeatureId("r9.d05.board_eng");
        QVERIFY(engEntry != nullptr);
        QCOMPARE(QString::fromStdString(engEntry->guiObjectName), QStringLiteral("r9D05BoardEngPanel"));
        QCOMPARE(QString::fromStdString(engEntry->cliCommand), QStringLiteral("r9-board-eng"));
        QCOMPARE(engEntry->cliSubcommands.size(), static_cast<std::size_t>(15u));
        QCOMPARE(static_cast<int>(engEntry->safety), static_cast<int>(R9WriteSafety::ExplicitApplyConfirm));

        const R9ParityEntry *flashEntry = findR9ParityByFeatureId("r9.d05.flashec");
        QVERIFY(flashEntry != nullptr);
        QCOMPARE(QString::fromStdString(flashEntry->guiObjectName), QStringLiteral("r9D05FlashEcPanel"));
        QCOMPARE(QString::fromStdString(flashEntry->cliCommand), QStringLiteral("r9-flashec"));
        QCOMPARE(flashEntry->cliSubcommands.size(), static_cast<std::size_t>(3u));
        QCOMPARE(static_cast<int>(flashEntry->safety), static_cast<int>(R9WriteSafety::HardBlocked));
        QVERIFY(!flashEntry->supportsLive);
        QVERIFY(flashEntry->supportsOffline);

        auto bus = std::make_shared<CountingLowLevelBus>();
        R9PanelLiveContext ctx;
        ctx.transports = makeR9LiveTransportBundleFromBus(bus);
        ctx.suppressDialogs = true;

        R9D05BoardEngPanel engPanel(ctx);
        R9D05FlashEcPanel flashPanel(ctx);

        // ZERO hardware I/O in constructors & poll timer OFF by default!
        QCOMPARE(bus->totalOps.load(), 0u);
        QCOMPARE(engPanel.objectName(), QStringLiteral("r9D05BoardEngPanel"));
        QCOMPARE(flashPanel.objectName(), QStringLiteral("r9D05FlashEcPanel"));
        QVERIFY(!engPanel.isPollingActive());
        QCOMPARE(engPanel.subTabs()->count(), 15);

        QTabWidget hostTabs;
        addR9D05Tabs(&hostTabs, ctx);
        QCOMPARE(hostTabs.count(), 2);
        QCOMPARE(bus->totalOps.load(), 0u);

        // Optional poll timer: starts ONLY on explicit user request, stops cleanly on close().
        engPanel.startTelemetryPoll(250);
        QVERIFY(engPanel.isPollingActive());
        engPanel.close();
        QVERIFY(!engPanel.isPollingActive());
    }

    void testAllOfflineCapturesAndExport() {
        R9PanelLiveContext ctx;
        ctx.suppressDialogs = true;
        R9D05BoardEngPanel panel(ctx);

        const char *const kCaptures[] = {
            "{\"board\":\"global\",\"action\":\"s02b-ecsmbus\",\"inputs\":{\"port\":1,\"protocol\":0,\"byte_count\":8}}",
            "{\"board\":\"global\",\"action\":\"s02b-pch-smbus\",\"inputs\":{\"protocol\":5,\"byte_count\":16}}",
            "{\"board\":\"global\",\"action\":\"s02b-nct-sio\",\"inputs\":{\"vendor_id_hi\":163,\"vcore_raw\":150,\"smb_word\":4660}}",
            "{\"board\":\"global\",\"action\":\"s02b-peci\",\"inputs\":{\"completion_code\":64,\"host_id\":2}}",
            "{\"board\":\"global\",\"action\":\"s02b-sbrmi\",\"inputs\":{\"status_code\":0,\"mailbox_preset\":3}}",
            "{\"board\":\"global\",\"action\":\"s02b-clkgen\",\"inputs\":{\"is_adl\":false,\"n\":1000,\"div_code\":9}}",
            "{\"board\":\"global\",\"action\":\"s02b-fivr-vtargets\",\"inputs\":{\"domain\":4,\"target_mv\":1100.0}}",
            "{\"board\":\"global\",\"action\":\"s02b-ezvalues\",\"inputs\":{\"dword\":2779096485,\"start\":0,\"end_or_width\":32,\"use_width\":true}}",
            "{\"board\":\"global\",\"action\":\"s02b-bios-cap\",\"inputs\":{\"header_len\":2048,\"bios_len\":4096}}",
            "{\"board\":\"global\",\"action\":\"s02b-rawvrm-sa\",\"inputs\":{\"motherboard\":\"ROG MAXIMUS XII APEX\",\"page\":0}}",
            "{\"board\":\"global\",\"action\":\"s02b-vrmread-sa\",\"inputs\":{\"checkvrm\":1}}",
            "{\"board\":\"global\",\"action\":\"s02b-ir3520-pch\",\"inputs\":{\"pch_76_fc\":73}}",
            "{\"board\":\"global\",\"action\":\"s02b-zenith-soc-vrm\",\"inputs\":{\"index\":2,\"value\":10}}",
            "{\"board\":\"global\",\"action\":\"s02b-mps2971\",\"inputs\":{\"checkvrm\":4,\"ll\":4}}",
            "{\"board\":\"global\",\"action\":\"s02b-usb-osc\",\"inputs\":{\"sample_rate\":1000.0,\"raw_adc\":2048}}",
            "{\"board\":\"global\",\"action\":\"s02b-osc-clamp\",\"inputs\":{\"motherboard\":\"ROG MAXIMUS Z690 APEX\",\"is_amd\":false,\"ceil_high_mv\":1350.0}}",
            "{\"board\":\"global\",\"action\":\"s02b-get-ac-ll\",\"inputs\":{\"checkvrm\":4,\"ec_f1\":44,\"vrm_rd_ll\":4}}",
            "{\"board\":\"global\",\"action\":\"s02b-slipstream-ec\",\"inputs\":{\"bios_size\":131072}}",
            "{\"subcommand\":\"clkgen\",\"inputs\":{\"is_adl\":true,\"div\":100.0}}"
        };

        const std::size_t count = sizeof(kCaptures) / sizeof(kCaptures[0]);
        for (std::size_t i = 0; i < count; ++i) {
            QString err;
            QVERIFY2(panel.loadOfflineCaptureJson(QString::fromUtf8(kCaptures[i]), &err),
                     qPrintable(err));
            QVERIFY(panel.resultsTable()->rowCount() >= 1);
        }

        const QString csv = panel.exportResultsCsv();
        QVERIFY(csv.contains(QStringLiteral("Subcommand,Field,Value,Detail")));
        const QString json = panel.exportResultsJson();
        const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
        QVERIFY(doc.isArray() && !doc.array().isEmpty());

        // Malformed capture rejected cleanly.
        QString badErr;
        QVERIFY(!panel.loadOfflineCaptureJson(QStringLiteral("{bad json"), &badErr));
        QVERIFY(!badErr.isEmpty());
    }

    void testEcSmbusAndPchSmbusWriteGating() {
        auto ec = std::make_shared<MockEc>();
        MockEcSmbus ecSmb;
        ecSmb.presentAddrs.push_back(0x40u);
        ecSmb.bytes[MockEcSmbus::k(0x40u, 0x00u)] = 0x5Au;

        MockPchSmbus pchSmb;
        pchSmb.bytes[MockPchSmbus::k(0x76u, 0xFCu)] = 0x49u;

        R9PanelLiveContext ctx;
        ctx.transports.ec = ec;
        ctx.suppressDialogs = true;

        R9D05BoardEngPanel panel(ctx);
        panel.setEcSmbusOverride(&ecSmb);
        panel.setPchSmbusOverride(&pchSmb);

        bool allowWrite = false;
        unsigned confirmCalls = 0u;
        panel.setConfirmHook([&](const QString &, const QString &) -> bool {
            ++confirmCalls;
            return allowWrite;
        });

        // EC SMBus scan & read
        QCOMPARE(panel.onEcSmbScan(), 0);
        QCOMPARE(panel.onEcSmbRead(), 0);

        // EC SMBus write denied by confirm hook -> -ECANCELED, 0 writes
        QCOMPARE(panel.onEcSmbWrite(), -ECANCELED);
        QCOMPARE(ecSmb.writeCount, 0u);
        QCOMPARE(confirmCalls, 1u);

        // EC SMBus write approved -> executes
        allowWrite = true;
        QCOMPARE(panel.onEcSmbWrite(), 0);
        QCOMPARE(ecSmb.writeCount, 1u);

        // PCH SMBus scan & read
        QCOMPARE(panel.onPchSmbScan(), 0);
        QCOMPARE(panel.onPchSmbRead(), 0);

        // PCH SMBus write denied
        allowWrite = false;
        QCOMPARE(panel.onPchSmbWrite(), -ECANCELED);
        QCOMPARE(pchSmb.writeCount, 0u);

        // PCH SMBus write approved
        allowWrite = true;
        QCOMPARE(panel.onPchSmbWrite(), 0);
        QCOMPARE(pchSmb.writeCount, 1u);

        // PCH SMBus H06: I2cRead protocol MUST reject write with -EINVAL and 0 writes
        auto *pchProto = panel.findChild<QComboBox *>(QStringLiteral("r9D05PchSmbProtoCombo"));
        QVERIFY(pchProto != nullptr);
        pchProto->setCurrentIndex(7); // I2cRead
        QCOMPARE(panel.onPchSmbWrite(), -EINVAL);
        QCOMPARE(pchSmb.writeCount, 1u);
    }

    void testNctSioPeciSbRmiLiveAndGates() {
        auto ec = std::make_shared<MockEc>();
        ec->setRam(0u, 0x3Bu, 48u);

        MockSio sio;
        sio.hwm[MockSio::k(0u, 0x4Fu)] = R84NctSioController::kExpectedVendorIdHi; // 0xA3
        sio.hwm[MockSio::k(4u, 0x80u)] = 150u; // VCORE = 1200 mV

        MockPeci peci;
        MockSbRmi sbrmi;

        R9PanelLiveContext ctx;
        ctx.transports.ec = ec;
        ctx.suppressDialogs = true;

        R9D05BoardEngPanel panel(ctx);
        panel.setSioOverride(&sio);
        panel.setPeciOverride(&peci);
        panel.setSbRmiOverride(&sbrmi);

        bool allowWrite = false;
        panel.setConfirmHook([&](const QString &, const QString &) -> bool { return allowWrite; });

        // NCT SIO poll + write gate + H07 Block write reject
        QCOMPARE(panel.onNctSioInitAndPoll(), 0);
        QVERIFY(panel.resultsTable()->rowCount() >= 24);
        QCOMPARE(panel.onNctSioWriteHwm(), -ECANCELED);
        QCOMPARE(sio.writeCount, 0u);
        allowWrite = true;
        QCOMPARE(panel.onNctSioWriteHwm(), 0);
        QCOMPARE(sio.writeCount, 1u);

        auto *sioSmbProto = panel.findChild<QComboBox *>(QStringLiteral("r9D05NctSioSmbProtoCombo"));
        QVERIFY(sioSmbProto != nullptr);
        sioSmbProto->setCurrentIndex(2); // Block
        QCOMPARE(panel.onNctSioWriteSmb(), -ENOTSUP);

        // PECI: H05 single-shot write + confirm gate
        QCOMPARE(panel.onPeciGetDib(), 0);
        QCOMPARE(panel.onPeciGetTemp(), 0);
        QCOMPARE(panel.onPeciCustomRead(), 0);
        allowWrite = false;
        QCOMPARE(panel.onPeciCustomWrite(), -ECANCELED);
        QCOMPARE(peci.customWriteCalls, 0u);
        allowWrite = true;
        QCOMPARE(panel.onPeciCustomWrite(), 0);
        QCOMPARE(peci.customWriteCalls, 1u); // Strictly single-shot!

        // SB-RMI: read, scan, mailbox & process call gated
        QCOMPARE(panel.onSbRmiReadByte(), 0);
        QCOMPARE(panel.onSbRmiScanAddrs(), 0);
        allowWrite = false;
        QCOMPARE(panel.onSbRmiSendMailbox(), -ECANCELED);
        QCOMPARE(sbrmi.mailboxCount, 0u);
        allowWrite = true;
        QCOMPARE(panel.onSbRmiSendMailbox(), 0);
        QCOMPARE(sbrmi.mailboxCount, 1u);
        QCOMPARE(panel.onSbRmiSendProcessCall(), 0);
        QCOMPARE(sbrmi.processCallCount, 1u);
    }

    void testClkGenFivrEzValuesBiosCap() {
        auto ec = std::make_shared<MockEc>();
        ec->setRam(2u, 0xC3u, 0x93u); // divCode=9 (div=10), N hi=3
        ec->setRam(2u, 0xC4u, 0xE8u); // N=0x3E8=1000 -> BCLK=100 MHz
        ec->setRam(0u, 0x01u, 0x00u); // ADL gate pass

        R9PanelLiveContext ctx;
        ctx.transports.ec = ec;
        ctx.suppressDialogs = true;
        R9D05BoardEngPanel panel(ctx);

        bool allowWrite = false;
        panel.setConfirmHook([&](const QString &, const QString &) -> bool { return allowWrite; });

        // ClockGen read + write gate
        QCOMPARE(panel.onClkGenRead(), 0);
        QCOMPARE(panel.onClkGenApplyN(), -ECANCELED);
        const unsigned writesBefore = ec->writeCount;
        allowWrite = true;
        QCOMPARE(panel.onClkGenApplyN(), 0);
        QVERIFY(ec->writeCount > writesBefore);
        QCOMPARE(panel.onClkGenApplyDiv(), 0);

        // FIVR refresh (5 domains + 13 ADCs = 18 rows) + target apply gate
        QCOMPARE(panel.onFivrRefresh(), 0);
        QCOMPARE(panel.resultsTable()->rowCount(), 18);
        allowWrite = false;
        QCOMPARE(panel.onFivrApplyTarget(), -ECANCELED);
        allowWrite = true;
        QCOMPARE(panel.onFivrApplyTarget(), 0);

        // EZ Values H11 full 32-bit width extract & insert
        auto *startSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D05EzStartBitSpin"));
        auto *endSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D05EzEndOrWidthSpin"));
        auto *widthChk = panel.findChild<QCheckBox *>(QStringLiteral("r9D05EzUseWidthCheck"));
        QVERIFY(startSpin && endSpin && widthChk);
        startSpin->setValue(0);
        endSpin->setValue(32);
        widthChk->setChecked(true);
        QCOMPARE(panel.onEzValuesExtract(), 0);
        QCOMPARE(panel.onEzValuesInsert(), 0);

        // BIOS CAP offline builder (H04 UAF-free)
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString hdrPath = dir.path() + QStringLiteral("/header_long_path_uaf_safety.bin");
        const QString binPath = dir.path() + QStringLiteral("/bios_image_long_path_uaf_safety.bin");
        const QString capPath = dir.path() + QStringLiteral("/output_bios.cap");
        QVERIFY(writeFileBytes(hdrPath, std::vector<std::uint8_t>(2048u, 0xAAu)));
        QVERIFY(writeFileBytes(binPath, std::vector<std::uint8_t>(4096u, 0x55u)));
        std::size_t written = 0u;
        QCOMPARE(panel.runBiosCapBuild(hdrPath, binPath, capPath, &written), 0);
        QCOMPARE(written, static_cast<std::size_t>(6144u));
    }

    void testLegacyVrmAndMps2971() {
        auto ec = std::make_shared<MockEc>();
        MockEcSmbus ecSmb;
        MockPchSmbus pchSmb;
        pchSmb.bytes[MockPchSmbus::k(0x76u, 0xFCu)] = 0x49u; // IR3520 expected ID
        MockLegacyVrm vrm;

        R9PanelLiveContext ctx;
        ctx.transports.ec = ec;
        ctx.suppressDialogs = true;
        R9D05BoardEngPanel panel(ctx);
        panel.setEcSmbusOverride(&ecSmb);
        panel.setPchSmbusOverride(&pchSmb);
        panel.setLegacyVrmOverride(&vrm);

        bool allowWrite = false;
        panel.setConfirmHook([&](const QString &, const QString &) -> bool { return allowWrite; });

        auto *modeCombo = panel.findChild<QComboBox *>(QStringLiteral("r9D05LegacyVrmModeCombo"));
        auto *writeBtn = panel.findChild<QPushButton *>(QStringLiteral("r9D05LegacyVrmWriteBtn"));
        QVERIFY(modeCombo && writeBtn);

        // Raw SA VRM (MAXIMUS XII)
        modeCombo->setCurrentIndex(0);
        QCOMPARE(panel.onLegacyVrmRefresh(), 0);
        QCOMPARE(panel.onLegacyVrmWriteEntry(), -ECANCELED);
        allowWrite = true;
        QCOMPARE(panel.onLegacyVrmWriteEntry(), 0);
        QCOMPARE(vrm.writeCount, 1u);

        // SA VRM Telemetry (read-only)
        modeCombo->setCurrentIndex(1);
        QVERIFY(!writeBtn->isEnabled());
        QCOMPARE(panel.onLegacyVrmRefresh(), 0);
        QCOMPARE(panel.onLegacyVrmWriteEntry(), -EPERM);

        // IR3520 PCH 0x76 (strictly read-only, H13)
        modeCombo->setCurrentIndex(2);
        QVERIFY(!writeBtn->isEnabled());
        QCOMPARE(panel.onLegacyVrmRefresh(), 0);
        QCOMPARE(panel.onLegacyVrmWriteEntry(), -EPERM);
        QCOMPARE(pchSmb.writeCount, 0u);

        // Zenith SOC VRM @ 0x44
        modeCombo->setCurrentIndex(3);
        QVERIFY(writeBtn->isEnabled());
        QCOMPARE(panel.onLegacyVrmRefresh(), 0);
        QCOMPARE(panel.onLegacyVrmWriteEntry(), 0);
        QCOMPARE(vrm.writeCount, 2u);

        // MPS2971 (checkvrm == 4 gate + gated writes)
        QCOMPARE(panel.onMps2971CheckGate(), 0);
        allowWrite = false;
        QCOMPARE(panel.onMps2971SetLoadline(), -ECANCELED);
        QCOMPARE(ecSmb.writeCount, 0u);
        allowWrite = true;
        QCOMPARE(panel.onMps2971SetLoadline(), 0);
        QCOMPARE(panel.onMps2971SetVcore(), 0);
        QCOMPARE(panel.onMps2971DisableOcp(), 0);
        QCOMPARE(panel.onMps2971DisableOtp(), 0);
        QVERIFY(ecSmb.writeCount > 0u);
    }

    void testUsbOscOscClampGetAcLlSlipstream() {
        auto ec = std::make_shared<MockEc>();
        ec->setRam(0u, 0xF1u, 0x2Cu);

        R9PanelLiveContext ctx;
        ctx.transports.ec = ec;
        ctx.suppressDialogs = true;
        R9D05BoardEngPanel panel(ctx);

        // USB OSC absent -> H03 returns -ENODEV cleanly (NEVER exit(0)!)
        QCOMPARE(panel.onUsbOscProbeOpen(), -ENODEV);

        // Inject present mock USB OSC -> probe, acquire, render QPainter curve!
        MockUsbOsc osc;
        panel.setUsbOscOverride(&osc);
        QCOMPARE(panel.onUsbOscProbeOpen(), 0);
        QCOMPARE(panel.onUsbOscAcquire(), 0);
        QCOMPARE(panel.usbOscCurve()->seriesCount(), 1);

        const QString csv6 = QStringLiteral("0,1200,10,20,30,40\n1,1210,11,21,31,41\n");
        QCOMPARE(panel.loadUsbOscPlaybackCsvText(csv6), 0);
        QCOMPARE(panel.compareUsbOscCsvTexts(csv6, csv6), 0);
        QCOMPARE(panel.onUsbOscClose(), 0);

        // OSC-Clamp compute + 2-series curve + 14 EC Bank-1 writes gated
        QCOMPARE(panel.onOscClampComputeCurve(), 0);
        QCOMPARE(panel.oscClampCurve()->seriesCount(), 2);
        const QPixmap curveShot = panel.oscClampCurve()->grab();
        QVERIFY(!curveShot.isNull() && curveShot.width() > 0 && curveShot.height() > 0);
        QVERIFY(panel.oscClampCurve()->paintCount() >= 1u);

        bool allowWrite = false;
        panel.setConfirmHook([&](const QString &, const QString &) -> bool { return allowWrite; });
        const unsigned ecWritesBefore = ec->writeCount;
        QCOMPARE(panel.onOscClampApplyDynamic(), -ECANCELED);
        QCOMPARE(ec->writeCount, ecWritesBefore);
        allowWrite = true;
        QCOMPARE(panel.onOscClampApplyDynamic(), 0);
        QCOMPARE(ec->writeCount, ecWritesBefore + 14u);

        // Get AC-LL lookup + live run (confirm-gated, verifies MSR & VRM restored!)
        QCOMPARE(panel.onGetAcLlLookupCometi(), 0);
        MockGetAcLlPlatform acPlatform;
        panel.setGetAcLlPlatformOverride(&acPlatform);
        allowWrite = false;
        QCOMPARE(panel.onGetAcLlRunLive(), -ECANCELED);
        QCOMPARE(acPlatform.msrWrites, 0u);
        allowWrite = true;
        QCOMPARE(panel.onGetAcLlRunLive(), 0);
        QVERIFY(panel.lastGetAcLlResult().msrRestored);
        QVERIFY(panel.lastGetAcLlResult().vrmOffsetRestored);

        // Slipstream EC offline inspect, extract, and patch (H02 immutable input copy)
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        std::vector<std::uint8_t> biosImg(0x40000u, 0xFFu);
        const std::size_t ecOff = 0x10000u;
        const auto &sigA = R84SlipstreamEcEngine::signatureA();
        std::memcpy(biosImg.data() + ecOff, sigA.data(), sigA.size());
        static const char kOldVer[] = "MBEC-0701";
        std::memcpy(biosImg.data() + ecOff + R84SlipstreamEcEngine::kVersionScanBegin, kOldVer, sizeof(kOldVer) - 1u);
        biosImg[ecOff + R84SlipstreamEcEngine::kBrdTypeOffset] = 0x12u;

        std::vector<std::uint8_t> newEc(R84SlipstreamEcEngine::kEcRegionBytes, 0x33u);
        std::memcpy(newEc.data(), sigA.data(), sigA.size());
        // D05-04: include "MB" marker in [0x200F..0x2018] so overrideVer patches in-place cleanly.
        std::memcpy(newEc.data() + R84SlipstreamEcEngine::kVersionScanBegin + 2u, "MBEC-0000", 9u);
        newEc[R84SlipstreamEcEngine::kVersionScanBegin + 2u + 9u] = 0x00u;

        const QString biosInPath = dir.path() + QStringLiteral("/bios_in.bin");
        const QString ecInPath = dir.path() + QStringLiteral("/ec_in.bin");
        const QString ecExtPath = dir.path() + QStringLiteral("/ec_extracted.bin");
        const QString biosOutPath = dir.path() + QStringLiteral("/bios_patched.bin");
        QVERIFY(writeFileBytes(biosInPath, biosImg));
        QVERIFY(writeFileBytes(ecInPath, newEc));

        R84SlipstreamResult inspRes;
        QCOMPARE(panel.runSlipstreamInspect(biosInPath, &inspRes), 0);
        QCOMPARE(inspRes.ecOffset, ecOff);
        QCOMPARE(inspRes.brdType, static_cast<std::uint8_t>(0x12u));
        QCOMPARE(panel.runSlipstreamExtract(biosInPath, ecExtPath), 0);

        R84SlipstreamResult patchRes;
        QCOMPARE(panel.runSlipstreamPatch(biosInPath, ecInPath, biosOutPath, QStringLiteral("MBEC-0802"), 0x44, &patchRes), 0);
        QCOMPARE(patchRes.brdType, static_cast<std::uint8_t>(0x44u));
        QCOMPARE(QString::fromStdString(patchRes.ecVersion), QStringLiteral("MBEC-0802"));
        QCOMPARE(patchRes.sha256Hex.size(), static_cast<std::size_t>(64u));
    }

    void testFlashEcPanelHardBlockAndOfflineOnly() {
        auto bus = std::make_shared<CountingLowLevelBus>();
        R9PanelLiveContext ctx;
        ctx.transports = makeR9LiveTransportBundleFromBus(bus);
        ctx.suppressDialogs = true;

        R9D05FlashEcPanel panel(ctx);
        QCOMPARE(panel.objectName(), QStringLiteral("r9D05FlashEcPanel"));
        QCOMPARE(bus->totalOps.load(), 0u);

        // Permanent safety banner & disabled live flash button
        QVERIFY(panel.safetyBanner() != nullptr);
        QVERIFY(panel.safetyBanner()->text().contains(QStringLiteral("H01")));
        QVERIFY(panel.safetyBanner()->text().contains(QStringLiteral("-EPERM")));
        QVERIFY(panel.liveFlashButton() != nullptr);
        QVERIFY(!panel.liveFlashButton()->isEnabled());

        // Direct call to live flash handler ALWAYS returns -EPERM with ZERO bus calls!
        QCOMPARE(panel.attemptLiveHardwareFlash(), -EPERM);
        QCOMPARE(panel.lastError(), -EPERM);
        QCOMPARE(panel.liveBlockAttempts(), 1u);
        QCOMPARE(bus->totalOps.load(), 0u);

        // Even if button is forcibly re-enabled and clicked, handler re-disables & returns -EPERM with 0 bus calls!
        panel.liveFlashButton()->setEnabled(true);
        panel.liveFlashButton()->click();
        QVERIFY(!panel.liveFlashButton()->isEnabled());
        QCOMPARE(panel.lastError(), -EPERM);
        QCOMPARE(panel.liveBlockAttempts(), 2u);
        QCOMPARE(bus->totalOps.load(), 0u);

        // Core H01 device check with non-mock device -> -EPERM and 0 erases!
        LiveNonMockFlashDevice liveDev;
        const std::vector<std::uint8_t> ecImg = makeSyntheticEcImage128k("0801", 0x22u);
        QCOMPARE(panel.attemptFlashOnDevice(liveDev, ecImg), -EPERM);
        QCOMPARE(liveDev.eraseCalls, 0u);
        QCOMPARE(bus->totalOps.load(), 0u);

        // Offline status, inspect, and patch-offline workflow (ZERO bus calls!)
        QCOMPARE(panel.refreshPolicyStatus(), 0);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString inPath = dir.path() + QStringLiteral("/ec_orig.bin");
        const QString outPath = dir.path() + QStringLiteral("/ec_patched.bin");
        QVERIFY(writeFileBytes(inPath, ecImg));

        QCOMPARE(panel.inspectRomFile(inPath), 0);
        QVERIFY(panel.exportResultsJson().contains(QStringLiteral("0801")));

        // In-place overwrite rejected cleanly
        QCOMPARE(panel.patchRomFileOffline(inPath, inPath), -EINVAL);

        auto *verEdit = panel.findChild<QLineEdit *>(QStringLiteral("r9D05FlashEcOverrideVer"));
        auto *brdSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D05FlashEcOverrideBrd"));
        auto *dontUpdChk = panel.findChild<QCheckBox *>(QStringLiteral("r9D05FlashEcDontUpdateCheck"));
        QVERIFY(verEdit && brdSpin && dontUpdChk);
        verEdit->setText(QStringLiteral("0902"));
        brdSpin->setValue(0x55);
        dontUpdChk->setChecked(true);

        QCOMPARE(panel.patchRomFileOffline(inPath, outPath), 0);

        // Re-inspect patched copy to confirm all 3 offline mutations landed
        QCOMPARE(panel.inspectRomFile(outPath), 0);
        const QString patchedJson = panel.exportResultsJson();
        QVERIFY(patchedJson.contains(QStringLiteral("0902")));
        QVERIFY(patchedJson.contains(QStringLiteral("0x55")));
        QVERIFY(patchedJson.contains(QStringLiteral("0x4d")));

        // Offline capture with live_hardware=true MUST fail with -EPERM
        QString capErr;
        QVERIFY(!panel.loadOfflineCaptureJson(
            QStringLiteral("{\"board\":\"global\",\"action\":\"s02b-flashec-mock\",\"inputs\":{\"live_hardware\":true}}"),
            &capErr));
        QCOMPARE(panel.lastError(), -EPERM);

        // Entire FlashEC panel lifecycle performed ZERO bus operations!
        QCOMPARE(bus->totalOps.load(), 0u);
    }

    void testLazySioAndSbRmiInitAndErrorPropagation() {
        auto bus = std::make_shared<StatefulSioSbRmiLowLevelBus>();
        R9PanelLiveContext ctx;
        ctx.transports = makeR9LiveTransportBundleFromBus(bus);
        ctx.suppressDialogs = true;

        R9D05BoardEngPanel panel(ctx);
        // Zero I/O during construction!
        QCOMPARE(bus->ioOps, 0u);

        // Cancelled write MUST NOT trigger lazy SIO/SB-RMI initialize() I/O!
        panel.setConfirmHook([](const QString &, const QString &) -> bool { return false; });
        QCOMPARE(panel.onNctSioWriteHwm(), -ECANCELED);
        QCOMPARE(panel.onSbRmiWriteByte(), -ECANCELED);
        QCOMPARE(bus->ioOps, 0u);

        // Direct read on NCT SIO HWM (without clicking Poll first) lazily runs initialize(false)
        // and discovers custom HWM base 0x02A0!
        QCOMPARE(panel.onNctSioReadHwm(), 0);
        QVERIFY(bus->sawCustomHwmPort);
        QVERIFY(panel.exportResultsJson().contains(QStringLiteral("0x96")));

        // Direct read on SB-RMI (without clicking Init first) lazily runs initialize()
        // and discovers custom SB-RMI base 0x0B60 using exact Nuvoton SIO SMBus offsets (BUG-03)!
        QCOMPARE(panel.onSbRmiReadByte(), 0);
        QVERIFY(bus->sawCustomSbRmiPort);
        QVERIFY(bus->sawSbRmiClear09);
        QVERIFY(bus->sawSbRmiSlaveAddr05);
        QVERIFY(bus->sawSbRmiStart04);
        QVERIFY(bus->sawSbRmiBusyPoll0E);
        QVERIFY(panel.exportResultsJson().contains(QStringLiteral("0x5c")));

        // Error propagation when lowLevel init fails (-EACCES):
        auto failBus = std::make_shared<StatefulSioSbRmiLowLevelBus>();
        failBus->forcedErr = -EACCES;
        R9PanelLiveContext failCtx;
        failCtx.transports = makeR9LiveTransportBundleFromBus(failBus);
        failCtx.suppressDialogs = true;

        R9D05BoardEngPanel failPanel(failCtx);
        QCOMPARE(failBus->ioOps, 0u);
        QCOMPARE(failPanel.onNctSioReadHwm(), -EACCES);
        QCOMPARE(failPanel.lastError(), -EACCES);
        QCOMPARE(failPanel.onSbRmiReadByte(), -EACCES);
        QCOMPARE(failPanel.lastError(), -EACCES);
    }

    void testLiveLegacyVrmAdapter84EntriesAndBounds() {
        auto ec = std::make_shared<MockEc>();
        auto smbus = std::make_shared<MockR8SmbusForLegacyVrm>();
        R9PanelLiveContext ctx;
        ctx.transports.ec = ec;
        ctx.transports.ecSmbus = smbus;
        ctx.suppressDialogs = true;

        // No legacyVrmOverride_ -> exercises real LiveLegacyVrmAdapter!
        R9D05BoardEngPanel panel(ctx);
        panel.setConfirmHook([](const QString &, const QString &) -> bool { return true; });
        QCOMPARE(smbus->readCount, 0u);
        QCOMPARE(smbus->writeCount, 0u);

        auto *modeCombo = panel.findChild<QComboBox *>(QStringLiteral("r9D05LegacyVrmModeCombo"));
        auto *idxSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D05LegacyVrmEntryIdxSpin"));
        auto *valEdit = panel.findChild<QLineEdit *>(QStringLiteral("r9D05LegacyVrmEntryValEdit"));
        QVERIFY(modeCombo && idxSpin && valEdit);

        // Zenith SOC VRM @ 0x44 must read all 84 status items (R84ZenithSocVrmController::kStatusItemCount)!
        modeCombo->setCurrentIndex(3);
        QCOMPARE(panel.onLegacyVrmRefresh(), 0);
        QCOMPARE(panel.resultsTable()->rowCount(), 84);

        // Raw SA VRM (MAXIMUS XII) also reads all 84 status items!
        modeCombo->setCurrentIndex(0);
        QCOMPARE(panel.onLegacyVrmRefresh(), 0);
        QCOMPARE(panel.resultsTable()->rowCount(), 84);

        // Value > 0xFF MUST be rejected with -EINVAL and ZERO writes!
        modeCombo->setCurrentIndex(3);
        idxSpin->setValue(83);
        valEdit->setText(QStringLiteral("0x1FF"));
        QCOMPARE(panel.onLegacyVrmWriteEntry(), -EINVAL);
        QCOMPARE(smbus->writeCount, 0u);

        // Valid boundary index 83, value 0xAB succeeds and targets 0x44 reg 83!
        valEdit->setText(QStringLiteral("0xAB"));
        QCOMPARE(panel.onLegacyVrmWriteEntry(), 0);
        QCOMPARE(smbus->writeCount, 1u);
        QCOMPARE(smbus->lastWriteAddr, static_cast<std::uint8_t>(0x44u));
        QCOMPARE(smbus->lastWriteCmd, static_cast<std::uint8_t>(83u));
        QCOMPARE(smbus->lastWriteVal, static_cast<std::uint8_t>(0xABu));
    }

    void testBiosCapInPlaceOverwriteRejected() {
        R9PanelLiveContext ctx;
        ctx.suppressDialogs = true;
        R9D05BoardEngPanel panel(ctx);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString hdrPath = dir.path() + QStringLiteral("/cap_hdr.bin");
        const QString binPath = dir.path() + QStringLiteral("/bios_bin.bin");
        const std::vector<std::uint8_t> hdrData(64u, 0xAAu);
        const std::vector<std::uint8_t> binData(128u, 0x55u);
        QVERIFY(writeFileBytes(hdrPath, hdrData));
        QVERIFY(writeFileBytes(binPath, binData));

        std::size_t written = 999u;
        QCOMPARE(panel.runBiosCapBuild(hdrPath, binPath, hdrPath, &written), -EINVAL);
        QCOMPARE(written, static_cast<std::size_t>(0u));
        QCOMPARE(panel.runBiosCapBuild(hdrPath, binPath, binPath, &written), -EINVAL);
        QCOMPARE(written, static_cast<std::size_t>(0u));

        // Verify original input files remain untouched!
        QFile hdrCheck(hdrPath);
        QVERIFY(hdrCheck.open(QIODevice::ReadOnly));
        QCOMPARE(hdrCheck.size(), static_cast<qint64>(64));
        hdrCheck.close();
        QFile binCheck(binPath);
        QVERIFY(binCheck.open(QIODevice::ReadOnly));
        QCOMPARE(binCheck.size(), static_cast<qint64>(128));
        binCheck.close();
    }

    void testGetAcLlComputeAndH09MaxIZero() {
        R9PanelLiveContext ctx;
        ctx.suppressDialogs = true;
        R9D05BoardEngPanel panel(ctx);

        auto *targetSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D05AcLlTargetVSpin"));
        auto *minOscSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D05AcLlMinOscSpin"));
        auto *minSioSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D05AcLlMinSioSpin"));
        auto *maxISpin = panel.findChild<QDoubleSpinBox *>(QStringLiteral("r9D05AcLlMaxISpin"));
        auto *compBtn = panel.findChild<QPushButton *>(QStringLiteral("r9D05AcLlComputeBtn"));
        QVERIFY(targetSpin && minOscSpin && minSioSpin && maxISpin && compBtn);

        targetSpin->setValue(1350);
        minOscSpin->setValue(1150);
        minSioSpin->setValue(1080);
        maxISpin->setValue(100.0);

        QCOMPARE(panel.onGetAcLlCompute(), 0);
        QVERIFY(std::fabs(panel.lastGetAcLlResult().dcLl - 1.52) < 1e-6);
        QVERIFY(std::fabs(panel.lastGetAcLlResult().acLl - 2.0) < 1e-6);
        QVERIFY(panel.exportResultsJson().contains(QStringLiteral("DC LL:1.52, AC LL:2")));

        // D00-01 sub-1.0 mOhm regression: (1320 - 1200) / 150 = 0.8 (no integer truncation to 0!).
        double subDc = 0.0, subAc = 0.0;
        QCOMPARE(panel.computeGetAcLlOffline(1320, 1200, 1100, 150.0, &subDc, &subAc), 0);
        QVERIFY(std::fabs(subDc - 0.66) < 1e-6);
        QVERIFY(std::fabs(subAc - 0.8) < 1e-6);

        // H09 guard: max_i == 0.0 or < 1.0 MUST return -EDOM (never divide by zero!)
        maxISpin->setValue(0.0);
        QCOMPARE(panel.onGetAcLlCompute(), -EDOM);
        QCOMPARE(panel.lastError(), -EDOM);

        double dcOut = -1.0, acOut = -1.0;
        QCOMPARE(panel.computeGetAcLlOffline(1350, 1150, 1080, 0.5, &dcOut, &acOut), -EDOM);
        QVERIFY(std::fabs(dcOut) < 1e-9);
        QVERIFY(std::fabs(acOut) < 1e-9);
    }

    void testReaBug06PeciAndBug09Vrm132Regressions() {
        // BUG-06: Verify PECI init confirm dialog text + real R84SioPeciTransport regs
        // (EC[1,0x38]=0, Bank 7 0x25 FCS, Bank 7 0x31/0x32 GetTemp).
        auto ec = std::make_shared<MockEc>();
        ec->setRam(0u, 0x38u, 0xAAu); // Bank 0 sentinel must stay untouched
        ec->setRam(1u, 0x38u, 0x01u); // Bank 1 cleared to 0 by stopEcPeci

        MockSio sio;
        sio.hwm[MockSio::k(7u, 0x09u)] = 100u; // TjMax
        sio.hwm[MockSio::k(7u, 0x24u)] = 0x11u; // wrong legacy FCS reg
        sio.hwm[MockSio::k(7u, 0x25u)] = 0x80u; // real FCS reg
        sio.hwm[MockSio::k(7u, 0x2Au)] = 0x40u; // CC Pass
        sio.hwm[MockSio::k(7u, 0x2Bu)] = 0x00u; // wrong legacy temp regs
        sio.hwm[MockSio::k(7u, 0x2Cu)] = 0x00u;
        sio.hwm[MockSio::k(7u, 0x31u)] = 0x80u; // delta -30 C -> 70 C
        sio.hwm[MockSio::k(7u, 0x32u)] = 0xF8u;

        auto smbus = std::make_shared<MockR8SmbusForLegacyVrm>();
        // BUG-09: VRM132 Page 7 regs with 0xF800 high-bit garbage
        smbus->words[MockR8SmbusForLegacyVrm::pk(0x40u, 7u, 0x16u)] = 4000u;
        smbus->words[MockR8SmbusForLegacyVrm::pk(0x40u, 7u, 0x18u)] = static_cast<std::uint16_t>(0xF800u | 200u);
        smbus->words[MockR8SmbusForLegacyVrm::pk(0x40u, 7u, 0x2Cu)] = static_cast<std::uint16_t>(0xF800u | 300u);
        smbus->words[MockR8SmbusForLegacyVrm::pk(0x40u, 7u, 0x1Au)] = static_cast<std::uint16_t>(0xF800u | 48u);
        smbus->words[MockR8SmbusForLegacyVrm::pk(0x40u, 7u, 0x10u)] = static_cast<std::uint16_t>(0xF800u | 384u);
        smbus->words[MockR8SmbusForLegacyVrm::pk(0x40u, 7u, 0x12u)] = static_cast<std::uint16_t>(0xF800u | 64u);
        smbus->words[MockR8SmbusForLegacyVrm::pk(0x40u, 7u, 0x2Eu)] = static_cast<std::uint16_t>(0xF800u | 192u);

        R9PanelLiveContext ctx;
        ctx.transports.ec = ec;
        ctx.transports.ecSmbus = smbus;
        ctx.suppressDialogs = true;

        R9D05BoardEngPanel panel(ctx);
        panel.setSioOverride(&sio);
        QString confirmMsg;
        panel.setConfirmHook([&](const QString &, const QString &body) -> bool {
            confirmMsg = body;
            return true;
        });

        QCOMPARE(panel.onPeciInit(), 0);
        QVERIFY(confirmMsg.contains(QStringLiteral("EC[1,0x38]=0")));
        std::uint8_t b0 = 0u, b1 = 0xFFu;
        QCOMPARE(ec->readEcRamByte(0u, 0x38u, b0), 0);
        QCOMPARE(ec->readEcRamByte(1u, 0x38u, b1), 0);
        QCOMPARE(b0, static_cast<std::uint8_t>(0xAAu));
        QCOMPARE(b1, static_cast<std::uint8_t>(0x00u));

        QCOMPARE(panel.onPeciGetTemp(), 0);
        QVERIFY(panel.exportResultsJson().contains(QStringLiteral("70 C")));

        QCOMPARE(panel.onPeciGetDib(), 0);
        QVERIFY(panel.exportResultsJson().contains(QStringLiteral("FCS=0x80")));

        // BUG-09: live VRM132 telemetry through LiveLegacyVrmAdapter (Page 7 regs + & 0x7FF + 0.25/0.5/0.125)
        auto *modeCombo = panel.findChild<QComboBox *>(QStringLiteral("r9D05LegacyVrmModeCombo"));
        auto *codeSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D05LegacyVrmCodeSpin"));
        QVERIFY(modeCombo && codeSpin);
        modeCombo->setCurrentIndex(1); // SA VRM Telemetry (vrmread_sa)
        codeSpin->setValue(6);         // Vrm132
        QCOMPARE(panel.onLegacyVrmRefresh(), 0);
        const QString json = panel.exportResultsJson();
        QVERIFY(json.contains(QStringLiteral("976.00")));
        QVERIFY(json.contains(QStringLiteral("50.00")));
        QVERIFY(json.contains(QStringLiteral("150.00")));
        QVERIFY(json.contains(QStringLiteral("48.0")));
        QVERIFY(json.contains(QStringLiteral("12000.00")));
        QVERIFY(json.contains(QStringLiteral("8.000")));
        QVERIFY(json.contains(QStringLiteral("96.00")));
    }

    void testAm5PchSmbAndAutoNctSioAmdQuirk() {
        class Am5BoardEngLowLevelBus final : public R8LowLevelBus {
        public:
            TestVirtualClock clk;
            std::atomic<unsigned> totalOps{0u};
            std::atomic<unsigned> intelPchOps{0u};
            std::atomic<unsigned> amdFchOps{0u};
            unsigned sioPort022dWrites = 0u;
            std::uint8_t sioPort022dVal = 0u;
            bool sawSioLdn0bCr30Write = false;
            std::uint8_t sioIdx = 0u;
            std::uint8_t sioLdn = 0u;
            std::uint8_t hwmIdx = 0u;
            std::uint8_t hwmBank = 0u;
            std::uint8_t fchSts = 0u;
            std::uint8_t fchCmd = 0u;
            std::uint8_t fchSlva = 0u;
            std::uint8_t fchD0 = 0u;
            std::map<std::uint16_t, std::uint8_t> fchBytes;

            Am5BoardEngLowLevelBus() {
                fchBytes[(0xA2u << 8u) | 0x02u] = 0x12u;
            }

            int checkpoint() const override { return 0; }
            int ioRead(std::uint16_t port, int, std::uint32_t &out) override {
                totalOps.fetch_add(1u);
                out = 0u;
                if (port >= 0xEFA0u && port <= 0xEFAFu) intelPchOps.fetch_add(1u);
                if (port >= 0x0B00u && port <= 0x0B0Fu) {
                    amdFchOps.fetch_add(1u);
                    const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0B00u);
                    if (off == 0x00u) out = fchSts;
                    else if (off == 0x05u) out = fchD0;
                    return 0;
                }
                if (port == 0x2Fu && sioLdn == 0x0Bu) {
                    if (sioIdx == 0x60u) out = 0x02u;
                    else if (sioIdx == 0x61u) out = 0x90u;
                    else if (sioIdx == 0x62u) out = 0x02u;
                    else if (sioIdx == 0x63u) out = 0x00u;
                } else if (port == 0x0296u) {
                    if (hwmBank == 0u && hwmIdx == 0x4Fu) out = 0xA3u;
                    else if (hwmBank == 4u && hwmIdx == 0x80u) out = 150u;
                }
                return 0;
            }
            int ioWrite(std::uint16_t port, int, std::uint32_t val) override {
                totalOps.fetch_add(1u);
                const std::uint8_t b = static_cast<std::uint8_t>(val & 0xFFu);
                if (port >= 0xEFA0u && port <= 0xEFAFu) intelPchOps.fetch_add(1u);
                if (port == 0x022Du) {
                    ++sioPort022dWrites;
                    sioPort022dVal = b;
                    return 0;
                }
                if (port == 0x2Eu) { sioIdx = b; return 0; }
                if (port == 0x2Fu) {
                    if (sioIdx == 0x07u) sioLdn = b;
                    else if (sioLdn == 0x0Bu && sioIdx == 0x30u && b == 0x03u) sawSioLdn0bCr30Write = true;
                    return 0;
                }
                if (port == 0x0295u) { hwmIdx = b; return 0; }
                if (port == 0x0296u && hwmIdx == 0x4Eu) { hwmBank = b; return 0; }
                if (port >= 0x0B00u && port <= 0x0B0Fu) {
                    amdFchOps.fetch_add(1u);
                    const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0B00u);
                    if (off == 0x00u) fchSts = static_cast<std::uint8_t>(fchSts & ~b);
                    else if (off == 0x03u) fchCmd = b;
                    else if (off == 0x04u) fchSlva = b;
                    else if (off == 0x05u) fchD0 = b;
                    else if (off == 0x02u && (b & 0x40u) != 0u) {
                        const std::uint8_t a = static_cast<std::uint8_t>(fchSlva & 0xFEu);
                        const bool isRead = (fchSlva & 0x01u) != 0u;
                        if (a == 0xA2u || a == 0x92u) {
                            const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(a) << 8u) | fchCmd);
                            if (isRead) fchD0 = fchBytes[k];
                            else fchBytes[k] = fchD0;
                            fchSts = 0x02u;
                        } else {
                            fchSts = 0x04u;
                        }
                    }
                }
                return 0;
            }
            int ecRead(std::uint8_t, std::uint8_t &out) override { totalOps.fetch_add(1u); out = 0u; return 0; }
            int ecWrite(std::uint8_t, std::uint8_t) override { totalOps.fetch_add(1u); return 0; }
            int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
                totalOps.fetch_add(1u);
                out = (phys == R8AmdFchSmbConfig::DefaultPmioBase) ? 0x0B00u : 0u;
                return 0;
            }
            int memWrite(std::uint64_t, int, std::uint64_t) override { totalOps.fetch_add(1u); return 0; }
            int pciRead(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t &out) override {
                totalOps.fetch_add(1u);
                if (b == 0u && d == 0u && f == 0u && off == 0x00u) out = 0x14D81022u;
                else if (b == 0u && d == 0x14u && f == 0u && off == 0x00u) out = 0x790B1022u;
                else out = 0xFFFFFFFFu;
                return 0;
            }
            int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { totalOps.fetch_add(1u); return 0; }
            int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override { totalOps.fetch_add(1u); out = 0u; return 0; }
            int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { totalOps.fetch_add(1u); return 0; }
            CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { totalOps.fetch_add(1u); return CpuIdReply(); }
            R8Clock &clock() override { return clk; }
        };

        auto bus = std::make_shared<Am5BoardEngLowLevelBus>();
        auto ec = std::make_shared<MockEc>();
        R9PanelLiveContext ctx;
        ctx.transports = makeR9LiveTransportBundleFromBus(bus);
        ctx.transports.ec = ec;
        ctx.suppressDialogs = true;

        R9D05BoardEngPanel panel(ctx);
        // STRICT INVARIANT: ZERO hardware I/O in constructor!
        QCOMPARE(bus->totalOps.load(), 0u);

        // 1. pchsmb Auto routes to AMD FCH 0x0B00 with ZERO Intel 0xEFA0 touches!
        QCOMPARE(panel.onPchSmbScan(), 0);
        QCOMPARE(bus->intelPchOps.load(), 0u);
        QVERIFY(bus->amdFchOps.load() > 0u);
        const QString scanJson = panel.exportResultsJson();
        QVERIFY(scanJson.contains(QStringLiteral("amd-fch-smb")));
        QVERIFY(scanJson.contains(QStringLiteral("0xa2")));

        auto *addrEdit = panel.findChild<QLineEdit *>(QStringLiteral("r9D05PchSmbAddrEdit"));
        auto *cmdEdit = panel.findChild<QLineEdit *>(QStringLiteral("r9D05PchSmbCmdEdit"));
        QVERIFY(addrEdit && cmdEdit);
        addrEdit->setText(QStringLiteral("0xA2"));
        cmdEdit->setText(QStringLiteral("0x02"));
        QCOMPARE(panel.onPchSmbRead(), 0);
        QCOMPARE(bus->intelPchOps.load(), 0u);
        QVERIFY(panel.exportResultsJson().contains(QStringLiteral("0x12")));

        // 2. nct-sio Auto enables AMD quirk (1022:14D8) lazily on first live read & emits amd_quirk row!
        auto *quirkCombo = panel.findChild<QComboBox *>(QStringLiteral("r9D05NctSioAmdQuirkCombo"));
        QVERIFY(quirkCombo != nullptr);
        QCOMPARE(quirkCombo->itemText(0), QStringLiteral("AMD Quirk: Auto (1022:14B5/14D8/14E8)"));

        QCOMPARE(bus->sioPort022dWrites, 0u);
        QCOMPARE(panel.onNctSioInitAndPoll(), 0);
        QVERIFY(bus->sawSioLdn0bCr30Write);
        QCOMPARE(bus->sioPort022dWrites, 1u);
        QCOMPARE(bus->sioPort022dVal, static_cast<std::uint8_t>(0x03u));
        const QString pollJsonAuto = panel.exportResultsJson();
        QVERIFY(pollJsonAuto.contains(QStringLiteral("amd_quirk")));
        QVERIFY(pollJsonAuto.contains(QStringLiteral("mode=auto auto_detected=true")));

        // Switching AMD Quirk combo to Force Off suppresses quirk on next init & updates amd_quirk row!
        bus->sawSioLdn0bCr30Write = false;
        bus->sioPort022dWrites = 0u;
        quirkCombo->setCurrentIndex(2); // Force Off
        QCOMPARE(panel.onNctSioInitAndPoll(), 0);
        QVERIFY(!bus->sawSioLdn0bCr30Write);
        QCOMPARE(bus->sioPort022dWrites, 0u);
        const QString pollJsonOff = panel.exportResultsJson();
        QVERIFY(pollJsonOff.contains(QStringLiteral("amd_quirk")));
        QVERIFY(pollJsonOff.contains(QStringLiteral("mode=force_off auto_detected=true")));
    }

    void testAmdHostRefusesIntelOnlyPeciAndFivr() {
        class AmdGuardBus final : public R8LowLevelBus {
        public:
            TestVirtualClock clk;
            std::atomic<unsigned> hwOps{0u};
            std::atomic<unsigned> cpuidOps{0u};

            int checkpoint() const override { return 0; }
            int ioRead(std::uint16_t, int, std::uint32_t &out) override { hwOps.fetch_add(1u); out = 0u; return 0; }
            int ioWrite(std::uint16_t, int, std::uint32_t) override { hwOps.fetch_add(1u); return 0; }
            int ecRead(std::uint8_t, std::uint8_t &out) override { hwOps.fetch_add(1u); out = 0u; return 0; }
            int ecWrite(std::uint8_t, std::uint8_t) override { hwOps.fetch_add(1u); return 0; }
            int memRead(std::uint64_t, int, std::uint64_t &out) override { hwOps.fetch_add(1u); out = 0u; return 0; }
            int memWrite(std::uint64_t, int, std::uint64_t) override { hwOps.fetch_add(1u); return 0; }
            int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override { hwOps.fetch_add(1u); out = 0u; return 0; }
            int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { hwOps.fetch_add(1u); return 0; }
            int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override { hwOps.fetch_add(1u); out = 0u; return 0; }
            int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { hwOps.fetch_add(1u); return 0; }
            CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
                cpuidOps.fetch_add(1u);
                CpuIdReply r;
                if (leaf == 0u) {
                    r.words[0] = 0x10u;
                    r.words[1] = 0x68747541u; // "Auth"
                    r.words[2] = 0x444D4163u; // "cAMD"
                    r.words[3] = 0x69746E65u; // "enti"
                }
                return r;
            }
            R8Clock &clock() override { return clk; }
        };

        auto bus = std::make_shared<AmdGuardBus>();
        auto ec = std::make_shared<MockEc>();
        R9PanelLiveContext ctx;
        ctx.transports = makeR9LiveTransportBundleFromBus(bus);
        ctx.transports.ec = ec;
        ctx.suppressDialogs = true;

        R9D05BoardEngPanel panel(ctx);
        // STRICT INVARIANT: ZERO ctor I/O (including ZERO cpuid calls)!
        QCOMPARE(bus->hwOps.load(), 0u);
        QCOMPARE(bus->cpuidOps.load(), 0u);
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);

        // Cancelled write dialogs remain 0-I/O (even 0 cpuid calls)!
        panel.setConfirmHook([](const QString &, const QString &) -> bool { return false; });
        QCOMPARE(panel.onPeciInit(), -ECANCELED);
        QCOMPARE(panel.onPeciCustomWrite(), -ECANCELED);
        QCOMPARE(panel.onFivrApplyTarget(), -ECANCELED);
        QCOMPARE(bus->hwOps.load(), 0u);
        QCOMPARE(bus->cpuidOps.load(), 0u);
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);

        // Confirmed / live PECI & FIVR actions on AuthenticAMD -> -ENODEV, 0 PECI/SIO/EC ops!
        panel.setConfirmHook([](const QString &, const QString &) -> bool { return true; });
        QCOMPARE(panel.onPeciInit(), -ENODEV);
        QCOMPARE(panel.lastError(), -ENODEV);
        QVERIFY(panel.statusText().contains(QStringLiteral("AuthenticAMD")));
        QCOMPARE(panel.onPeciGetDib(), -ENODEV);
        QCOMPARE(panel.onPeciGetTemp(), -ENODEV);
        QCOMPARE(panel.onPeciCustomRead(), -ENODEV);
        QCOMPARE(panel.onPeciCustomWrite(), -ENODEV);
        QCOMPARE(panel.onPeciScanMsrs(), -ENODEV);

        panel.subTabs()->setCurrentIndex(6); // FIVR tab
        panel.startTelemetryPoll(500);
        QVERIFY(panel.isPollingActive());
        QCOMPARE(panel.onFivrRefresh(), -ENODEV);
        QCOMPARE(panel.lastError(), -ENODEV);
        QVERIFY(!panel.isPollingActive()); // Live poll timer stopped cleanly on -ENODEV!
        QVERIFY(panel.statusText().contains(QStringLiteral("AuthenticAMD")));
        QCOMPARE(panel.onFivrApplyTarget(), -ENODEV);
        QCOMPARE(panel.lastError(), -ENODEV);

        QCOMPARE(bus->hwOps.load(), 0u);
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);
        QVERIFY(bus->cpuidOps.load() >= 8u);
    }

    void testIntelHostRefusesAmdOnlySbRmi() {
        class IntelGuardBus final : public R8LowLevelBus {
        public:
            TestVirtualClock clk;
            std::atomic<unsigned> hwOps{0u};
            std::atomic<unsigned> cpuidOps{0u};

            int checkpoint() const override { return 0; }
            int ioRead(std::uint16_t, int, std::uint32_t &out) override { hwOps.fetch_add(1u); out = 0u; return 0; }
            int ioWrite(std::uint16_t, int, std::uint32_t) override { hwOps.fetch_add(1u); return 0; }
            int ecRead(std::uint8_t, std::uint8_t &out) override { hwOps.fetch_add(1u); out = 0u; return 0; }
            int ecWrite(std::uint8_t, std::uint8_t) override { hwOps.fetch_add(1u); return 0; }
            int memRead(std::uint64_t, int, std::uint64_t &out) override { hwOps.fetch_add(1u); out = 0u; return 0; }
            int memWrite(std::uint64_t, int, std::uint64_t) override { hwOps.fetch_add(1u); return 0; }
            int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override { hwOps.fetch_add(1u); out = 0u; return 0; }
            int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { hwOps.fetch_add(1u); return 0; }
            int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override { hwOps.fetch_add(1u); out = 0u; return 0; }
            int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { hwOps.fetch_add(1u); return 0; }
            CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
                cpuidOps.fetch_add(1u);
                CpuIdReply r;
                if (leaf == 0u) {
                    r.words[0] = 1u;
                    r.words[1] = 0x756E6547u; // "Genu"
                    r.words[2] = 0x6C65746Eu; // "ntel"
                    r.words[3] = 0x49656E69u; // "ineI"
                }
                return r;
            }
            R8Clock &clock() override { return clk; }
        };

        auto bus = std::make_shared<IntelGuardBus>();
        auto ec = std::make_shared<MockEc>();
        R9PanelLiveContext ctx;
        ctx.transports = makeR9LiveTransportBundleFromBus(bus);
        ctx.transports.ec = ec;
        ctx.suppressDialogs = true;

        R9D05BoardEngPanel panel(ctx);
        // STRICT INVARIANT: ZERO ctor I/O (including ZERO cpuid calls)!
        QCOMPARE(bus->hwOps.load(), 0u);
        QCOMPARE(bus->cpuidOps.load(), 0u);
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);

        // Cancelled write dialogs remain 0-I/O (even 0 cpuid calls)!
        panel.setConfirmHook([](const QString &, const QString &) -> bool { return false; });
        QCOMPARE(panel.onSbRmiInit(), -ECANCELED);
        QCOMPARE(panel.onSbRmiToggleTsi(), -ECANCELED);
        QCOMPARE(panel.onSbRmiWriteByte(), -ECANCELED);
        QCOMPARE(panel.onSbRmiSendMailbox(), -ECANCELED);
        QCOMPARE(panel.onSbRmiSendProcessCall(), -ECANCELED);
        QCOMPARE(bus->hwOps.load(), 0u);
        QCOMPARE(bus->cpuidOps.load(), 0u);
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);

        // Confirmed / live SB-RMI actions on GenuineIntel -> -ENODEV, 0 IO/SIO/EC ops!
        panel.setConfirmHook([](const QString &, const QString &) -> bool { return true; });
        QCOMPARE(panel.onSbRmiInit(), -ENODEV);
        QCOMPARE(panel.lastError(), -ENODEV);
        QVERIFY(panel.statusText().contains(QStringLiteral("GenuineIntel")));
        QCOMPARE(panel.onSbRmiToggleTsi(), -ENODEV);
        QCOMPARE(panel.onSbRmiReadByte(), -ENODEV);
        QCOMPARE(panel.onSbRmiWriteByte(), -ENODEV);
        QCOMPARE(panel.onSbRmiSendMailbox(), -ENODEV);
        QCOMPARE(panel.onSbRmiSendProcessCall(), -ENODEV);
        QCOMPARE(panel.onSbRmiScanAddrs(), -ENODEV);

        QCOMPARE(bus->hwOps.load(), 0u);
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);
        QVERIFY(bus->cpuidOps.load() >= 7u);
    }

    void testPeciErrorsFivrSentinelAndEnsureMbSmb() {
        // 1. PECI: GetTemp raw16=0x0000 MUST fail closed (-ENODEV) and NEVER display "PECI Temp = 0 C";
        //    GetDIB SPR Rev 4.1 succeeds with dib_domains/0x41; CC=0x00 customRead fails closed with CC text.
        {
            MockSio sio;
            sio.hwm[MockSio::k(7u, 0x09u)] = 100u;
            sio.hwm[MockSio::k(7u, 0x25u)] = 0x00u;
            sio.hwm[MockSio::k(7u, 0x31u)] = 0x00u;
            sio.hwm[MockSio::k(7u, 0x32u)] = 0x00u;

            R9PanelLiveContext ctx;
            ctx.suppressDialogs = true;
            R9D05BoardEngPanel panel(ctx);
            panel.setSioOverride(&sio);

            QCOMPARE(panel.onPeciGetTemp(), -ENODEV);
            QVERIFY(!panel.statusText().contains(QStringLiteral("PECI Temp = 0 C")));
            QVERIFY(!panel.exportResultsJson().contains(QStringLiteral("PECI Temp = 0 C")));

            sio.hwm[MockSio::k(7u, 0x2Au)] = 0x00u;
            sio.hwm[MockSio::k(7u, 0x2Cu)] = 0x41u;
            QCOMPARE(panel.onPeciGetDib(), 0);
            QVERIFY(panel.exportResultsJson().contains(QStringLiteral("dib_domains")));
            QVERIFY(panel.exportResultsJson().contains(QStringLiteral("0x41")));

            sio.hwm[MockSio::k(7u, 0x2Cu)] = 0x00u;
            QCOMPARE(panel.onPeciGetDib(), -ENODEV);
            QVERIFY(panel.statusText().contains(QStringLiteral("No Response")));

            QCOMPARE(panel.onPeciCustomRead(), -ENODEV);
            QVERIFY(panel.statusText().contains(QStringLiteral("CC=0x00")));
        }

        // 2. FIVR Bank-3 all-0xFF sentinel: refresh & apply return -ENODEV with ZERO EC writes!
        {
            auto ec = std::make_shared<MockEc>();
            const auto &adcs = R84FivrVTargetsController::adcChannelSpecs();
            for (std::size_t i = 0; i < adcs.size(); ++i) {
                ec->setRam(3u, adcs[i].hiReg, 0xFFu);
                ec->setRam(3u, adcs[i].loReg, 0xFFu);
            }
            ec->writeCount = 0u;
            ec->writeLog.clear();

            R9PanelLiveContext ctx;
            ctx.transports.ec = ec;
            ctx.suppressDialogs = true;
            R9D05BoardEngPanel panel(ctx);
            panel.setConfirmHook([](const QString &, const QString &) -> bool { return true; });

            panel.subTabs()->setCurrentIndex(6);
            panel.startTelemetryPoll(500);
            QVERIFY(panel.isPollingActive());
            QCOMPARE(panel.onFivrRefresh(), -ENODEV);
            QVERIFY(!panel.isPollingActive());
            QCOMPARE(ec->writeCount, 0u);
            QVERIFY(panel.statusText().contains(QStringLiteral("0xFFFF")));

            QCOMPARE(panel.onFivrApplyTarget(), -ENODEV);
            QCOMPARE(ec->writeCount, 0u);
        }

        // 3. PCH SMBus ensureMbSmb lazy BAR4 (0x0780) discovery with ZERO ctor I/O and ZERO 0xEFA0 touches!
        {
            class W790PchBar4Bus final : public R8LowLevelBus {
            public:
                TestVirtualClock clk;
                std::atomic<unsigned> totalOps{0u};
                std::atomic<unsigned> efa0Ops{0u};
                std::atomic<unsigned> bar4Ops{0u};
                std::uint8_t sts = 0u;
                std::uint8_t slva = 0u;
                std::uint8_t cmd = 0u;
                std::uint8_t d0 = 0u;

                int checkpoint() const override { return 0; }
                int ioRead(std::uint16_t port, int, std::uint32_t &out) override {
                    totalOps.fetch_add(1u);
                    out = 0u;
                    if (port >= 0xEFA0u && port <= 0xEFAFu) efa0Ops.fetch_add(1u);
                    if (port >= 0x0780u && port <= 0x078Fu) {
                        bar4Ops.fetch_add(1u);
                        const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0780u);
                        if (off == 0x00u) out = sts;
                        else if (off == 0x05u) out = d0;
                    }
                    return 0;
                }
                int ioWrite(std::uint16_t port, int, std::uint32_t val) override {
                    totalOps.fetch_add(1u);
                    const std::uint8_t b = static_cast<std::uint8_t>(val & 0xFFu);
                    if (port >= 0xEFA0u && port <= 0xEFAFu) efa0Ops.fetch_add(1u);
                    if (port >= 0x0780u && port <= 0x078Fu) {
                        bar4Ops.fetch_add(1u);
                        const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0780u);
                        if (off == 0x00u) sts = 0u;
                        else if (off == 0x03u) cmd = b;
                        else if (off == 0x04u) slva = b;
                        else if (off == 0x05u) d0 = b;
                        else if (off == 0x02u && (b & 0x40u) != 0u) {
                            const std::uint8_t a = static_cast<std::uint8_t>(slva & 0xFEu);
                            sts = (a == 0x88u) ? 0x02u : 0x04u;
                            if (a == 0x88u) d0 = 0x5Au;
                        }
                    }
                    return 0;
                }
                int ecRead(std::uint8_t, std::uint8_t &out) override { totalOps.fetch_add(1u); out = 0u; return 0; }
                int ecWrite(std::uint8_t, std::uint8_t) override { totalOps.fetch_add(1u); return 0; }
                int memRead(std::uint64_t, int, std::uint64_t &out) override { totalOps.fetch_add(1u); out = 0u; return 0; }
                int memWrite(std::uint64_t, int, std::uint64_t) override { totalOps.fetch_add(1u); return 0; }
                int pciRead(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t &out) override {
                    totalOps.fetch_add(1u);
                    out = 0u;
                    if (b == 0u && d == 0u && f == 0u && off == 0x00u) out = 0x09A08086u;
                    else if (b == 0u && d == 0x1Fu && f == 4u) {
                        if (off == 0x00u) out = 0x7AA38086u;
                        else if (off == 0x04u) out = 0x0003u;
                        else if (off == 0x08u) out = 0x0C050011u;
                        else if (off == 0x20u) out = 0x00000781u;
                    }
                    return 0;
                }
                int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { totalOps.fetch_add(1u); return 0; }
                int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override { totalOps.fetch_add(1u); out = 0u; return 0; }
                int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { totalOps.fetch_add(1u); return 0; }
                CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { totalOps.fetch_add(1u); return CpuIdReply(); }
                R8Clock &clock() override { return clk; }
            };

            auto bus = std::make_shared<W790PchBar4Bus>();
            R9PanelLiveContext ctx;
            ctx.transports = makeR9LiveTransportBundleFromBus(bus);
            ctx.suppressDialogs = true;

            R9D05BoardEngPanel panel(ctx);
            QCOMPARE(bus->totalOps.load(), 0u); // ZERO ctor I/O!
            QCOMPARE(panel.onPchSmbScan(), 0);
            QCOMPARE(bus->efa0Ops.load(), 0u);
            QVERIFY(bus->bar4Ops.load() > 0u);
            QVERIFY(panel.exportResultsJson().contains(QStringLiteral("0x88")));
        }
    }
};

QTEST_MAIN(R9D05GuiTest)
#include "r9_d05_gui_test.moc"
