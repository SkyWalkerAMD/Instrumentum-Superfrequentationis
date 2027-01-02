// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s02b_board_eng.h"
#include "board_panel.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#include <atomic>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;

namespace {

int gTestsPassed = 0;

bool nearEq(double a, double b, double eps = 1e-4) {
    return std::fabs(a - b) <= eps;
}

// ============================================================================
// Deterministic Virtual Clock & Mock Hardware Doubles (Zero Wall-Clock Sleep)
// ============================================================================

class MockClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        if (cancelAtCall_ > 0 && delayCalls_ >= cancelAtCall_) return -ECANCELED;
        ++delayCalls_;
        now_ += us;
        return 0;
    }
    std::uint64_t now_ = 0u;
    unsigned delayCalls_ = 0u;
    unsigned cancelAtCall_ = 0u;
};

class MockLowLevelBus final : public R8LowLevelBus {
public:
    int checkpoint() const override { return checkpointRc_; }
    int ioRead(std::uint16_t port, int, std::uint32_t &out) override {
        ioReadLog.push_back(port);
        auto qIt = ioReadQueue.find(port);
        if (qIt != ioReadQueue.end() && !qIt->second.empty()) {
            out = qIt->second.front();
            if (qIt->second.size() > 1u) qIt->second.erase(qIt->second.begin());
            return 0;
        }
        auto it = ioRegs.find(port);
        out = (it != ioRegs.end()) ? it->second : 0u;
        return 0;
    }
    int ioWrite(std::uint16_t port, int, std::uint32_t value) override {
        ioWriteLog.push_back(std::make_pair(port, value));
        ioRegs[port] = value;
        if (onIoWrite) onIoWrite(port, value);
        return 0;
    }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0u; return -ENOTSUP; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return -ENOTSUP; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0u; return -ENOTSUP; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return -ENOTSUP; }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        out = 0u; return -ENOTSUP;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override {
        return -ENOTSUP;
    }
    int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override { out = 0u; return -ENOTSUP; }
    int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { return -ENOTSUP; }
    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) override {
        if (onCpuid) return onCpuid(cpu, leaf, subleaf);
        CpuIdReply r; r.error = -ENOTSUP; return r;
    }
    R8Clock &clock() override { return clock_; }

    MockClock clock_;
    int checkpointRc_ = 0;
    std::map<std::uint16_t, std::uint32_t> ioRegs;
    std::map<std::uint16_t, std::vector<std::uint32_t>> ioReadQueue;
    std::vector<std::uint16_t> ioReadLog;
    std::vector<std::pair<std::uint16_t, std::uint32_t>> ioWriteLog;
    std::function<void(std::uint16_t, std::uint32_t)> onIoWrite;
    std::function<CpuIdReply(unsigned, std::uint32_t, std::uint32_t)> onCpuid;
};

class MockEcTransport final : public R8EcTransport {
public:
    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | offset);
        if (bank == 1u && (offset == 0x28u || offset == 0x29u || offset == 0x2Cu || offset == 0x2Du)) {
            const std::uint8_t dom = ram[static_cast<std::uint16_t>((1u << 8u) | 0x37u)];
            const std::uint32_t dkey = (static_cast<std::uint32_t>(dom) << 16u) | key;
            auto dit = domainRam.find(dkey);
            out = (dit != domainRam.end()) ? dit->second : 0u;
            return 0;
        }
        auto it = ram.find(key);
        out = (it != ram.end()) ? it->second : 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | offset);
        writeLog.push_back(std::make_pair(key, value));
        ram[key] = value;
        if (bank == 1u && (offset == 0x28u || offset == 0x29u || offset == 0x2Cu || offset == 0x2Du)) {
            const std::uint8_t dom = ram[static_cast<std::uint16_t>((1u << 8u) | 0x37u)];
            const std::uint32_t dkey = (static_cast<std::uint32_t>(dom) << 16u) | key;
            domainRam[dkey] = value;
        }
        return 0;
    }
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        std::uint8_t lo = 0u, hi = 0u;
        (void)readEcRamByte(bank, offset, lo);
        (void)readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), hi);
        out = static_cast<std::uint16_t>(lo | (static_cast<unsigned>(hi) << 8u));
        return 0;
    }
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        (void)writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xFFu));
        return writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u),
                              static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
    }
    int stopEc() override { ++stopCount; return 0; }
    int startEc() override { ++startCount; return 0; }
    int readEcI2c(std::uint8_t addr, std::uint8_t reg, std::uint8_t *buf, std::size_t len) override {
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | reg);
        const auto it = i2cRegs.find(key);
        for (std::size_t i = 0; i < len; ++i) {
            buf[i] = (it != i2cRegs.end() && i < it->second.size()) ? it->second[i] : 0u;
        }
        return 0;
    }
    int writeEcI2c(std::uint8_t addr, std::uint8_t reg, const std::uint8_t *buf, std::size_t len) override {
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | reg);
        i2cRegs[key].assign(buf, buf + len);
        i2cWriteLog.push_back(std::make_pair(key, i2cRegs[key]));
        return 0;
    }

    std::map<std::uint16_t, std::uint8_t> ram;
    std::map<std::uint32_t, std::uint8_t> domainRam;
    std::vector<std::pair<std::uint16_t, std::uint8_t>> writeLog;
    std::map<std::uint16_t, std::vector<std::uint8_t>> i2cRegs;
    std::vector<std::pair<std::uint16_t, std::vector<std::uint8_t>>> i2cWriteLog;
    unsigned stopCount = 0u;
    unsigned startCount = 0u;
};

class MockEcSmbus final : public IR84EcSmbusTransport {
public:
    std::uint8_t currentPage(std::uint8_t addr) const {
        auto it = pages.find(addr);
        return (it != pages.end()) ? it->second : 0u;
    }
    std::uint32_t pagedKey(std::uint8_t addr, std::uint8_t cmd) const {
        return (static_cast<std::uint32_t>(addr) << 16u) |
               (static_cast<std::uint32_t>(currentPage(addr)) << 8u) | cmd;
    }
    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out) override {
        if (forceErr) return forceErr;
        out = bytes[pagedKey(addr, cmd)];
        return 0;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val) override {
        if (forceErr) return forceErr;
        if (cmd == 0x00u) pages[addr] = val;
        bytes[pagedKey(addr, cmd)] = val;
        return 0;
    }
    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out) override {
        if (forceErr) return forceErr;
        out = words[pagedKey(addr, cmd)];
        return 0;
    }
    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val) override {
        if (forceErr) return forceErr;
        const std::uint32_t k = pagedKey(addr, cmd);
        words[k] = val;
        wordWriteLog.push_back(std::make_pair(k, val));
        return 0;
    }
    int readBlock(std::uint8_t, std::uint8_t, std::uint8_t count, std::vector<std::uint8_t> &out) override {
        if (forceErr) return forceErr;
        lastBlockCount = count;
        out.assign(count, 0x5Au);
        return 0;
    }
    int writeBlock(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &data, std::uint8_t count) override {
        if (forceErr) return forceErr;
        lastBlockCount = count;
        lastWrittenBlock.assign(data.begin(), data.begin() + std::min<std::size_t>(count, data.size()));
        return 0;
    }
    int readBlockProcess(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &, std::uint8_t count,
                         std::vector<std::uint8_t> &rxOut) override {
        if (forceErr) return forceErr;
        lastBlockCount = count;
        rxOut.assign(count, 0xA5u);
        return 0;
    }
    int writeBlockProcess(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &, std::uint8_t count,
                          std::vector<std::uint8_t> &rxOut) override {
        if (forceErr) return forceErr;
        lastBlockCount = count;
        rxOut.assign(count, 0x3Cu);
        return 0;
    }
    int processCallRead(std::uint8_t, std::uint8_t, std::uint16_t writeVal, std::uint16_t &readOut) override {
        if (forceErr) return forceErr;
        lastProcessVal = writeVal;
        readOut = static_cast<std::uint16_t>(writeVal ^ 0xFFFFu);
        return 0;
    }
    int processCallWrite(std::uint8_t, std::uint8_t, std::uint16_t writeVal, std::uint16_t &readOut) override {
        if (forceErr) return forceErr;
        lastProcessVal = writeVal;
        readOut = static_cast<std::uint16_t>(writeVal + 1u);
        return 0;
    }
    int quickRead(std::uint8_t addr) override {
        return std::find(presentAddrs.begin(), presentAddrs.end(), addr) != presentAddrs.end() ? 0 : -ENXIO;
    }
    int quickWrite(std::uint8_t addr) override { return quickRead(addr); }
    int receiveByte(std::uint8_t, std::uint8_t, std::uint8_t &out) override {
        if (forceErr) return forceErr;
        out = 0x77u;
        return 0;
    }
    int sendByte(std::uint8_t, std::uint8_t cmd) override {
        if (forceErr) return forceErr;
        lastSendCmd = cmd;
        return 0;
    }

    int forceErr = 0;
    std::map<std::uint8_t, std::uint8_t> pages;
    std::map<std::uint32_t, std::uint8_t> bytes;
    std::map<std::uint32_t, std::uint16_t> words;
    std::vector<std::pair<std::uint32_t, std::uint16_t>> wordWriteLog;
    std::vector<std::uint8_t> presentAddrs;
    std::uint8_t lastBlockCount = 0u;
    std::vector<std::uint8_t> lastWrittenBlock;
    std::uint16_t lastProcessVal = 0u;
    std::uint8_t lastSendCmd = 0u;
};

class MockPchSmbus final : public IR84PchSmbusTransport {
public:
    int scanValidAddresses(std::vector<std::uint8_t> &addrsOut) override {
        addrsOut = validAddrs;
        return 0;
    }
    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out) override {
        if (forceErr) return forceErr;
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | cmd);
        out = bytes[key];
        return 0;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val) override {
        if (forceErr) return forceErr;
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | cmd);
        bytes[key] = val;
        return 0;
    }
    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override {
        if (forceErr) return forceErr;
        out = 0x1234u;
        return 0;
    }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t val) override {
        if (forceErr) return forceErr;
        lastWord = val;
        return 0;
    }
    int readBlock(std::uint8_t, std::uint8_t, std::uint8_t count, std::vector<std::uint8_t> &out) override {
        if (forceErr) return forceErr;
        lastBlockCount = count;
        out.assign(count, 0x33u);
        return 0;
    }
    int writeBlock(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &, std::uint8_t count) override {
        if (forceErr) return forceErr;
        lastBlockCount = count;
        return 0;
    }
    int readBlockProcess(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &, std::uint8_t count,
                         std::vector<std::uint8_t> &rxOut) override {
        if (forceErr) return forceErr;
        lastBlockCount = count;
        rxOut.assign(count, 0x44u);
        return 0;
    }
    int writeBlockProcess(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &, std::uint8_t count,
                          std::vector<std::uint8_t> &rxOut) override {
        if (forceErr) return forceErr;
        lastBlockCount = count;
        rxOut.assign(count, 0x55u);
        return 0;
    }
    int processCallRead(std::uint8_t, std::uint8_t, std::uint16_t writeVal, std::uint16_t &readOut) override {
        if (forceErr) return forceErr;
        lastProcessWriteVal = writeVal;
        readOut = static_cast<std::uint16_t>(writeVal + 0x10u);
        return 0;
    }
    int processCallWrite(std::uint8_t, std::uint8_t, std::uint16_t writeVal, std::uint16_t &readOut) override {
        if (forceErr) return forceErr;
        lastProcessWriteVal = writeVal;
        readOut = writeVal;
        return 0;
    }
    int quickRead(std::uint8_t) override { ++quickCalls; return forceErr; }
    int quickWrite(std::uint8_t) override { ++quickCalls; return forceErr; }
    int receiveByte(std::uint8_t, std::uint8_t &out) override {
        ++receiveCalls;
        out = 0x99u;
        return forceErr;
    }
    int sendByte(std::uint8_t, std::uint8_t) override { return forceErr; }
    int i2cRead(std::uint8_t, std::uint8_t, std::uint16_t len, std::vector<std::uint8_t> &out) override {
        ++i2cReadCalls;
        lastI2cLen = len;
        out.assign(len, 0xABu);
        return forceErr;
    }

    int forceErr = 0;
    std::vector<std::uint8_t> validAddrs;
    std::map<std::uint16_t, std::uint8_t> bytes;
    std::uint16_t lastWord = 0u;
    std::uint8_t lastBlockCount = 0u;
    std::uint16_t lastProcessWriteVal = 0u;
    unsigned quickCalls = 0u;
    unsigned receiveCalls = 0u;
    unsigned i2cReadCalls = 0u;
    std::uint16_t lastI2cLen = 0u;
};

class MockSioTransport final : public IR84SioTransport {
public:
    int readConfigReg(std::uint8_t ldn, std::uint8_t reg, std::uint8_t &out) override {
        out = cfg[static_cast<std::uint16_t>((static_cast<unsigned>(ldn) << 8u) | reg)];
        return 0;
    }
    int writeConfigReg(std::uint8_t ldn, std::uint8_t reg, std::uint8_t val) override {
        cfg[static_cast<std::uint16_t>((static_cast<unsigned>(ldn) << 8u) | reg)] = val;
        return 0;
    }
    int readHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t &out) override {
        const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | reg);
        hwmReadLog.push_back(k);
        if (onHwmRead) onHwmRead(bank, reg);
        out = hwm[k];
        return 0;
    }
    int writeHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t val) override {
        const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | reg);
        hwmWriteLog.push_back(std::make_pair(k, val));
        hwm[k] = val;
        if (onHwmWrite) onHwmWrite(bank, reg, val);
        return 0;
    }
    std::uint16_t smbBase() const override { return smbBaseVal; }
    int readSioSmbCfg(std::uint8_t offset, std::uint8_t &out) override {
        out = smbCfg[offset];
        return 0;
    }
    int writeSioSmbCfg(std::uint8_t offset, std::uint8_t val) override {
        smbCfg[offset] = val;
        return 0;
    }
    int readSioSmbByte(std::uint8_t, std::uint8_t reg, std::uint8_t &out) override {
        if (forceSmbErr) return forceSmbErr;
        out = smbBytes[reg];
        return 0;
    }
    int writeSioSmbByte(std::uint8_t, std::uint8_t reg, std::uint8_t val) override {
        if (forceSmbErr) return forceSmbErr;
        smbBytes[reg] = val;
        return 0;
    }
    int readSioSmbWord(std::uint8_t, std::uint8_t reg, std::uint16_t &out) override {
        if (forceSmbErr) return forceSmbErr;
        out = smbWords[reg];
        return 0;
    }
    int writeSioSmbWord(std::uint8_t, std::uint8_t reg, std::uint16_t val) override {
        ++wordWriteCalls;
        if (forceSmbErr) return forceSmbErr;
        smbWords[reg] = val;
        return 0;
    }
    int readSioSmbBlock4(std::uint8_t, std::uint8_t, std::uint32_t &out) override {
        if (forceSmbErr) return forceSmbErr;
        out = 0x11223344u;
        return 0;
    }
    int scanSioSmbAddresses(std::vector<std::uint8_t> &addrsOut) override {
        addrsOut = {0x44u, 0x50u};
        return 0;
    }

    std::uint16_t smbBaseVal = 0x0B00u;
    int forceSmbErr = 0;
    unsigned wordWriteCalls = 0u;
    std::map<std::uint16_t, std::uint8_t> cfg;
    std::map<std::uint16_t, std::uint8_t> hwm;
    std::vector<std::uint16_t> hwmReadLog;
    std::vector<std::pair<std::uint16_t, std::uint8_t>> hwmWriteLog;
    std::function<void(std::uint8_t, std::uint8_t)> onHwmRead;
    std::function<void(std::uint8_t, std::uint8_t, std::uint8_t)> onHwmWrite;
    std::map<std::uint8_t, std::uint8_t> smbCfg;
    std::map<std::uint8_t, std::uint8_t> smbBytes;
    std::map<std::uint8_t, std::uint16_t> smbWords;
};

class CountingPeciTransport final : public IR84PeciTransport {
public:
    int stopEcPeci() override { ++stopEcCalls; return 0; }
    int enableVirtualTemp() override { ++enableVTempCalls; return 0; }
    R84PeciReply customRead(std::uint8_t addr, std::uint8_t cmd,
                            const std::vector<std::uint8_t> &wrData,
                            std::uint8_t) override {
        ++readCalls;
        R84PeciReply r;
        if (cmd == 0xB1u && wrData.size() >= 4u) {
            const std::uint16_t msr = static_cast<std::uint16_t>(wrData[2] | (static_cast<unsigned>(wrData[3]) << 8u));
            r.completionCode = (msr == 0x00A2u || msr == 0x00A5u) ? 0x40u : 0x90u;
        } else {
            r.completionCode = (addr == 0x30u && (cmd == 0xA1u || cmd == 0xF7u)) ? 0x40u : 0x90u;
        }
        r.eax = 0x11223344u;
        r.edx = 0x55667788u;
        return r;
    }
    R84PeciReply customWrite(std::uint8_t, std::uint8_t, const std::vector<std::uint8_t> &) override {
        ++writeCalls;
        R84PeciReply r;
        r.completionCode = 0x40u;
        return r;
    }
    R84PeciReply getDib(std::uint8_t addr) override {
        ++dibCalls;
        R84PeciReply r;
        if (addr == 0x30u) {
            r.completionCode = 0x40u;
            r.eax = 0x00000102u;
        } else {
            r.completionCode = 0x80u;
        }
        return r;
    }
    int getTempC(std::uint8_t, int &tempC) override {
        ++tempCalls;
        tempC = 68;
        return 0;
    }
    int readFcsStatus(std::uint8_t &fcsOut) override {
        fcsOut = 0x80u;
        return 0;
    }

    unsigned stopEcCalls = 0u;
    unsigned enableVTempCalls = 0u;
    unsigned readCalls = 0u;
    unsigned writeCalls = 0u;
    unsigned dibCalls = 0u;
    unsigned tempCalls = 0u;
};

class MockSbRmiTransport final : public IR84SbRmiTransport {
public:
    int toggleTsiAgents(std::uint8_t mask) override { lastTsiMask = mask; return 0; }
    int readRegByte(std::uint8_t, std::uint8_t reg, std::uint8_t &out) override {
        out = regs[reg];
        return 0;
    }
    int writeRegByte(std::uint8_t, std::uint8_t reg, std::uint8_t val) override {
        regs[reg] = val;
        return 0;
    }
    R84SbRmiReply mailboxCmd(std::uint8_t, std::uint8_t cmd,
                             const std::array<std::uint8_t, 4> &,
                             R84S02bMode mode) override {
        R84SbRmiReply r;
        r.attempts = 1u;
        if (mode == R84S02bMode::FaithfulElfReplay) {
            r.error = -EIO;
            r.statusText = "CMD Aborted";
            r.legacyInvertedAlTriggered = true;
            return r;
        }
        if (cmd == 0x31u || cmd == 0x34u) {
            r.statusCode = 0x00u;
            r.statusText = "Success";
            r.payload = {1u, 2u, 3u, 4u};
        } else {
            r.error = -EIO;
            r.statusCode = 0x41u;
            r.statusText = "Unknown CMD";
        }
        return r;
    }
    R84SbRmiReply processCall(std::uint8_t, std::uint8_t cmd,
                              const std::vector<std::uint8_t> &wrData) override {
        R84SbRmiReply r;
        r.attempts = 1u;
        if (cmd == 0x73u && wrData.size() == 7u && !wrData.empty() && wrData[0] == 0xAAu) {
            // D05-03: raw[0] is status, raw[1..8] are Rd Data1..Rd Data8.
            r.statusCode = 0x00u;
            r.payload = {0x00u, 0x22u, 0x10u, 0x80u, 0x14u, 0u, 0u, 0u, 0u};
        } else {
            r.statusCode = 0x00u;
            r.payload = {0x00u, 0x11u, 0x22u, 0x33u, 0x44u, 0u, 0u, 0u, 0u};
        }
        return r;
    }
    int scanValidAddresses(std::vector<std::uint8_t> &addrsOut) override {
        addrsOut = {0x78u};
        return 0;
    }
    std::uint8_t lastTsiMask = 0u;
    std::map<std::uint8_t, std::uint8_t> regs;
};

class MockUsbOsc final : public IR84UsbOscTransport {
public:
    int probeComPort(int &portOut) override {
        if (!present) {
            portOut = 0xFF;
            return -ENODEV;
        }
        portOut = portNumber;
        return 0;
    }
    int openPort(int port) override {
        openedPort = port;
        return 0;
    }
    int setSampleRate(double rate, std::uint32_t *prescalerOut) override {
        lastRate = rate;
        if (prescalerOut) *prescalerOut = R84UsbOscController::prescalerForSampleRate(rate);
        return 0;
    }
    int readChannel1Mv(std::size_t count, std::vector<int> &samplesMv) override {
        samplesMv.clear();
        for (std::size_t i = 0; i < count && i < scriptedSamples.size(); ++i) {
            samplesMv.push_back(scriptedSamples[i]);
        }
        return 0;
    }
    int closePort() override { ++closeCalls; return 0; }

    bool present = false;
    int portNumber = 5;
    int openedPort = -1;
    double lastRate = 0.0;
    unsigned closeCalls = 0u;
    std::vector<int> scriptedSamples;
};

class MockLegacyVrm final : public IR84LegacyVrmBackend {
public:
    int checkVrmCode() const override { return code; }
    R84LegacyVrmType detectType() const override { return type; }
    int readStatusTable(std::vector<std::pair<std::string, std::uint32_t>> &out) override {
        ++readCalls;
        out = table;
        return 0;
    }
    int writeStatusEntry(std::size_t index, std::uint32_t value) override {
        if (index >= table.size()) return -EINVAL;
        table[index].second = value;
        ++writeCalls;
        return 0;
    }
    int readSaTelemetry(R84VrmTelemetry &out) override {
        out = telemetry;
        return 0;
    }
    int mps2971SetLoadline(int) override { return -ENOTSUP; }
    int mps2971SetVcoreMv(int) override { return -ENOTSUP; }
    int mps2971DisableOcp() override { return -ENOTSUP; }
    int mps2971DisableOtp() override { return -ENOTSUP; }

    int code = 1;
    R84LegacyVrmType type = R84LegacyVrmType::Vrm1405;
    std::vector<std::pair<std::string, std::uint32_t>> table;
    R84VrmTelemetry telemetry;
    unsigned readCalls = 0u;
    unsigned writeCalls = 0u;
};

class MockFlashDevice final : public IR84VirtualFlashDevice {
public:
    explicit MockFlashDevice(bool offlineMock)
        : offline_(offlineMock), storage_(kEcFlashSizeBytes, 0xFFu) {}

    bool isOfflineMockDevice() const override { return offline_; }
    int readCurrentVersion(std::string &verOut, std::uint8_t &brdOut) override {
        verOut = "0102";
        brdOut = 0x1Au;
        return 0;
    }
    int readImage128k(std::vector<std::uint8_t> &out) override {
        ++readCalls;
        out = storage_;
        if (corruptReadback && !out.empty()) out[0] ^= 0xFFu;
        return 0;
    }
    int eraseAndProgram128k(const std::vector<std::uint8_t> &image,
                            const std::string &, int, bool) override {
        ++eraseProgramCalls;
        if (!offline_) return -EPERM;
        if (image.size() != kEcFlashSizeBytes) return -EINVAL;
        storage_ = image;
        return 0;
    }

    bool offline_;
    bool corruptReadback = false;
    std::vector<std::uint8_t> storage_;
    unsigned readCalls = 0u;
    unsigned eraseProgramCalls = 0u;
};

class MockGetAcLlPlatform final : public IR84GetAcLlPlatform {
public:
    bool isAmdCpu() const override { return amd; }
    unsigned logicalCpuCount() const override { return cpus; }
    int checkVrmCode() const override { return vrmCode; }
    int readVrmLoadlineCode(int &llCodeOut) override { llCodeOut = vrmLlCode; return 0; }
    int readMsr1AD(std::array<std::uint8_t, 8> &origOut) override {
        origOut = msr1ad;
        return 0;
    }
    int writeMsr1AD(const std::array<std::uint8_t, 8> &ratios) override {
        msrWrites.push_back(ratios);
        msr1ad = ratios;
        return 0;
    }
    int isVrmManualMode(bool &manualOut) override { manualOut = manualMode; return 0; }
    int readVrmVcoreMv(int &mvOut) override { mvOut = manualVcoreMv; return 0; }
    int writeVrmVcoreMv(int mv) override {
        writtenVcoreMv = mv;
        ++vcoreWriteCalls;
        return 0;
    }
    int setVrmOffsetMode() override {
        ++offsetModeCalls;
        return 0;
    }
    int readVrmCurrentA(double &ampsOut) override { ampsOut = idleI; return 0; }
    int readSioVcoreRawMv(int &rawMvOut) override { rawMvOut = idleSioRawMv; return 0; }
    int runTransientBurst(unsigned workerThreads, unsigned pulseCount,
                          std::vector<int> &oscVminsMvOut,
                          std::vector<int> &sioVcoresRawMvOut,
                          std::vector<double> &vrmCurrentsAOut) override {
        lastWorkers = workerThreads;
        lastPulses = pulseCount;
        oscVminsMvOut = burstOscVmins;
        sioVcoresRawMvOut = burstSioRawV;
        vrmCurrentsAOut = burstCurrents;
        return 0;
    }

    bool amd = false;
    unsigned cpus = 16u;
    int vrmCode = 5;
    int vrmLlCode = 4; // CSWTCH.1093[2] = 0.97 mOhm
    std::array<std::uint8_t, 8> msr1ad = {{55u, 55u, 54u, 53u, 52u, 51u, 50u, 48u}};
    std::vector<std::array<std::uint8_t, 8>> msrWrites;
    bool manualMode = false;
    int manualVcoreMv = 1350;
    int writtenVcoreMv = 0;
    unsigned vcoreWriteCalls = 0u;
    unsigned offsetModeCalls = 0u;
    double idleI = 20.0;
    int idleSioRawMv = 1200; // * 1.11 = 1332 mV
    unsigned lastWorkers = 0u;
    unsigned lastPulses = 0u;
    std::vector<int> burstOscVmins = {1200, 1150, 1180};
    std::vector<int> burstSioRawV = {1120, 1100, 1110};
    std::vector<double> burstCurrents = {80.0, 100.0, 95.0};
};

// ============================================================================
// Unit & Hazard Verification Tests
// ============================================================================

void testRegistryAndAll20Actions() {
    // Compile-time verification matching gui/core/board_panel.cpp::findR8PanelAction signature.
    PanelActionTable (*registryFn)() = &r84S02bActions;
    const PanelActionTable table = registryFn();
    assert(table.entries != nullptr);
    assert(table.count == 20u);

    static const char *const kNames[20] = {
        "s02b-bios-cap", "s02b-clkgen", "s02b-ecsmbus", "s02b-ezvalues",
        "s02b-filter-stub", "s02b-fivr-vtargets", "s02b-flashec-mock", "s02b-get-ac-ll",
        "s02b-usb-osc", "s02b-mps2971", "s02b-nct-sio", "s02b-osc-clamp",
        "s02b-pch-smbus", "s02b-peci", "s02b-rawvrm-sa", "s02b-ir3520-pch",
        "s02b-sbrmi", "s02b-slipstream-ec", "s02b-vrmread-sa", "s02b-zenith-soc-vrm"
    };

    for (std::size_t i = 0; i < 20u; ++i) {
        const PanelAction *act = findPanelActionInTable(table, "global", kNames[i]);
        assert(act != nullptr);
        assert(act->decode != nullptr);

        // Execute every decode callback with an empty JSON object "{}" to verify zero crashes.
        const capture_json::Json inputs = capture_json::Parser("{}").parse();
        BoardPanelResult res;
        res.board = "global";
        res.action = kNames[i];
        act->decode(inputs, res, nullptr);
        assert(res.error == 0);
        assert(!res.panel.empty());
        assert(!res.fields.empty());
    }

    // Critical read-only enforcement checks (H01, H02, H13).
    assert(!findPanelActionInTable(table, "global", "s02b-flashec-mock")->editable);
    assert(!findPanelActionInTable(table, "global", "s02b-slipstream-ec")->editable);
    assert(!findPanelActionInTable(table, "global", "s02b-ir3520-pch")->editable);
    assert(!findPanelActionInTable(table, "global", "s02b-ezvalues")->editable);
    assert(!findPanelActionInTable(table, "global", "s02b-filter-stub")->editable);
    assert(!findPanelActionInTable(table, "global", "s02b-get-ac-ll")->editable);
    assert(!findPanelActionInTable(table, "global", "s02b-usb-osc")->editable);
    assert(!findPanelActionInTable(table, "global", "s02b-vrmread-sa")->editable);

    // Live hardware flag in s02b-flashec-mock decode MUST return -EPERM.
    {
        const PanelAction *act = findPanelActionInTable(table, "global", "s02b-flashec-mock");
        const capture_json::Json liveInputs = capture_json::Parser("{\"live_hardware\":true}").parse();
        BoardPanelResult res;
        res.board = "global";
        res.action = "s02b-flashec-mock";
        act->decode(liveInputs, res, nullptr);
        assert(res.error == -EPERM);
    }

    // Read-only decode callbacks MUST throw std::invalid_argument on non-empty edits.
    {
        const PanelAction *act = findPanelActionInTable(table, "global", "s02b-ir3520-pch");
        const capture_json::Json inputs = capture_json::Parser("{}").parse();
        BoardPanelResult res;
        std::map<std::string, std::string> edits;
        edits["write"] = "1";
        bool threw = false;
        try {
            act->decode(inputs, res, &edits);
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        assert(threw);
    }

    // Defect #3 regression: strict edit parsing rejects malformed/partial/negative strings
    // and accepts valid edits cleanly (no unchecked std::atoi/std::atof).
    {
        auto assertEditRejected = [&](const char *actionName, const char *jsonText,
                                      const char *key, const char *badVal) {
            const PanelAction *act = findPanelActionInTable(table, "global", actionName);
            assert(act != nullptr);
            const capture_json::Json inputs = capture_json::Parser(jsonText).parse();
            BoardPanelResult res;
            std::map<std::string, std::string> edits;
            edits[key] = badVal;
            bool threw = false;
            try {
                act->decode(inputs, res, &edits);
            } catch (const std::invalid_argument &) {
                threw = true;
            }
            assert(threw);
        };

        assertEditRejected("s02b-clkgen", "{}", "div", "abc");
        assertEditRejected("s02b-clkgen", "{}", "div", "10xyz");
        assertEditRejected("s02b-clkgen", "{}", "div", "0");
        assertEditRejected("s02b-clkgen", "{\"is_adl\":true}", "div", "100abc");
        assertEditRejected("s02b-ecsmbus", "{}", "byte_count", "-1");
        assertEditRejected("s02b-fivr-vtargets", "{}", "target_mv", "bad");
        assertEditRejected("s02b-mps2971", "{}", "lineEdit", "0");
        assertEditRejected("s02b-mps2971", "{}", "lineEdit", "9");
        assertEditRejected("s02b-nct-sio", "{}", "smb_word", "-1");
        assertEditRejected("s02b-nct-sio", "{}", "smb_word", "70000");
        assertEditRejected("s02b-osc-clamp", "{}", "ceil_high_mv", "1200mv");
        assertEditRejected("s02b-pch-smbus", "{}", "byte_count", "8px");
        assertEditRejected("s02b-peci", "{}", "host_id", "-5");
        assertEditRejected("s02b-rawvrm-sa", "{}", "page", "-1");
        assertEditRejected("s02b-sbrmi", "{}", "mailbox_preset", "8");
        assertEditRejected("s02b-zenith-soc-vrm", "{}", "value", "-1");

        // Also verify decodeS02bGetAcLl rejects huge max_i (> INT_MAX) prior to int cast.
        const PanelAction *acllAct = findPanelActionInTable(table, "global", "s02b-get-ac-ll");
        const capture_json::Json hugeMaxI = capture_json::Parser(
            "{\"target_v_mv\":1350,\"min_osc_mv\":1200,\"min_sio_mv\":1100,\"max_i\":1e30}").parse();
        BoardPanelResult acllRes;
        bool acllThrew = false;
        try {
            acllAct->decode(hugeMaxI, acllRes, nullptr);
        } catch (const std::invalid_argument &) {
            acllThrew = true;
        }
        assert(acllThrew);

        // Valid edit round-trip check
        const PanelAction *sioAct = findPanelActionInTable(table, "global", "s02b-nct-sio");
        const capture_json::Json emptyInputs = capture_json::Parser("{}").parse();
        BoardPanelResult okRes;
        std::map<std::string, std::string> okEdits;
        okEdits["smb_word"] = "4660"; // 0x1234
        sioAct->decode(emptyInputs, okRes, &okEdits);
        assert(okRes.error == 0 && okRes.fields.size() == 2u && okRes.fields[1].display == "0x1234");
    }
    ++gTestsPassed;
}

void testH01FlashEcHardBlockAndOfflineMock() {
    assert(!R84FlashEcEngine::isLiveHardwareFlashAllowed());

    // Build a valid 128 KB image with "MBEC-0102" at fast offset 0xE587.
    std::vector<std::uint8_t> img(R84FlashEcEngine::kImageSizeBytes, 0xCCu);
    std::memcpy(img.data() + R84FlashEcEngine::kFastMarkerOffsetA, "MBEC-0102", 9u);

    // 1. Live hardware device MUST return -EPERM with ZERO erase/program/read calls!
    MockFlashDevice liveDev(false);
    const R84FlashEcPatchResult liveRes = R84FlashEcEngine::flashToDevice(liveDev, img, "0304", 0x55, true);
    assert(liveRes.error == -EPERM);
    assert(liveDev.eraseProgramCalls == 0u);
    assert(liveDev.readCalls == 0u);

    std::vector<std::uint8_t> dump;
    assert(R84FlashEcEngine::saveFromDevice(liveDev, dump) == -EPERM);
    assert(liveDev.readCalls == 0u);
    assert(dump.empty());

    // 2. Offline mock device: fast offset A (0xE587), patch ver + brd (0x200f & 0xec02) + 0xec1f=0x4d.
    MockFlashDevice mockDev(true);
    const R84FlashEcPatchResult okRes = R84FlashEcEngine::flashToDevice(mockDev, img, "0304", 0x5A, true);
    assert(okRes.error == 0);
    assert(okRes.usedFastOffset);
    assert(okRes.markerOffset == R84FlashEcEngine::kFastMarkerOffsetA);
    assert(okRes.detectedVersion == "0304");
    assert(okRes.pagesProgrammed == 512u);
    assert(okRes.readbackVerified);
    assert(mockDev.eraseProgramCalls == 1u);
    assert(std::memcmp(mockDev.storage_.data() + R84FlashEcEngine::kFastMarkerOffsetA, "MBEC-0304", 9u) == 0);
    assert(mockDev.storage_[R84FlashEcEngine::kBrdTypeOffsetA] == 0x5Au);
    assert(mockDev.storage_[R84FlashEcEngine::kBrdTypeOffsetB] == 0x5Au);
    assert(mockDev.storage_[R84FlashEcEngine::kDontUpdateOffset] == 0x4Du);

    assert(R84FlashEcEngine::saveFromDevice(mockDev, dump) == 0);
    assert(dump.size() == R84FlashEcEngine::kImageSizeBytes);
    assert(dump == mockDev.storage_);

    // 3. Fast offset B (0xF436) and arbitrary scan offset.
    std::vector<std::uint8_t> imgB(R84FlashEcEngine::kImageSizeBytes, 0xAAu);
    std::memcpy(imgB.data() + R84FlashEcEngine::kFastMarkerOffsetB, "MBEC-9988", 9u);
    std::string ver;
    std::size_t off = 0u;
    bool fast = false;
    assert(R84FlashEcEngine::findTargetVersion(imgB, ver, &off, &fast) == 0);
    assert(ver == "9988" && off == R84FlashEcEngine::kFastMarkerOffsetB && fast);

    std::vector<std::uint8_t> imgC(R84FlashEcEngine::kImageSizeBytes, 0xBBu);
    std::memcpy(imgC.data() + 0x12345u, "MBEC-ABCD", 9u);
    assert(R84FlashEcEngine::findTargetVersion(imgC, ver, &off, &fast) == 0);
    assert(ver == "ABCD" && off == 0x12345u && !fast);

    // 4. Truncated image, invalid version length, and readback corruption detection.
    std::vector<std::uint8_t> tiny(1024u, 0u);
    assert(R84FlashEcEngine::flashToDevice(mockDev, tiny, "0102", -1, false).error == -EINVAL);
    assert(R84FlashEcEngine::flashToDevice(mockDev, img, "12345", -1, false).error == -EINVAL);
    assert(R84FlashEcEngine::flashToDevice(mockDev, img, "0102", -2, false).error == -EINVAL);
    assert(R84FlashEcEngine::flashToDevice(mockDev, img, "0102", 256, false).error == -EINVAL);
    mockDev.corruptReadback = true;
    const R84FlashEcPatchResult badRb = R84FlashEcEngine::flashToDevice(mockDev, img, "0304", 0x5A, true);
    assert(badRb.error == -EIO && !badRb.readbackVerified);

    // 5. D05-01 + F-05 regressions: "MBEC-<BOARD>-<VVVV>" second-dash version field across
    //    BOTH fast offsets (0xE587 & 0xF436), '0' left-padding for 1..3-char overrides,
    //    strict 128 KB window (ignore tags past 128 KB), and clean error state.
    {
        std::vector<std::uint8_t> dualRom(R84FlashEcEngine::kImageSizeBytes, 0xEEu);
        const char *tagA = "MBEC-Z690-0123";
        const char *tagB = "MBEC-Z690-0123";
        std::memcpy(dualRom.data() + R84FlashEcEngine::kFastMarkerOffsetA, tagA, 14u);
        std::memcpy(dualRom.data() + R84FlashEcEngine::kFastMarkerOffsetB, tagB, 14u);

        std::string foundVer;
        std::size_t foundOff = 0u;
        bool usedFast = false;
        assert(R84FlashEcEngine::findTargetVersion(dualRom, foundVer, &foundOff, &usedFast) == 0);
        assert(foundVer == "0123" && foundOff == R84FlashEcEngine::kFastMarkerOffsetA && usedFast);

        std::vector<std::uint8_t> patched;
        R84FlashEcPatchResult diag;
        assert(R84FlashEcEngine::patchImageCopy(dualRom, "42", 0x33, true, patched, &diag) == 0);
        assert(diag.error == 0 && diag.detectedVersion == "0042" && diag.usedFastOffset);
        assert(patched.size() == R84FlashEcEngine::kImageSizeBytes);
        // Both 0xE587 and 0xF436 patched after second '-', preserving "-Z690-" board token!
        assert(std::memcmp(patched.data() + R84FlashEcEngine::kFastMarkerOffsetA, "MBEC-Z690-0042", 14u) == 0);
        assert(std::memcmp(patched.data() + R84FlashEcEngine::kFastMarkerOffsetB, "MBEC-Z690-0042", 14u) == 0);
        assert(patched[R84FlashEcEngine::kBrdTypeOffsetA] == 0x33u);
        assert(patched[R84FlashEcEngine::kBrdTypeOffsetB] == 0x33u);
        assert(patched[R84FlashEcEngine::kDontUpdateOffset] == 0x4Du);

        // Oversized ROM with "MBEC-Z790-9999" ONLY past 128 KB -> MUST NOT be found (F-05 strict 128 KB window).
        std::vector<std::uint8_t> oversized(R84FlashEcEngine::kImageSizeBytes + 4096u, 0xFFu);
        std::memcpy(oversized.data() + R84FlashEcEngine::kImageSizeBytes + 64u, "MBEC-Z790-9999", 14u);
        assert(R84FlashEcEngine::findTargetVersion(oversized, foundVer, &foundOff, &usedFast) == -ENOENT);
        assert(foundVer.empty() && foundOff == 0u && !usedFast);
        diag.detectedVersion = "STALE";
        assert(R84FlashEcEngine::patchImageCopy(oversized, "99", -1, false, patched, &diag) == -ENOENT);
        assert(patched.empty() && diag.error == -ENOENT && diag.detectedVersion.empty());
    }

    ++gTestsPassed;
}

void testH02SlipstreamEcOfflineAndBounds() {
    // Verify NIST FIPS 180-4 SHA-256 test vector ("abc").
    const char *abc = "abc";
    assert(R84SlipstreamEcEngine::computeSha256Hex(reinterpret_cast<const std::uint8_t *>(abc), 3u) ==
           "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    // F-02 regression: computeSha256Hex(nullptr, >0) returns empty string safely without crash;
    // computeSha256Hex(nullptr, 0) returns NIST SHA-256 of empty input.
    assert(R84SlipstreamEcEngine::computeSha256Hex(nullptr, 64u).empty());
    assert(R84SlipstreamEcEngine::computeSha256Hex(nullptr, 0u) ==
           "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    // 1. Cortex-M Sig A at 0x1800 (0x800 stride) + non-NUL-terminated "MB" bytes safety!
    std::vector<std::uint8_t> biosA(0x30000u, 0x41u); // all 'A', zero NUL terminators anywhere!
    const auto &sigA = R84SlipstreamEcEngine::signatureA();
    std::memcpy(biosA.data() + 0x1800u, sigA.data(), sigA.size());
    biosA[0x1800u + 0x2010u] = 'M';
    biosA[0x1800u + 0x2011u] = 'B';
    biosA[0x1800u + 0xEC02u] = 0x33u;

    std::size_t ecOff = 0u;
    R84SlipstreamSignature sig = R84SlipstreamSignature::None;
    assert(R84SlipstreamEcEngine::locateEcRegion(biosA, ecOff, sig) == 0);
    assert(ecOff == 0x1800u && sig == R84SlipstreamSignature::CortexMSigA);

    std::string ver;
    std::uint8_t brd = 0u;
    assert(R84SlipstreamEcEngine::readBiosEcMetadata(biosA, ecOff, ver, brd) == 0);
    assert(ver.size() <= 0x20u && ver.compare(0u, 2u, "MB") == 0);
    assert(brd == 0x33u);

    // 2. Cortex-M Sig B at 0x2000 + slipstream preserves immutable input + D05-04 "MB" scan without trailing NUL.
    std::vector<std::uint8_t> biosB(0x30000u, 0xFFu);
    const auto &sigB = R84SlipstreamEcEngine::signatureB();
    std::memcpy(biosB.data() + 0x2000u, sigB.data(), sigB.size());

    std::vector<std::uint8_t> newEc(R84SlipstreamEcEngine::kEcRegionBytes, 0x00u);
    std::memcpy(newEc.data(), sigB.data(), sigB.size());
    // Place sentinel bytes before 0x2013 and "MBEC-0000" at 0x2013 + sentinel 0x55 immediately after.
    newEc[0x200Fu] = 0xAAu;
    newEc[0x2010u] = 0xBBu;
    newEc[0x2011u] = 0xCCu;
    newEc[0x2012u] = 0xDDu;
    std::memcpy(newEc.data() + 0x2013u, "MBEC-0000", 9u);
    newEc[0x2013u + 9u] = 0x55u; // non-NUL printable ('U')? Use 0x01 non-printable sentinel to test NO NUL clobber!
    newEc[0x2013u + 9u] = 0x01u;

    std::vector<std::uint8_t> biosOut;
    const R84SlipstreamResult sres = R84SlipstreamEcEngine::slipstreamEc(biosB, newEc, "MBEC-4242", 0x77, biosOut);
    assert(sres.error == 0);
    assert(sres.ecOffset == 0x2000u && sres.signature == R84SlipstreamSignature::CortexMSigB);
    assert(sres.ecVersion == "MBEC-4242" && sres.brdType == 0x77u);
    assert(sres.sha256Hex.size() == 64u);
    assert(biosB[0x2000u + 0xEC02u] == 0xFFu); // input strictly immutable
    assert(biosOut[0x2000u + 0xEC02u] == 0x77u);
    // D05-04: bytes before "MB" (0x200F..0x2012) preserved & trailing byte NOT overwritten with NUL!
    assert(biosOut[0x2000u + 0x200Fu] == 0xAAu && biosOut[0x2000u + 0x2012u] == 0xDDu);
    assert(std::memcmp(biosOut.data() + 0x2000u + 0x2013u, "MBEC-4242", 9u) == 0);
    assert(biosOut[0x2000u + 0x2013u + 9u] == 0x01u);

    // D05-04: missing "MB" marker in [0x200F..0x2018] returns -ENOENT and clears biosOut; overrideBrd < -1 -> -EINVAL.
    std::vector<std::uint8_t> ecNoMb(R84SlipstreamEcEngine::kEcRegionBytes, 0x7Eu);
    std::memcpy(ecNoMb.data(), sigB.data(), sigB.size());
    std::vector<std::uint8_t> failOut = {1u, 2u};
    const R84SlipstreamResult noMbRes = R84SlipstreamEcEngine::slipstreamEc(biosB, ecNoMb, "MBEC-1234", -1, failOut);
    assert(noMbRes.error == -ENOENT && failOut.empty());
    assert(R84SlipstreamEcEngine::slipstreamEc(biosB, newEc, "", -2, failOut).error == -EINVAL && failOut.empty());

    // 3. Truncated BIOS rejection (-EINVAL), fallback primary (0x1060000) & secondary (0x1800000), & OOB extractEc128k rejection.
    std::vector<std::uint8_t> truncBios(0x20000u, 0x00u); // no signature, smaller than 0x1060000
    assert(R84SlipstreamEcEngine::locateEcRegion(truncBios, ecOff, sig) == -EINVAL);
    {
        std::vector<std::uint8_t> fbBios(R84SlipstreamEcEngine::kFallbackOffsetPrimary +
                                         R84SlipstreamEcEngine::kEcRegionBytes, 0x00u);
        assert(R84SlipstreamEcEngine::locateEcRegion(fbBios, ecOff, sig) == 0);
        assert(ecOff == R84SlipstreamEcEngine::kFallbackOffsetPrimary);
        assert(sig == R84SlipstreamSignature::FallbackPrimary);
    }
    {
        // 25 MB BIOS without Cortex-M signature and without "MB" at 0x1060000 -> FallbackSecondary (0x1800000).
        std::vector<std::uint8_t> fbSecBios(R84SlipstreamEcEngine::kFallbackOffsetSecondary +
                                            R84SlipstreamEcEngine::kEcRegionBytes, 0x00u);
        assert(R84SlipstreamEcEngine::locateEcRegion(fbSecBios, ecOff, sig) == 0);
        assert(ecOff == R84SlipstreamEcEngine::kFallbackOffsetSecondary);
        assert(sig == R84SlipstreamSignature::FallbackSecondary);

        // Adding "MB" at primary offset 0x1060000 + 0x2010 selects FallbackPrimary (0x1060000) even on 25 MB BIOS.
        fbSecBios[R84SlipstreamEcEngine::kFallbackOffsetPrimary + 0x2010u] = 'M';
        fbSecBios[R84SlipstreamEcEngine::kFallbackOffsetPrimary + 0x2011u] = 'B';
        assert(R84SlipstreamEcEngine::locateEcRegion(fbSecBios, ecOff, sig) == 0);
        assert(ecOff == R84SlipstreamEcEngine::kFallbackOffsetPrimary);
        assert(sig == R84SlipstreamSignature::FallbackPrimary);
    }
    std::vector<std::uint8_t> extracted;
    assert(R84SlipstreamEcEngine::extractEc128k(truncBios, 0x1000u, extracted) == -EINVAL);
    assert(R84SlipstreamEcEngine::extractEc128k(biosOut, 0x2000u, extracted) == 0);
    assert(extracted.size() == R84SlipstreamEcEngine::kEcRegionBytes);

    ++gTestsPassed;
}

void testH03AndH09GetAcLlAndUsbOsc() {
    // 1. Exhaustive rd_ec_ll_cometi tests (all 9 cases + CSWTCH.1093..1096).
    assert(nearEq(r84ReadEcLlCometi(0, 0x00u, 0), 0.99));
    assert(nearEq(r84ReadEcLlCometi(1, 0xFFu, 0), 0.99));
    assert(nearEq(r84ReadEcLlCometi(9, 0x00u, 0), 0.99));

    // Case 2 thresholds
    assert(nearEq(r84ReadEcLlCometi(2, 0x15u, 0), 1.705));
    assert(nearEq(r84ReadEcLlCometi(2, 0x0Eu, 0), 1.485));
    assert(nearEq(r84ReadEcLlCometi(2, 0x0Cu, 0), 1.1));
    assert(nearEq(r84ReadEcLlCometi(2, 0x07u, 0), 0.99));
    assert(nearEq(r84ReadEcLlCometi(2, 0x05u, 0), 0.715));
    assert(nearEq(r84ReadEcLlCometi(2, 0x03u, 0), 0.495));
    assert(nearEq(r84ReadEcLlCometi(2, 0x01u, 0), 0.165));
    assert(nearEq(r84ReadEcLlCometi(2, 0x00u, 0), 0.0));

    // Case 3 thresholds
    assert(nearEq(r84ReadEcLlCometi(3, 0xCEu, 0), 1.7));
    assert(nearEq(r84ReadEcLlCometi(3, 0x9Cu, 0), 1.475));
    assert(nearEq(r84ReadEcLlCometi(3, 0x8Au, 0), 1.09));
    assert(nearEq(r84ReadEcLlCometi(3, 0x68u, 0), 0.97));
    assert(nearEq(r84ReadEcLlCometi(3, 0x46u, 0), 0.7275));
    assert(nearEq(r84ReadEcLlCometi(3, 0x24u, 0), 0.485));
    assert(nearEq(r84ReadEcLlCometi(3, 0x01u, 0), 0.2425));
    assert(nearEq(r84ReadEcLlCometi(3, 0x00u, 0), 0.0));

    // Case 4 thresholds
    assert(nearEq(r84ReadEcLlCometi(4, 0x48u, 0), 1.7));
    assert(nearEq(r84ReadEcLlCometi(4, 0x3Du, 0), 1.475));
    assert(nearEq(r84ReadEcLlCometi(4, 0x36u, 0), 1.09));
    assert(nearEq(r84ReadEcLlCometi(4, 0x2Cu, 0), 0.97));
    assert(nearEq(r84ReadEcLlCometi(4, 0x21u, 0), 0.7275));
    assert(nearEq(r84ReadEcLlCometi(4, 0x16u, 0), 0.485));
    assert(nearEq(r84ReadEcLlCometi(4, 0x01u, 0), 0.2425));
    assert(nearEq(r84ReadEcLlCometi(4, 0x00u, 0), 0.0));

    // Cases 5..8 (CSWTCH.1093..1096)
    const double exp5[8] = {1.7, 1.475, 1.09, 0.97, 0.7275, 0.485, 0.2425, 0.0};
    for (int i = 1; i <= 8; ++i) assert(nearEq(r84ReadEcLlCometi(5, 0u, i), exp5[i - 1]));
    const double exp6[5] = {0.78, 0.585, 0.39, 0.195, 0.0};
    for (int i = 1; i <= 5; ++i) assert(nearEq(r84ReadEcLlCometi(6, 0u, i), exp6[i - 1]));
    const double exp7[8] = {1.65, 1.435, 1.09, 0.999, 0.726, 0.454, 0.363, 0.0};
    for (int i = 1; i <= 8; ++i) assert(nearEq(r84ReadEcLlCometi(7, 0u, i), exp7[i - 1]));
    const double exp8[8] = {1.7, 1.45, 1.09, 0.97, 0.727, 0.485, 0.242, 0.0};
    for (int i = 1; i <= 8; ++i) assert(nearEq(r84ReadEcLlCometi(8, 0u, i), exp8[i - 1]));

    // 2. H03: absent USB OSC returns -ENODEV (never calls exit(0)).
    MockUsbOsc osc;
    osc.present = false;
    MockEcTransport ec;
    MockGetAcLlPlatform plat;
    MockClock clk;
    const R84GetAcLlResult noDev = R84GetAcLlEngine::run(osc, ec, plat, clk);
    assert(noDev.error == -ENODEV);
    assert(noDev.message == "Device not found!");

    // 3. AMD CPU gate returns -ENOTSUP.
    osc.present = true;
    plat.amd = true;
    assert(R84GetAcLlEngine::run(osc, ec, plat, clk).error == -ENOTSUP);
    plat.amd = false;

    // 4. H09 & Defect #1: max_i == 0.0, NaN, +Inf, > INT_MAX, and NaN/Inf idle targetV
    //    all return -EDOM cleanly WITHOUT float-cast-overflow UB AND restore MSR 0x1AD + VRM offset mode!
    plat.burstCurrents = {0.0, 0.0};
    const R84GetAcLlResult divZero = R84GetAcLlEngine::run(osc, ec, plat, clk);
    assert(divZero.error == -EDOM);
    assert(divZero.msrRestored);
    assert(divZero.vrmOffsetRestored);
    assert(plat.msr1ad[0] == 55u && plat.msr1ad[7] == 48u);
    assert(plat.offsetModeCalls == 1u);

    plat.burstCurrents = {std::numeric_limits<double>::quiet_NaN(), 50.0};
    const R84GetAcLlResult nanI = R84GetAcLlEngine::run(osc, ec, plat, clk);
    assert(nanI.error == -EDOM && nanI.msrRestored && nanI.vrmOffsetRestored);

    plat.burstCurrents = {std::numeric_limits<double>::infinity()};
    const R84GetAcLlResult infI = R84GetAcLlEngine::run(osc, ec, plat, clk);
    assert(infI.error == -EDOM && infI.msrRestored && infI.vrmOffsetRestored);

    plat.burstCurrents = {1e30};
    const R84GetAcLlResult hugeI = R84GetAcLlEngine::run(osc, ec, plat, clk);
    assert(hugeI.error == -EDOM && hugeI.msrRestored && hugeI.vrmOffsetRestored);

    plat.burstCurrents = {100.0};
    plat.idleI = std::numeric_limits<double>::infinity();
    const R84GetAcLlResult infTarget = R84GetAcLlEngine::run(osc, ec, plat, clk);
    assert(infTarget.error == -EDOM && infTarget.msrRestored);
    plat.idleI = 20.0;

    // 5. D00-01 full Intel auto-mode run: targetV = int(20 * 0.97 + 1332) = 1351 mV
    //    min_sio = 1100 (* 1.11 = 1221), min_osc = 1150, max_i = 100
    //    DC_LL = (1351 - 1221) / 100.0 = 1.3, AC_LL = (1351 - 1150) / 100.0 = 2.01
    plat.burstCurrents = {80.0, 100.0, 95.0};
    clk.now_ = 0u;
    const R84GetAcLlResult ok = R84GetAcLlEngine::run(osc, ec, plat, clk);
    assert(ok.error == 0);
    assert(ok.workerThreads == 12u); // 16 - 4
    assert(ok.targetVMv == 1351);
    assert(nearEq(ok.dcLl, 1.3) && nearEq(ok.acLl, 2.01));
    assert(ok.message == "DC LL:1.3, AC LL:2.01");
    assert(ok.msrRestored && ok.vrmOffsetRestored);
    assert(clk.now_ == 49000u); // 49 intervals * 1000 us

    // D00-01 sub-1.0 mOhm regression: (1351 - 1276) / 150 = 0.5, (1351 - 1231) / 150 = 0.8 (no truncation to 0!).
    plat.burstSioRawV = {1150}; // int(1150 * 1.11) = 1276
    plat.burstOscVmins = {1231};
    plat.burstCurrents = {150.0};
    const R84GetAcLlResult subOne = R84GetAcLlEngine::run(osc, ec, plat, clk);
    assert(subOne.error == 0);
    assert(nearEq(subOne.dcLl, 0.5) && nearEq(subOne.acLl, 0.8));
    assert(subOne.message == "DC LL:0.5, AC LL:0.8");
    plat.burstSioRawV = {1120, 1100, 1110};
    plat.burstOscVmins = {1200, 1150, 1180};
    plat.burstCurrents = {80.0, 100.0, 95.0};

    // D00-01 capture decoder sub-1.0 mOhm check.
    {
        const PanelAction *acllAct = findPanelActionInTable(r84S02bActions(), "global", "s02b-get-ac-ll");
        const capture_json::Json subInputs = capture_json::Parser(
            "{\"target_v_mv\":1320,\"min_osc_mv\":1200,\"min_sio_mv\":1100,\"max_i\":150}").parse();
        BoardPanelResult subCap;
        acllAct->decode(subInputs, subCap, nullptr);
        assert(subCap.error == 0 && subCap.fields.size() == 2u);
        assert(subCap.fields[1].display == "DC LL:0.66, AC LL:0.8");
    }

    // 6. Manual VRM mode + EC[0,0xF1] path (checkvrm()==4) + cancellation restore check.
    plat.manualMode = true;
    plat.manualVcoreMv = 1400;
    plat.vrmCode = 4;
    ec.ram[0x00F1u] = 0x36u; // 1.09 mOhm
    const unsigned prevVcoreWr = plat.vcoreWriteCalls;
    const unsigned prevOffsetCalls = plat.offsetModeCalls;
    const R84GetAcLlResult manOk = R84GetAcLlEngine::run(osc, ec, plat, clk);
    assert(manOk.error == 0 && manOk.isManualMode);
    assert(nearEq(manOk.ecLoadlineMohm, 1.09));
    assert(manOk.targetVMv == 1400);
    assert(plat.vcoreWriteCalls == prevVcoreWr);      // manual mode skips wr_vcore
    assert(plat.offsetModeCalls == prevOffsetCalls);  // manual mode skips offset_mode restore
    assert(manOk.msrRestored);

    std::atomic<bool> cancelFlag(true);
    const R84GetAcLlResult canc = R84GetAcLlEngine::run(osc, ec, plat, clk, &cancelFlag);
    assert(canc.error == -ECANCELED && canc.msrRestored);

    ++gTestsPassed;
}

void testH04BiosAndH11EzValues() {
    // H04: long path (> 80 chars, forcing SSO heap allocation) survives cleanly.
    R84BiosCapBuilder bios;
    const std::string longPath(120u, 'a');
    bios.selectFilePath(longPath);
    assert(bios.selectedFilePath().size() == 120u);
    std::vector<std::uint8_t> hdr = {0xDEu, 0xADu, 0xBEu, 0xEFu};
    std::vector<std::uint8_t> bin = {0x11u, 0x22u, 0x33u};
    std::vector<std::uint8_t> cap;
    assert(R84BiosCapBuilder::buildCapBuffer(hdr, bin, cap) == 0);
    assert(cap.size() == 7u && cap[0] == 0xDEu && cap[4] == 0x11u && cap[6] == 0x33u);
    assert(R84BiosCapBuilder::buildCapBuffer(std::vector<std::uint8_t>(), bin, cap) == -EINVAL);
    // F-10 regression: self-aliasing outCap == capHeader or outCap == biosBinary is safe!
    {
        std::vector<std::uint8_t> aliasHdr = {0xDEu, 0xADu, 0xBEu, 0xEFu};
        const std::vector<std::uint8_t> srcBin = {0x11u, 0x22u, 0x33u};
        assert(R84BiosCapBuilder::buildCapBuffer(aliasHdr, srcBin, aliasHdr) == 0);
        assert(aliasHdr.size() == 7u && aliasHdr[0] == 0xDEu && aliasHdr[4] == 0x11u && aliasHdr[6] == 0x33u);

        const std::vector<std::uint8_t> srcHdr = {0xAAu, 0xBBu};
        std::vector<std::uint8_t> aliasBin = {0xCCu, 0xDDu};
        assert(R84BiosCapBuilder::buildCapBuffer(srcHdr, aliasBin, aliasBin) == 0);
        assert(aliasBin.size() == 4u && aliasBin[0] == 0xAAu && aliasBin[1] == 0xBBu &&
               aliasBin[2] == 0xCCu && aliasBin[3] == 0xDDu);
    }
    // Missing long file path returns -ENOENT cleanly without UAF.
    assert(bios.convertFilesToCap(longPath + "_hdr.bin", longPath + "_out.cap") == -ENOENT);

    // H11: full 32-bit width must NOT invoke shift UB; invalid ranges rejected with -EINVAL.
    std::uint32_t out = 0u;
    assert(R84EzValues::extractBitfield(0xDEADBEEFu, 0u, 32u, true, out) == 0 && out == 0xDEADBEEFu);
    assert(R84EzValues::extractBitfield(0xDEADBEEFu, 0u, 31u, false, out) == 0 && out == 0xDEADBEEFu);
    assert(R84EzValues::extractBitfield(0xDEADBEEFu, 8u, 15u, false, out) == 0 && out == 0xBEu);
    assert(R84EzValues::insertBitfield(0x12345678u, 0xCAFEBABEu, 0u, 32u, true, out) == 0 && out == 0xCAFEBABEu);
    assert(R84EzValues::insertBitfield(0x12345678u, 0xAAu, 8u, 8u, true, out) == 0 && out == 0x1234AA78u);

    assert(R84EzValues::extractBitfield(0u, 0u, 0u, true, out) == -EINVAL);
    assert(R84EzValues::extractBitfield(0u, 0u, 33u, true, out) == -EINVAL);
    assert(R84EzValues::extractBitfield(0u, 10u, 5u, false, out) == -EINVAL);
    assert(R84EzValues::extractBitfield(0u, 20u, 13u, true, out) == -EINVAL);
    assert(R84EzValues::extractBitfield(0u, 32u, 1u, true, out) == -EINVAL);

    ++gTestsPassed;
}

void testGroupAEcSmbusAndPchSmbus() {
    // 1. ecsmb_window (Port 1/2, 7 protocols, H12 negative row & clear-before-populate, H14 single-pass).
    MockEcTransport ec;
    MockEcSmbus ecSmb;
    ecSmb.presentAddrs = {0x40u, 0x44u};
    R84EcSmbusController ctrl(ec, ecSmb);

    assert(ctrl.setBlockByte(-1, 0xFFu) == -EINVAL);
    assert(ctrl.setBlockByte(32, 0xFFu) == -EINVAL);
    assert(ctrl.setBlockByte(3, 0xABu) == 0);
    const auto rows = ctrl.formatBlockRows();
    assert(rows.size() == 32u && rows[3] == "BYTE 3: 0xAB");

    // Port 2 sets EC[0,0x28] = 1; block count 99 clamps to 32; 0 defaults to 8; all 7 protocols.
    const auto blkW = ctrl.writeTransfer(2, R84EcSmbusProtocol::Block, 0x44u, 0x10u, 99, 0u);
    assert(blkW.error == 0 && ec.ram[0x0028u] == 1u && ecSmb.lastBlockCount == 32u);
    const auto blkR = ctrl.readTransfer(1, R84EcSmbusProtocol::Block, 0x44u, 0x10u, 0, 0u, true);
    assert(blkR.error == 0 && ec.ram[0x0028u] == 0u && ecSmb.lastBlockCount == 8u);
    assert(ctrl.writeTransfer(1, R84EcSmbusProtocol::Byte, 0x44u, 0x01u, 0, 0x2Au).error == 0);
    const auto byteR = ctrl.readTransfer(1, R84EcSmbusProtocol::Byte, 0x44u, 0x01u, 0, 0u, false);
    assert(byteR.error == 0 && byteR.value == 0x2Au && byteR.formattedValue == "42");
    assert(ctrl.writeTransfer(1, R84EcSmbusProtocol::Word, 0x44u, 0x02u, 0, 0x1234u).error == 0);
    const auto wordR = ctrl.readTransfer(1, R84EcSmbusProtocol::Word, 0x44u, 0x02u, 0, 0u, true);
    assert(wordR.error == 0 && wordR.value == 0x1234u && wordR.formattedValue == "0x1234");
    assert(ctrl.readTransfer(1, R84EcSmbusProtocol::BlockProcess, 0x44u, 0x03u, 4, 0u, true).error == 0);
    assert(ctrl.writeTransfer(1, R84EcSmbusProtocol::BlockProcess, 0x44u, 0x03u, 4, 0u).error == 0);
    assert(ctrl.readTransfer(1, R84EcSmbusProtocol::ProcessCall, 0x44u, 0x04u, 0, 0x00FFu, true).value == 0xFF00u);
    assert(ctrl.writeTransfer(1, R84EcSmbusProtocol::ProcessCall, 0x44u, 0x04u, 0, 0x00FFu).value == 0x0100u);
    assert(ctrl.readTransfer(1, R84EcSmbusProtocol::Quick, 0x44u, 0x00u, 0, 0u, true).error == 0);
    assert(ctrl.writeTransfer(1, R84EcSmbusProtocol::Quick, 0x44u, 0x00u, 0, 0u).error == 0);
    assert(ctrl.readTransfer(1, R84EcSmbusProtocol::SendRecByte, 0x44u, 0x05u, 0, 0u, true).value == 0x77u);
    assert(ctrl.writeTransfer(1, R84EcSmbusProtocol::SendRecByte, 0x44u, 0x05u, 0, 0u).error == 0);

    std::vector<std::uint8_t> addrs;
    assert(ctrl.populateValidAddresses(1, addrs) == 0 && addrs.size() == 2u);
    assert(ctrl.populateValidAddresses(1, addrs) == 0 && addrs.size() == 2u); // H12: no duplicates!

    // 2. pchsmbus (H06 switch fallthrough fix vs FaithfulElfReplay, initialized Process Call).
    MockPchSmbus pch;
    R84PchSmbusController safePch(pch, R84S02bMode::SafeHardwareWrite);
    const auto qSafe = safePch.readTransfer(R84PchSmbusProtocol::Quick, 0x50u, 0x00u, 12, 0u, true);
    assert(qSafe.error == 0 && qSafe.executedOps.size() == 1u && qSafe.executedOps[0] == "RD_QUICK");
    assert(pch.quickCalls == 1u && pch.receiveCalls == 0u && pch.i2cReadCalls == 0u);
    const auto srSafe = safePch.readTransfer(R84PchSmbusProtocol::SendRecByte, 0x50u, 0x00u, 12, 0u, true);
    assert(srSafe.error == 0 && srSafe.executedOps.size() == 1u && srSafe.executedOps[0] == "RD_RECEIVE_BYTE");
    assert(pch.i2cReadCalls == 0u);
    assert(safePch.readTransfer(R84PchSmbusProtocol::I2cRead, 0x50u, 0x00u, 6, 0u, true).blockBytes.size() == 6u);
    assert(pch.lastI2cLen == 6u);

    const auto pcSafe = safePch.writeTransfer(R84PchSmbusProtocol::ProcessCall, 0x50u, 0x05u, 0, 0xBEEFu);
    assert(pcSafe.error == 0 && pch.lastProcessWriteVal == 0xBEEFu);
    const auto i2cWrReject = safePch.writeTransfer(R84PchSmbusProtocol::I2cRead, 0x50u, 0x00u, 8, 0u);
    assert(i2cWrReject.error == -EINVAL && i2cWrReject.statusText == "Choose Read!");

    pch.forceErr = -EIO;
    const auto errSafe = safePch.readTransfer(R84PchSmbusProtocol::Byte, 0x50u, 0x00u, 0, 0u, true);
    assert(errSafe.statusText == "SMBUS Read Failed!");
    pch.forceErr = 0;

    // FaithfulElfReplay models exact legacy switch fallthrough (Quick -> Receive -> I2C_READ & Send/Rec -> I2C_READ).
    R84PchSmbusController replayPch(pch, R84S02bMode::FaithfulElfReplay);
    const auto qReplay = replayPch.readTransfer(R84PchSmbusProtocol::Quick, 0x50u, 0x00u, 8, 0u, true);
    assert(qReplay.executedOps.size() == 3u && qReplay.executedOps[2] == "I2C_READ");
    assert(pch.lastI2cLen == 32u);
    const auto srReplay = replayPch.readTransfer(R84PchSmbusProtocol::SendRecByte, 0x50u, 0x00u, 8, 0u, true);
    assert(srReplay.executedOps.size() == 2u && srReplay.executedOps[0] == "RD_RECEIVE_BYTE" && srReplay.executedOps[1] == "I2C_READ");

    // 3. H10 bounded PCH I2C Read (timeout + bus error + success).
    MockLowLevelBus bus;
    R84S02bPollLimits tight;
    tight.maxPolls = 4u;
    tight.pollDelayUs = 5u;
    bus.ioRegs[0xEFA0u] = 0x01u; // stuck HOST_BUSY (no BYTE_DONE/INTR)
    std::vector<std::uint8_t> i2cOut;
    assert(r84PchSmbusI2cReadBounded(bus, 0xEFA0u, 0x50u, 0x00u, 4u, i2cOut, tight) == -ETIMEDOUT);
    bus.ioRegs[0xEFA0u] = 0x04u; // DEV_ERR
    assert(r84PchSmbusI2cReadBounded(bus, 0xEFA0u, 0x50u, 0x00u, 4u, i2cOut, tight) == -EIO);
    bus.ioRegs[0xEFA0u] = 0x82u; // BYTE_DONE | INTR
    bus.ioRegs[0xEFA7u] = 0x5Cu;
    assert(r84PchSmbusI2cReadBounded(bus, 0xEFA0u, 0x50u, 0x00u, 4u, i2cOut, tight) == 0);
    assert(i2cOut.size() == 4u && i2cOut[0] == 0x5Cu);

    // 4. D05-05 regressions: EC-SMBus Bank-0 mailbox helpers (0x02/0x03/0x04/0x05/0x0C/0x0D)
    //    & Intel PCH MB_SMB protocol helpers (Quick/ReceiveByte/SendByte/ProcessCall/BlockProcess).
    {
        MockEcTransport mbEc;
        MockClock mbClk;
        mbEc.ram[0x0001u] = 0x80u; // Done, no error
        mbEc.ram[0x0004u] = 0x7Bu;
        mbEc.ram[0x0005u] = 0x12u;
        mbEc.ram[0x0024u] = 2u;

        assert(r84EcSmbusQuickRead(mbEc, mbClk, 0x44u, tight) == 0 && mbEc.ram[0x0000u] == 0x03u);
        assert(r84EcSmbusQuickWrite(mbEc, mbClk, 0x44u, tight) == 0 && mbEc.ram[0x0000u] == 0x02u);
        assert(r84EcSmbusSendByte(mbEc, mbClk, 0x44u, 0x21u, tight) == 0 &&
               mbEc.ram[0x0000u] == 0x04u && mbEc.ram[0x0003u] == 0x21u);
        std::uint8_t rxB = 0u;
        assert(r84EcSmbusReceiveByte(mbEc, mbClk, 0x44u, 0x22u, rxB, tight) == 0 &&
               mbEc.ram[0x0000u] == 0x05u && rxB == 0x7Bu);
        std::uint16_t rxW = 0u;
        assert(r84EcSmbusProcessCall(mbEc, mbClk, 0x44u, 0x30u, 0x3456u, rxW, tight) == 0 &&
               mbEc.ram[0x0000u] == 0x0Cu && rxW == 0x3456u);
        std::vector<std::uint8_t> bpRx;
        mbEc.ram[0x0024u] = 2u;
        assert(r84EcSmbusBlockProcess(mbEc, mbClk, 0x44u, 0x31u, {0xAAu, 0xBBu}, 2u, bpRx, tight) == 0 &&
               mbEc.ram[0x0000u] == 0x0Du && bpRx.size() == 2u && bpRx[0] == 0xAAu && bpRx[1] == 0xBBu);
        mbEc.ram[0x0001u] = 0x90u; // Error bit set
        assert(r84EcSmbusQuickRead(mbEc, mbClk, 0x44u, tight) == -ENXIO);
        assert(r84EcSmbusSendByte(mbEc, mbClk, 0x44u, 0x21u, tight) == -EIO);

        MockLowLevelBus pchBus;
        std::uint8_t lastPchCnt = 0u;
        bool sawCmdWrite = false;
        std::vector<std::uint8_t> pchTxFifo;
        std::vector<std::uint8_t> pchRxFifo = {0xDEu, 0xADu, 0xBEu};
        std::size_t pchRxPos = 0u;
        pchBus.onIoWrite = [&](std::uint16_t port, std::uint32_t val) {
            if (port == 0xEFA0u) pchBus.ioRegs[0xEFA0u] = 0x00u;
            else if (port == 0xEFA3u) sawCmdWrite = true;
            else if (port == 0xEFA7u) pchTxFifo.push_back(static_cast<std::uint8_t>(val & 0xFFu));
            else if (port == 0xEFA2u) {
                lastPchCnt = static_cast<std::uint8_t>(val & 0xFFu);
                if (lastPchCnt == 0x44u && (pchBus.ioRegs[0xEFA4u] & 1u) != 0u) {
                    pchBus.ioRegs[0xEFA5u] = 0xC3u; // ReceiveByte data
                } else if (lastPchCnt == 0x50u) {
                    const std::uint8_t lo = static_cast<std::uint8_t>(pchBus.ioRegs[0xEFA5u]);
                    const std::uint8_t hi = static_cast<std::uint8_t>(pchBus.ioRegs[0xEFA6u]);
                    pchBus.ioRegs[0xEFA5u] = hi;
                    pchBus.ioRegs[0xEFA6u] = lo;
                } else if (lastPchCnt == 0x5Cu) {
                    pchBus.ioRegs[0xEFA5u] = static_cast<std::uint32_t>(pchRxFifo.size());
                    pchRxPos = 0u;
                    pchBus.ioReadQueue[0xEFA7u].assign(pchRxFifo.begin(), pchRxFifo.end());
                }
                pchBus.ioRegs[0xEFA0u] = 0x02u; // INTR, !BUSY
            }
        };
        R84PchSmbusBusEndpoint ep;
        ep.useMmio = false;
        ep.ioBase = 0xEFA0u;
        assert(r84PchSmbusQuick(pchBus, ep, 0x50u, true, tight) == 0 && lastPchCnt == 0x40u && pchBus.ioRegs[0xEFA4u] == 0x51u);
        assert(r84PchSmbusQuick(pchBus, ep, 0x50u, false, tight) == 0 && lastPchCnt == 0x40u && pchBus.ioRegs[0xEFA4u] == 0x50u);
        sawCmdWrite = false;
        std::uint8_t pchRec = 0u;
        assert(r84PchSmbusReceiveByte(pchBus, ep, 0x50u, pchRec, tight) == 0 &&
               lastPchCnt == 0x44u && pchRec == 0xC3u && !sawCmdWrite); // True ReceiveByte does NOT write HST_CMD!
        assert(r84PchSmbusSendByte(pchBus, ep, 0x50u, 0x77u, tight) == 0 &&
               lastPchCnt == 0x44u && sawCmdWrite && pchBus.ioRegs[0xEFA3u] == 0x77u);
        std::uint16_t pchPc = 0u;
        assert(r84PchSmbusProcessCall(pchBus, ep, 0x50u, 0x12u, 0x1234u, pchPc, tight) == 0 &&
               lastPchCnt == 0x50u && pchPc == 0x3412u);
        std::vector<std::uint8_t> pchBpRx;
        assert(r84PchSmbusBlockProcess(pchBus, ep, 0x50u, 0x15u, {0x01u, 0x02u}, 2u, pchBpRx, tight) == 0 &&
               lastPchCnt == 0x5Cu && pchTxFifo.size() == 2u && pchBpRx == pchRxFifo);
        (void)pchRxPos;
    }

    ++gTestsPassed;
}

void testGroupANctSioPeciSbRmi() {
    // 1. BUG-03 & H07 low-level Nuvoton SIO_SMB port map + Wr_Smb_Word high-byte fix + H10 bounded poll.
    {
        MockLowLevelBus bus;
        // Model Nuvoton SIO 0x2E/0x2F indexed config space (LDN 0x0B CR 0x60..0x63)
        // AND real Nuvoton SIO SMBus port map at 0x0B00..0x0B0F:
        //   +0x00 Data0, +0x01 Data1/Len, +0x02 Protocol, +0x03 Reg,
        //   +0x04 Ctrl/Start (|=0x80), +0x05 Slave Addr, +0x09 Error Status (W1C 0x3E),
        //   +0x0E Busy/Done ((st & 3) == 2), +0x0F Bank Select.
        std::uint8_t curIdx = 0u;
        std::uint8_t curLdn = 0u;
        std::map<std::uint16_t, std::uint8_t> sioCr;
        sioCr[0x0B60u] = 0x02u; sioCr[0x0B61u] = 0x90u; // HWM base = 0x0290
        sioCr[0x0B62u] = 0x0Bu; sioCr[0x0B63u] = 0x00u; // SMB base = 0x0B00
        std::map<std::uint16_t, std::uint8_t> devBytes;
        std::map<std::uint16_t, std::uint16_t> devWords;
        bool simulateBusy = false;
        std::uint8_t simulateErr = 0u;
        bool sawClear09 = false;
        bool sawAddr05 = false;
        bool sawProto02 = false;
        bool sawStart04 = false;

        bus.onIoWrite = [&](std::uint16_t port, std::uint32_t val) {
            if (port == 0x2Eu) {
                curIdx = static_cast<std::uint8_t>(val & 0xFFu);
                const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(curLdn) << 8u) | curIdx);
                bus.ioRegs[0x2Fu] = sioCr[k];
            } else if (port == 0x2Fu) {
                if (curIdx == 0x07u) {
                    curLdn = static_cast<std::uint8_t>(val & 0xFFu);
                } else {
                    const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(curLdn) << 8u) | curIdx);
                    sioCr[k] = static_cast<std::uint8_t>(val & 0xFFu);
                }
            } else if (port == 0x0B09u && val == 0x3Eu) {
                sawClear09 = true;
                bus.ioRegs[0x0B09u] = 0x00u; // W1C error clear
            } else if (port == 0x0B05u) {
                sawAddr05 = true;
            } else if (port == 0x0B02u) {
                sawProto02 = true;
            } else if (port == 0x0B04u && (val & 0x80u) != 0u) {
                sawStart04 = true;
                bus.ioRegs[0x0B09u] = simulateErr;
                bus.ioRegs[0x0B0Eu] = simulateBusy ? 0x01u : 0x02u;
                if (simulateErr == 0u && !simulateBusy) {
                    const std::uint8_t addr = static_cast<std::uint8_t>(bus.ioRegs[0x0B05u] & 0xFFu);
                    const std::uint8_t reg = static_cast<std::uint8_t>(bus.ioRegs[0x0B03u] & 0xFFu);
                    const std::uint8_t proto = static_cast<std::uint8_t>(bus.ioRegs[0x0B02u] & 0xFFu);
                    const std::uint16_t dk = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | reg);
                    if (proto == 0x08u) {
                        devBytes[dk] = static_cast<std::uint8_t>(bus.ioRegs[0x0B00u] & 0xFFu);
                    } else if (proto == 0x00u) {
                        bus.ioRegs[0x0B00u] = devBytes[dk];
                    } else if (proto == 0x09u) {
                        devWords[dk] = static_cast<std::uint16_t>(
                            (bus.ioRegs[0x0B00u] & 0xFFu) | ((bus.ioRegs[0x0B01u] & 0xFFu) << 8u));
                    } else if (proto == 0x01u) {
                        const std::uint16_t w = devWords[dk];
                        bus.ioRegs[0x0B00u] = w & 0xFFu;
                        bus.ioRegs[0x0B01u] = (w >> 8u) & 0xFFu;
                    } else if (proto == 0x02u) {
                        bus.ioRegs[0x0B00u] = 0x78u;
                        bus.ioRegs[0x0B01u] = 0x56u;
                        bus.ioRegs[0x0B02u] = 0x34u;
                        bus.ioRegs[0x0B03u] = 0x12u;
                    }
                }
            }
        };

        R84S02bPollLimits lim;
        lim.maxPolls = 5u;
        R84SioLowLevelTransport sioSafe(bus, R84S02bMode::SafeHardwareWrite, lim);
        assert(sioSafe.initialize(true) == 0);
        assert(sioSafe.hwmBase() == 0x0290u);
        assert(sioSafe.smbBase() == 0x0B00u);
        assert(sioCr[0x0B30u] == 0x03u);   // AMD PCI quirk LDN 0x0B CR 0x30 = 0x03
        assert(bus.ioRegs[0x22Du] == 0x03u); // AMD PCI quirk I/O 0x220 + 0x0d = 0x03

        // Write & Read Byte via exact Nuvoton offsets (+0x09 clear, +0x05 addr, +0x03 reg, +0x02 proto, +0x04 |= 0x80, +0x0E == 2).
        assert(sioSafe.writeSioSmbByte(0x50u, 0x12u, 0xABu) == 0);
        assert(sawClear09 && sawAddr05 && sawProto02 && sawStart04);
        assert(bus.ioRegs[0x0B05u] == 0x50u);
        assert(bus.ioRegs[0x0B03u] == 0x12u);
        assert(bus.ioRegs[0x0B02u] == 0x08u);
        assert(bus.ioRegs[0x0B00u] == 0xABu);
        assert((bus.ioRegs[0x0B04u] & 0x80u) != 0u);
        std::uint8_t rdByte = 0u;
        assert(sioSafe.readSioSmbByte(0x50u, 0x12u, rdByte) == 0 && rdByte == 0xABu);

        // Write & Read Word (H07: high byte written to +0x01; BUG-03: protocol 0x09 at +0x02, addr at +0x05).
        assert(sioSafe.writeSioSmbWord(0x50u, 0x10u, 0xCAFEu) == 0);
        assert(bus.ioRegs[0x0B00u] == 0xFEu);
        assert(bus.ioRegs[0x0B01u] == 0xCAu); // HIGH BYTE WRITTEN!
        assert(bus.ioRegs[0x0B02u] == 0x09u); // WrWord protocol at +0x02
        assert(bus.ioRegs[0x0B05u] == 0x50u); // Slave addr at +0x05
        std::uint16_t rdWord = 0u;
        assert(sioSafe.readSioSmbWord(0x50u, 0x10u, rdWord) == 0 && rdWord == 0xCAFEu);

        // Read 4-byte Block (protocol 0x02 at +0x02).
        std::uint32_t rdBlk = 0u;
        assert(sioSafe.readSioSmbBlock4(0x50u, 0x20u, rdBlk) == 0 && rdBlk == 0x12345678u);

        // Error status non-zero at +0x09 -> -EIO!
        simulateErr = 0x04u;
        assert(sioSafe.writeSioSmbByte(0x50u, 0x12u, 0x11u) == -EIO);
        simulateErr = 0u;

        // Stuck busy (+0x0E & 3 != 2) -> -ETIMEDOUT (H10).
        simulateBusy = true;
        assert(sioSafe.writeSioSmbWord(0x50u, 0x10u, 0x1234u) == -ETIMEDOUT);
        simulateBusy = false;

        // FaithfulElfReplay omits high-byte write (H07 witness) while using exact Nuvoton offsets.
        MockLowLevelBus bus2;
        bus2.ioRegs[0x0B01u] = 0x99u; // sentinel
        bus2.onIoWrite = [&](std::uint16_t port, std::uint32_t val) {
            if (port == 0x0B09u && val == 0x3Eu) bus2.ioRegs[0x0B09u] = 0x00u;
            else if (port == 0x0B04u && (val & 0x80u) != 0u) {
                bus2.ioRegs[0x0B09u] = 0x00u;
                bus2.ioRegs[0x0B0Eu] = 0x02u;
            }
        };
        R84SioLowLevelTransport sioReplay(bus2, R84S02bMode::FaithfulElfReplay, lim);
        assert(sioReplay.writeSioSmbWord(0x50u, 0x10u, 0xCAFEu) == 0);
        assert(bus2.ioRegs[0x0B00u] == 0xFEu);
        assert(bus2.ioRegs[0x0B01u] == 0x99u); // high byte untouched in legacy bug!
        assert(bus2.ioRegs[0x0B02u] == 0x09u);
        assert(bus2.ioRegs[0x0B05u] == 0x50u);

        // SA-05 regression: default-constructed POD structs are deterministically zero-initialized.
        const R84SioVoltageReading defVolt;
        assert(defVolt.name == nullptr && defVolt.bank4Reg == 0u && defVolt.mvPerLsb == 0u &&
               defVolt.raw == 0u && defVolt.mv == 0 && !defVolt.nvlOnly);
        const R84SioTempReading defTemp;
        assert(defTemp.name == nullptr && defTemp.bank4Reg == 0u && defTemp.tempC == 0);
        const R84OscClampEcWrite defWrite;
        assert(defWrite.bank == 0u && defWrite.offset == 0u && defWrite.value == 0u);

        // Verify smbCommandTable reflects exact Nuvoton offsets (BUG-03).
        const auto &smbTbl = R84NctSioController::smbCommandTable();
        assert(std::string(smbTbl[0x02].name) == "SMB_PROTOCOL");
        assert(std::string(smbTbl[0x04].name) == "SMB_CTRL_START");
        assert(std::string(smbTbl[0x05].name) == "SMB_SLV_ADDR");
        assert(std::string(smbTbl[0x09].name) == "SMB_ERR_STATUS");
        assert(std::string(smbTbl[0x0E].name) == "SMB_BUSY_STATUS");
    }

    // 2. nct_sio controller: gate 0xA3, 22 voltages + 6 temps + EC[0,0x3b], BLOCK reject, H15 timer.
    {
        MockSioTransport sio;
        MockEcTransport ec;
        R84NctSioController nct(sio, &ec, R84S02bMode::SafeHardwareWrite);
        sio.hwm[0x004Fu] = 0x55u;
        assert(nct.checkEntryGate() == -ENOTSUP);
        sio.hwm[0x004Fu] = 0xA3u;
        assert(nct.checkEntryGate() == 0);

        sio.hwm[0x0480u] = 150u; // VCORE = 150 * 8 = 1200 mV
        sio.hwm[0x048Au] = 100u; // VIN5  = 100 * 16 = 1600 mV
        sio.hwm[0x048Bu] = 110u; // VIN6  = 110 * 16 = 1760 mV
        sio.hwm[0x0471u] = 125u; // VIN10 = 125 * 8 = 1000 mV (NVL)
        sio.hwm[0x0409u] = static_cast<std::uint8_t>(-5); // TSI0 = -5 C
        ec.ram[0x003Bu] = 52u;

        const R84NctSioSnapshot nonNvl = nct.pollTelemetry(false, true, false, true);
        assert(nonNvl.error == 0 && nonNvl.voltages.size() == 17u && nonNvl.temps.size() == 6u);
        assert(nonNvl.hasEcCpuTemp && nonNvl.ecCpuTempC == 52);

        const R84NctSioSnapshot nvl = nct.pollTelemetry(true, false, false, false);
        assert(nvl.error == 0 && nvl.voltages.size() == 22u && !nvl.hasEcCpuTemp);
        assert(nvl.voltages[0].mv == 1200);
        assert(nvl.voltages[10].mv == 1600); // VIN5
        assert(nvl.voltages[11].mv == 1760); // VIN6
        assert(nvl.voltages[17].mv == 1000); // VIN10
        assert(nvl.temps[0].tempC == -5);

        std::string errMsg;
        assert(nct.writeSmb(R84SioSmbProtocol::Block, 0x50u, 0x00u, 0x1234u, &errMsg) == -ENOTSUP);
        assert(sio.wordWriteCalls == 0u);
        nct.startPolling();
        assert(nct.isPollingActive());
        nct.closeAndStopPolling();
        assert(!nct.isPollingActive());
    }

    // 3. peci (BUG-06 exact PECI regs + H05 single-shot write, SIO Bank 0x07 host-ID encoding, H15 timer).
    {
        assert(R84SioPeciTransport::encodeHostIdByte(0x10u) == 0x09u);
        MockSioTransport sio;
        MockEcTransport ec;
        MockClock clk;
        // BUG-06(a): stopEcPeci MUST write EC[1, 0x38] = 0 and leave EC[0, 0x38] untouched!
        ec.ram[0x0038u] = 0xAAu; // Bank 0 sentinel
        ec.ram[0x0138u] = 0x01u; // Bank 1 initially enabled
        // BUG-06(c): GetTemp reads Bank 7 0x31 (lo) & 0x32 (hi), NOT 0x2B/0x2C!
        sio.hwm[0x0709u] = 100u; // TjMax = 100 C
        sio.hwm[0x072Au] = 0x40u;
        sio.hwm[0x072Bu] = 0x00u; // wrong legacy regs deliberately zeroed
        sio.hwm[0x072Cu] = 0x00u;
        sio.hwm[0x0731u] = 0x00u;
        sio.hwm[0x0732u] = 0xFEu; // 0xFE00 = -512 / 64 = -8 C -> 92 C
        // BUG-06(b): FCS_Status reads Bank 7 0x25, NOT 0x24!
        sio.hwm[0x0724u] = 0x11u; // wrong legacy reg sentinel
        sio.hwm[0x0725u] = 0x80u; // real FCS status reg (done)
        R84SioPeciTransport lowPeci(sio, &ec, clk);
        assert(lowPeci.stopEcPeci() == 0);
        assert(ec.ram[0x0138u] == 0x00u); // Bank 1 0x38 cleared to 0!
        assert(ec.ram[0x0038u] == 0xAAu); // Bank 0 0x38 untouched!
        assert(lowPeci.enableVirtualTemp() == 0 && (sio.hwm[0x0704u] & 0x80u) != 0u);
        int tempC = 0;
        assert(lowPeci.getTempC(0x30u, tempC) == 0 && tempC == 92);
        assert(clk.now_ == 5000u); // R16: mandatory 5 ms settling delay on getTempC!
        // Verify Unicorn ELF vector Bank 7 0x31=0xC0, 0x32=0xF3 -> 0xF3C0 (-49 C) -> 51 C (clean PECI 10.6).
        sio.hwm[0x0731u] = 0xC0u;
        sio.hwm[0x0732u] = 0xF3u;
        assert(lowPeci.getTempC(0x30u, tempC) == 0 && tempC == 51);
        assert(clk.now_ == 10000u);
        std::uint8_t fcsByte = 0u;
        assert(lowPeci.readFcsStatus(fcsByte) == 0 && fcsByte == 0x80u);

        // Verify low-level customRead/customWrite Bank 0x07 register writes, WrData[0] host-ID encoding,
        // EAX/EDX, FCS @ 0x25, D-05 reg 0x08 write-order (after 0x0B..), and D05-02 5ms write delay & explicit wrLen.
        sio.hwm[0x072Bu] = 0x78u; sio.hwm[0x072Cu] = 0x56u; sio.hwm[0x072Du] = 0x34u; sio.hwm[0x072Eu] = 0x12u;
        sio.hwm[0x072Fu] = 0xF0u; sio.hwm[0x0730u] = 0xDEu; sio.hwm[0x0731u] = 0xBCu; sio.hwm[0x0732u] = 0x9Au;
        sio.hwmWriteLog.clear();
        const R84PeciReply lowRd = lowPeci.customRead(0x30u, 0xA1u, {0x10u, 0x02u, 0x03u}, 20u);
        assert(lowRd.error == 0 && lowRd.completionCode == 0x40u);
        assert(lowRd.eax == 0x12345678u && lowRd.edx == 0x9ABCDEF0u && lowRd.fcsStatus == 0x80u);
        assert(sio.hwm[0x0707u] == 9u);   // RD_LEN clamped <= 9
        assert(sio.hwm[0x070Bu] == 0x09u); // WrData[0] = ((0x10 >> 1) & 0x7e) | 1
        assert(sio.hwm[0x0701u] == 0x86u); // trigger
        assert(clk.now_ == 96000u);        // 2x 5 ms getTempC + 5 ms + 9 * 9 ms customRead virtual delay
        // D-05: Bank 7 0x08 (cmd) written AFTER payload 0x0B..0x0D and immediately BEFORE 0x01=0x86!
        assert(sio.hwmWriteLog.size() == 8u);
        assert(sio.hwmWriteLog[5].first == 0x070Du); // last payload byte
        assert(sio.hwmWriteLog[6].first == 0x0708u && sio.hwmWriteLog[6].second == 0xA1u);
        assert(sio.hwmWriteLog[7].first == 0x0701u && sio.hwmWriteLog[7].second == 0x86u);

        sio.hwmWriteLog.clear();
        const R84PeciReply lowWr = lowPeci.customWrite(0x30u, 0xA5u, std::vector<std::uint8_t>(16u, 0x20u));
        assert(lowWr.error == 0 && lowWr.fcsStatus == 0x80u && sio.hwm[0x0706u] == 14u); // WR_LEN clamped <= 14
        assert(clk.now_ == 101000u); // D05-02: mandatory 5000 us delay before 0x2A read!
        assert(sio.hwmWriteLog.size() == 17u);
        assert(sio.hwmWriteLog[14].first == 0x0716u); // 12th payload byte
        assert(sio.hwmWriteLog[15].first == 0x0708u && sio.hwmWriteLog[15].second == 0xA5u);
        assert(sio.hwmWriteLog[16].first == 0x0701u && sio.hwmWriteLog[16].second == 0x86u);

        // D05-02: explicit caller wrLen & rdLen honored on customReadWithWrLen / customWriteWithLengths.
        const R84PeciReply expWr = lowPeci.customWriteWithLengths(0x30u, 0xA5u, {0x00u, 0x11u, 0x22u}, 4, 2u);
        assert(expWr.error == 0 && expWr.shotsExecuted == 1u);
        assert(sio.hwm[0x0706u] == 4u && sio.hwm[0x0707u] == 2u);
        assert(clk.now_ == 106000u);
        const R84PeciReply expRd = lowPeci.customReadWithWrLen(0x30u, 0xA1u, {0x00u, 0x11u}, 6, 5u);
        assert(expRd.error == 0 && sio.hwm[0x0706u] == 6u && sio.hwm[0x0707u] == 5u);

        // R16 PECI busy-poll, getTempC sentinels, getDib & CC/FCS validation:
        {
            assert(std::string(R84PeciController::decodeCompletionCode(0x00u)) == "No Response / Unimplemented");
            assert(R84PeciController::completionCodeToErrno(0x40u) == 0);
            assert(R84PeciController::completionCodeToErrno(0x00u) == -ENODEV);
            assert(R84PeciController::completionCodeToErrno(0x80u) == -ETIMEDOUT);
            assert(R84PeciController::completionCodeToErrno(0x81u) == -ETIMEDOUT);
            assert(R84PeciController::completionCodeToErrno(0x82u) == -EAGAIN);
            assert(R84PeciController::completionCodeToErrno(0x90u) == -EINVAL);
            assert(R84PeciController::completionCodeToErrno(0x91u) == -EIO);
            assert(!R84PeciController::hasFcsError(0x00u));
            assert(!R84PeciController::hasFcsError(0x80u));
            assert(R84PeciController::hasFcsError(0x01u));
            assert(R84PeciController::hasFcsError(0x02u));
            assert(R84PeciController::hasFcsError(0x10u));

            MockSioTransport liveSio;
            MockEcTransport liveEc;
            MockClock liveClk;
            unsigned busyPollsLeft = 0u;
            bool allowSelfClear = true;
            liveSio.hwm[0x0701u] = 0x84u; // Real Nuvoton idle: PECI enabled (0x80), GO clear (0x02=0)
            liveSio.hwm[0x0709u] = 100u;  // TjMax = 100 C
            liveSio.hwm[0x0725u] = 0x00u; // Zero FCS errors
            liveSio.onHwmWrite = [&](std::uint8_t bank, std::uint8_t reg, std::uint8_t val) {
                if (bank == 7u && reg == 0x01u && val == 0x86u) {
                    busyPollsLeft = 2u; // Simulate 2 busy reads before GO bit self-clears 0x86 -> 0x84
                }
            };
            liveSio.onHwmRead = [&](std::uint8_t bank, std::uint8_t reg) {
                if (bank == 7u && reg == 0x01u && allowSelfClear && (liveSio.hwm[0x0701u] & 0x02u) != 0u) {
                    if (busyPollsLeft > 0u) {
                        --busyPollsLeft;
                    } else {
                        liveSio.hwm[0x0701u] = 0x84u;
                    }
                }
            };

            R84SioPeciTransport livePeci(liveSio, &liveEc, liveClk);
            R84PeciController liveCtrl(livePeci, R84S02bMode::SafeHardwareWrite);

            // Live W790 golden vector: 0x31=0x92, 0x32=0xF5 (0xF592 = -41.72 C -> 58 C), busy-poll succeeds!
            liveSio.hwm[0x0731u] = 0x92u;
            liveSio.hwm[0x0732u] = 0xF5u;
            int liveTemp = 0;
            assert(liveCtrl.getTempC(0x30u, liveTemp) == 0 && liveTemp == 58);
            assert(liveClk.now_ >= 15000u); // 5ms initial + 2 busy polls * 5ms!

            // getTempC fail-closed sentinels: 0x0000 -> -ENODEV (NEVER bogus 100 C!), 0xFFFF -> -ENODEV,
            // 0x8000..0x8003 -> -EIO, tjMax==0 -> -ENODEV, FCS error -> -EIO.
            liveSio.hwm[0x0731u] = 0x00u; liveSio.hwm[0x0732u] = 0x00u;
            assert(liveCtrl.getTempC(0x30u, liveTemp) == -ENODEV);
            liveSio.hwm[0x0731u] = 0xFFu; liveSio.hwm[0x0732u] = 0xFFu;
            assert(liveCtrl.getTempC(0x30u, liveTemp) == -ENODEV);
            for (std::uint8_t errLo = 0u; errLo <= 3u; ++errLo) {
                liveSio.hwm[0x0731u] = errLo; liveSio.hwm[0x0732u] = 0x80u;
                assert(liveCtrl.getTempC(0x30u, liveTemp) == -EIO);
            }
            liveSio.hwm[0x0731u] = 0x92u; liveSio.hwm[0x0732u] = 0xF5u;
            liveSio.hwm[0x0709u] = 0u; // tjMax == 0
            assert(liveCtrl.getTempC(0x30u, liveTemp) == -ENODEV);
            liveSio.hwm[0x0709u] = 100u;
            liveSio.hwm[0x0725u] = 0x02u; // BadRFCS
            assert(liveCtrl.getTempC(0x30u, liveTemp) == -EIO);
            liveSio.hwm[0x0725u] = 0x00u;

            // getDib: SPR Rev 4.1 (CC=0x00, B7[0x2B]=0x00, B7[0x2C]=0x41 -> eax=0x00004100) -> rc=0!
            liveSio.hwm[0x072Au] = 0x00u;
            for (std::uint8_t r = 0x2Bu; r <= 0x32u; ++r) liveSio.hwm[0x0700u | r] = 0x00u;
            liveSio.hwm[0x072Cu] = 0x41u;
            const R84PeciReply sprDib = liveCtrl.getDib(0x30u);
            assert(sprDib.error == 0 && sprDib.eax == 0x00004100u && sprDib.completionCode == 0x00u);

            // getDib all-zero with CC=0x00 -> -ENODEV; with CC=0x80 -> -ETIMEDOUT; FCS error -> -EIO!
            liveSio.hwm[0x072Cu] = 0x00u;
            const R84PeciReply zeroDib = liveCtrl.getDib(0x30u);
            assert(zeroDib.error == -ENODEV && zeroDib.eax == 0u && zeroDib.edx == 0u && zeroDib.completionCode == 0x00u);
            liveSio.hwm[0x072Au] = 0x80u;
            assert(liveCtrl.getDib(0x30u).error == -ETIMEDOUT);
            liveSio.hwm[0x072Au] = 0x00u;
            liveSio.hwm[0x072Cu] = 0x41u;
            liveSio.hwm[0x0725u] = 0x02u; // BadRFCS
            assert(liveCtrl.getDib(0x30u).error == -EIO);
            liveSio.hwm[0x0725u] = 0x00u;

            // customRead / customWrite CC error mapping (retains completionCode/eax/edx/fcsStatus!).
            liveSio.hwm[0x072Bu] = 0x11u; liveSio.hwm[0x072Cu] = 0x22u;
            struct PeciCcCase {
                std::uint8_t cc;
                int expectedError;
            };
            const PeciCcCase ccCases[] = {
                {static_cast<std::uint8_t>(0x00u), -ENODEV},
                {static_cast<std::uint8_t>(0x80u), -ETIMEDOUT},
                {static_cast<std::uint8_t>(0x81u), -ETIMEDOUT},
                {static_cast<std::uint8_t>(0x82u), -EAGAIN},
                {static_cast<std::uint8_t>(0x90u), -EINVAL},
                {static_cast<std::uint8_t>(0x91u), -EIO}
            };
            for (std::size_t i = 0; i < sizeof(ccCases) / sizeof(ccCases[0]); ++i) {
                liveSio.hwm[0x072Au] = ccCases[i].cc;
                const R84PeciReply rdFail = liveCtrl.customRead(0x30u, 0xA1u, {0x00u, 0x01u}, 5u);
                assert(rdFail.error == ccCases[i].expectedError && rdFail.completionCode == ccCases[i].cc &&
                       rdFail.eax == 0x00002211u && rdFail.shotsExecuted == 1u);
                const R84PeciReply wrFail = liveCtrl.customWrite(0x30u, 0xA5u, {0x00u, 0x01u});
                assert(wrFail.error == ccCases[i].expectedError && wrFail.completionCode == ccCases[i].cc &&
                       wrFail.shotsExecuted == 1u);
            }
            liveSio.hwm[0x072Au] = 0x40u;
            liveSio.hwm[0x0725u] = 0x01u; // BadWFCS
            assert(liveCtrl.customRead(0x30u, 0xA1u, {0x00u, 0x01u}, 5u).error == -EIO);
            assert(liveCtrl.customWrite(0x30u, 0xA5u, {0x00u, 0x01u}).error == -EIO);
            liveSio.hwm[0x0725u] = 0x00u;

            // Stuck busy bit (0x84 -> 0x86 never clears) -> -ETIMEDOUT!
            allowSelfClear = false;
            liveSio.hwm[0x0701u] = 0x84u;
            liveSio.hwm[0x0731u] = 0x92u; liveSio.hwm[0x0732u] = 0xF5u;
            assert(liveCtrl.getTempC(0x30u, liveTemp) == -ETIMEDOUT);
            liveSio.hwm[0x0701u] = 0x84u;
            const R84PeciReply rdTo = liveCtrl.customRead(0x30u, 0xA1u, {0x00u}, 5u);
            assert(rdTo.error == -ETIMEDOUT && rdTo.shotsExecuted == 0u);
        }

        CountingPeciTransport cnt;
        R84PeciController safePeci(cnt, R84S02bMode::SafeHardwareWrite);
        const R84PeciReply wr = safePeci.customWrite(0x30u, 0xA5u, {0x00u, 0x01u});
        assert(wr.error == 0 && wr.shotsExecuted == 1u && cnt.writeCalls == 1u); // H05 STRICTLY SINGLE-SHOT!
        const R84PeciReply rd = safePeci.customRead(0x30u, 0xA1u, {0x00u}, 5u);
        assert(rd.error == 0 && rd.shotsExecuted == 1u && cnt.readCalls == 1u);

        R84PeciController replayPeci(cnt, R84S02bMode::FaithfulElfReplay);
        const R84PeciReply wrReplay = replayPeci.customWrite(0x30u, 0xA5u, {0x00u});
        assert(wrReplay.shotsExecuted == 1u && cnt.writeCalls == 2u); // Write stays single-shot!
        const R84PeciReply rdReplay = replayPeci.customRead(0x30u, 0xA1u, {0x00u}, 5u);
        assert(rdReplay.shotsExecuted == 2u && cnt.readCalls == 3u); // Replay read executes 2x.

        std::vector<std::uint16_t> msrs;
        assert(safePeci.scanSupportedMsrs(0x30u, 0x00A0u, 0x00A6u, msrs) == 0);
        assert(msrs.size() == 2u && msrs[0] == 0x00A2u && msrs[1] == 0x00A5u);

        // Verify all 4 PECI preset groups (Read/Write), FCS decode, address/cmd scanners, and inline bitfield.
        assert(R84PeciController::presetParams(R84PeciPresetGroup::PkgConfig, false).cmd == 0xA1u);
        assert(R84PeciController::presetParams(R84PeciPresetGroup::PkgConfig, true).cmd == 0xA5u);
        assert(R84PeciController::presetParams(R84PeciPresetGroup::IaMsr, false).cmd == 0xB1u);
        assert(R84PeciController::presetParams(R84PeciPresetGroup::IaMsr, true).wrLen == 14u);
        assert(R84PeciController::presetParams(R84PeciPresetGroup::PciConfigLocal, false).cmd == 0xE1u);
        assert(R84PeciController::presetParams(R84PeciPresetGroup::PciConfigLocal, true).cmd == 0xE5u);
        assert(R84PeciController::presetParams(R84PeciPresetGroup::PciConfig, false).cmd == 0x61u);
        assert(R84PeciController::presetParams(R84PeciPresetGroup::PciConfig, true).cmd == 0x65u);
        const R84PeciFcsDecoded fcs = R84PeciController::decodeFcsStatus(0x83u);
        assert(fcs.hostFcsErr && fcs.clientFcsErr && !fcs.busy && fcs.done);
        std::vector<std::uint8_t> validPeciAddrs, validPeciCmds;
        assert(safePeci.scanValidAddresses(validPeciAddrs) == 0 && validPeciAddrs.size() == 1u && validPeciAddrs[0] == 0x30u);
        assert(safePeci.scanValidCommands(0x30u, validPeciCmds) == 0 && validPeciCmds.size() == 2u);
        std::uint32_t peciField = 0u;
        assert(R84PeciController::extractDwordField(0xAABBCCDDu, 8u, 15u, peciField) == 0 && peciField == 0xCCu);

        assert(std::string(R84PeciController::decodeCompletionCode(0x40u)) == "Pass");
        assert(std::string(R84PeciController::decodeCompletionCode(0x91u)) == "Firmware Error");
        safePeci.startPolling();
        safePeci.closeAndStopPolling();
        assert(!safePeci.isPollingActive());
    }

    // 4. sbrmi2 (BUG-03 Nuvoton SIO SMBus map, BUG-04 reg 0x40=0x01 trigger + reg 0x02 bit 1 poll <= 300,
    //            H08 inverted al fix vs FaithfulElfReplay, EC[0,0x28]=0, skip 0x33, 10x retry bound).
    {
        MockLowLevelBus bus;
        MockSioTransport sio;
        sio.cfg[0x0B66u] = 0x0Bu;
        sio.cfg[0x0B67u] = 0x20u;
        R84S02bPollLimits lim;
        lim.maxPolls = 4u;
        R84SioSbRmiTransport lowSb(bus, sio, lim);
        assert(lowSb.initialize() == 0 && lowSb.smbBase() == 0x0B20u);

        // Model real Nuvoton SIO_SB_RMI port map @ 0x0B20..0x0B2F + SB-RMI mailbox registers.
        std::map<std::uint8_t, std::uint8_t> devRegs;
        std::vector<std::pair<std::uint8_t, std::uint8_t>> sbRegWrites;
        std::vector<std::uint8_t> sbRegReads;
        bool autoCompleteMailbox = true;
        devRegs[0x02u] = 0x00u; // Not ready until reg 0x40 = 0x01 trigger!
        devRegs[0x3Fu] = 0x80u; // Left 0x80 to prove mailboxCmd polls 0x02 bit 1, NOT 0x3F bit 7!
        devRegs[0x37u] = 0x00u;
        devRegs[0x31u] = 0x11u;
        devRegs[0x32u] = 0x22u;
        devRegs[0x33u] = 0x33u;
        devRegs[0x34u] = 0x44u;
        bus.onIoWrite = [&](std::uint16_t port, std::uint32_t val) {
            if (port == 0x0B29u && val == 0x3Eu) {
                bus.ioRegs[0x0B29u] = 0x00u; // W1C error clear
            } else if (port == 0x0B24u && (val & 0x80u) != 0u) {
                const std::uint8_t proto = static_cast<std::uint8_t>(bus.ioRegs[0x0B22u] & 0xFFu);
                const std::uint8_t r = static_cast<std::uint8_t>(bus.ioRegs[0x0B23u] & 0xFFu);
                if (proto == 0x00u) { // RdByte
                    assert((bus.ioRegs[0x0B25u] & 0x01u) == 0x01u); // read bit set on slave addr
                    sbRegReads.push_back(r);
                    bus.ioRegs[0x0B20u] = devRegs[r];
                } else if (proto == 0x08u) { // WrByte
                    const std::uint8_t v = static_cast<std::uint8_t>(bus.ioRegs[0x0B20u] & 0xFFu);
                    sbRegWrites.push_back(std::make_pair(r, v));
                    devRegs[r] = v;
                    if (r == 0x40u && v == 0x01u && autoCompleteMailbox) {
                        devRegs[0x02u] = 0x02u; // Set bit 1 ready on trigger 0x40 = 0x01!
                    }
                }
                bus.ioRegs[0x0B29u] = 0x00u;
                bus.ioRegs[0x0B2Eu] = 0x02u; // (st & 3) == 2 done
            }
        };

        const std::array<std::uint8_t, 4> pay = {{1u, 2u, 3u, 4u}};
        const R84SbRmiReply okMb = lowSb.mailboxCmd(0x78u, 0x31u, pay, R84S02bMode::SafeHardwareWrite);
        assert(okMb.error == 0 && okMb.statusCode == 0x00u && okMb.payload.size() == 4u && okMb.payload[0] == 0x11u);
        // Verify exact ELF Wr_sb_rmi_reg write sequence: 0x3F=0x80 -> 0x38=cmd -> 0x39..0x3C -> 0x40=0x01!
        assert(sbRegWrites.size() == 7u);
        assert(sbRegWrites[0].first == 0x3Fu && sbRegWrites[0].second == 0x80u);
        assert(sbRegWrites[1].first == 0x38u && sbRegWrites[1].second == 0x31u);
        assert(sbRegWrites[2].first == 0x39u && sbRegWrites[2].second == 1u);
        assert(sbRegWrites[5].first == 0x3Cu && sbRegWrites[5].second == 4u);
        assert(sbRegWrites[6].first == 0x40u && sbRegWrites[6].second == 0x01u);
        // Verify poll read reg 0x02 (and NEVER reg 0x3F!).
        assert(!sbRegReads.empty() && sbRegReads[0] == 0x02u);
        assert(std::find(sbRegReads.begin(), sbRegReads.end(), 0x3Fu) == sbRegReads.end());

        // D-04 regression: FaithfulElfReplay reads trailing 0x31..0x34 into reply.payload before -EIO / "CMD Aborted".
        sbRegReads.clear();
        const R84SbRmiReply bugMb = lowSb.mailboxCmd(0x78u, 0x31u, pay, R84S02bMode::FaithfulElfReplay);
        assert(bugMb.error == -EIO && bugMb.statusText == "CMD Aborted" && bugMb.legacyInvertedAlTriggered);
        assert(bugMb.payload.size() == 4u && bugMb.payload[0] == 0x11u && bugMb.payload[3] == 0x44u);
        assert(sbRegReads.size() == 6u && sbRegReads[0] == 0x02u && sbRegReads[1] == 0x37u &&
               sbRegReads[2] == 0x31u && sbRegReads[3] == 0x32u && sbRegReads[4] == 0x33u && sbRegReads[5] == 0x34u);

        // Stuck mailbox (reg 0x02 bit 1 stays 0, even when reg 0x3F == 0) -> -ETIMEDOUT (BUG-04 & H10).
        autoCompleteMailbox = false;
        devRegs[0x02u] = 0x00u;
        devRegs[0x3Fu] = 0x00u;
        sbRegReads.clear();
        assert(lowSb.mailboxCmd(0x78u, 0x31u, pay, R84S02bMode::SafeHardwareWrite).error == -ETIMEDOUT);
        assert(sbRegReads.size() == 4u && sbRegReads[0] == 0x02u);

        // Even with maxPolls = 1000, mailbox poll is strictly bounded <= 300 (matching ELF 0x12c).
        R84S02bPollLimits highLim;
        highLim.maxPolls = 1000u;
        R84SioSbRmiTransport lowSbCap(bus, sio, highLim);
        assert(lowSbCap.initialize() == 0);
        sbRegReads.clear();
        assert(lowSbCap.mailboxCmd(0x78u, 0x31u, pay, R84S02bMode::SafeHardwareWrite).error == -ETIMEDOUT);
        assert(sbRegReads.size() == R84SioSbRmiTransport::kMaxMailboxPolls);

        // Process Call 10x retry bound on HW error/timeout (H10) + exact Nuvoton offsets (+0x05 addr, +0x02 proto 0x03, +0x0E poll).
        bus.onIoWrite = [&](std::uint16_t port, std::uint32_t val) {
            if (port == 0x0B29u && val == 0x3Eu) bus.ioRegs[0x0B29u] = 0x00u;
        };
        bus.ioRegs[0x0B29u] = 0x00u;
        bus.ioRegs[0x0B2Eu] = 0x01u; // always busy (not 0x02)
        const R84SbRmiReply pcTimeout = lowSb.processCall(0x78u, 0x73u, {1u, 2u, 3u, 4u, 5u, 6u, 7u});
        assert(pcTimeout.error == -ETIMEDOUT && pcTimeout.attempts == 10u);
        assert(bus.ioRegs[0x0B25u] == 0x78u); // Slave addr at +0x05
        assert(bus.ioRegs[0x0B22u] == 0x03u); // Process Call protocol 0x03 at +0x02

        // D05-03 regression: raw[0] is status (NOT raw[1]); non-zero raw[1] payload OR non-zero protocol
        // status in raw[0] returns immediately in 1 attempt when SMBus HW error (+0x09) == 0;
        // HW error (+0x09 != 0) retries 10x and returns -EIO; short wrData (<4 bytes) still strobes 0x80 (H-02).
        {
            MockLowLevelBus pcBus;
            bool sawStart = false;
            std::uint8_t injectHwErr = 0u;
            std::vector<std::uint32_t> fifoReply = {0x00u, 0xFFu, 0xAAu, 0xBBu, 0xCCu, 1u, 2u, 3u, 4u};
            pcBus.onIoWrite = [&](std::uint16_t port, std::uint32_t val) {
                if (port == 0x0B29u && val == 0x3Eu) pcBus.ioRegs[0x0B29u] = 0x00u;
                else if (port == 0x0B24u && (val & 0x80u) != 0u) {
                    sawStart = true;
                    pcBus.ioRegs[0x0B29u] = injectHwErr;
                    pcBus.ioRegs[0x0B2Eu] = 0x02u;
                    if (injectHwErr == 0u) {
                        pcBus.ioReadQueue[0x0B20u] = fifoReply;
                    }
                }
            };
            R84SioSbRmiTransport pcSb(pcBus, sio, lim);
            assert(pcSb.initialize() == 0);
            // Non-zero raw[1] (0xFF) with raw[0]==0x00 succeeds in 1 attempt!
            const R84SbRmiReply okPc = pcSb.processCall(0x78u, 0x73u, {0x86u, 0u, 0u, 0u, 0u, 0u, 0u});
            assert(okPc.error == 0 && okPc.attempts == 1u && okPc.statusCode == 0x00u &&
                   okPc.statusText == "Success" && okPc.payload.size() == 9u && okPc.payload[1] == 0xFFu);
            // Protocol status 0x40 in raw[0] with clean SMBus HW also returns in 1 attempt (no spurious retry!).
            fifoReply[0] = 0x40u;
            sawStart = false;
            const R84SbRmiReply protoPc = pcSb.processCall(0x78u, 0x72u, {0x01u}); // short wrData (<4) tests H-02 strobe!
            assert(sawStart && protoPc.error == 0 && protoPc.attempts == 1u &&
                   protoPc.statusCode == 0x40u && protoPc.statusText == "Invalid Command");
            // SMBus HW error (+0x09 = 0x04) retries 10x and fails with -EIO.
            injectHwErr = 0x04u;
            const R84SbRmiReply hwErrPc = pcSb.processCall(0x78u, 0x73u, {0x86u, 0u, 0u, 0u, 0u, 0u, 0u});
            assert(hwErrPc.error == -EIO && hwErrPc.attempts == 10u);
        }

        // Controller checks: skip 0x33, EC[0,0x28]=0, toggle_TSI_Agents, all 7 scanners.
        bus.ioRegs[0x0B2Du] = 0xFCu;
        assert(lowSb.toggleTsiAgents(0x03u) == 0 && bus.ioRegs[0x0B2Du] == 0xFFu);
        assert(lowSb.toggleTsiAgents(0x00u) == 0 && bus.ioRegs[0x0B2Du] == 0xFCu);

        MockSbRmiTransport msb;
        MockEcTransport ec;
        R84SbRmiController sbCtrl(msb, &ec, R84S02bMode::SafeHardwareWrite);
        assert(sbCtrl.initialize() == 0 && ec.ram[0x0028u] == 0u);
        const auto &mPresets = R84SbRmiController::mailboxPresets();
        assert(mPresets[1].cmd == 0x31u && mPresets[2].cmd == 0x32u && mPresets[3].cmd == 0x34u);
        const auto &pPresets = R84SbRmiController::processCallPresets();
        assert(pPresets[1].cmd == 0x73u && pPresets[2].op == 0x91u && pPresets[5].wrLen == 0x0Au);
        bool pcieHit = false;
        assert(sbCtrl.probePcieBaseDev(0x78u, {0xAAu, 0u, 0u, 0u, 0u, 0u, 0u}, pcieHit) == 0 && pcieHit);
        std::vector<std::uint8_t> sbAddrs, sbCmds;
        assert(sbCtrl.populateValidAddresses(sbAddrs) == 0 && sbAddrs.size() == 1u && sbAddrs[0] == 0x78u);
        assert(sbCtrl.scanMailboxCommands(0x78u, sbCmds, 0x30u, 0x36u) == 0 && sbCmds.size() == 2u);
        std::vector<std::size_t> hits;
        assert(sbCtrl.scanReadReg(0x78u, {{1u, 2u, 3u, 4u, 5u, 6u, 7u}}, hits) == 0 && hits.size() == 1u);
        assert(sbCtrl.scanCpuid(0x78u, {{1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u}}, hits) == 0 && hits.size() == 1u);
        assert(sbCtrl.scanLoadReg(0x78u, {{1u, 2u, 3u, 4u, 5u, 6u}}, hits) == 0 && hits.size() == 1u);
        assert(sbCtrl.scanWriteReg2Step(0x78u, {{{1u, 2u, 3u}, {1u, 2u, 3u, 4u, 5u, 6u}}}, hits) == 0 && hits.size() == 1u);

        // R16 AMD-only guard on R84SioSbRmiTransport: GenuineIntel -> -ENODEV with 0 IO ops;
        // AuthenticAMD & HygonGenuine allowed!
        {
            MockLowLevelBus intelBus;
            intelBus.onCpuid = [](unsigned, std::uint32_t leaf, std::uint32_t) -> CpuIdReply {
                CpuIdReply r;
                if (leaf == 0u) {
                    r.words[0] = 1u;
                    r.words[1] = 0x756E6547u; // "Genu"
                    r.words[2] = 0x6C65746Eu; // "ntel"
                    r.words[3] = 0x49656E69u; // "ineI"
                }
                return r;
            };
            MockSioTransport guardSio;
            guardSio.cfg[0x0B66u] = 0x0Bu;
            guardSio.cfg[0x0B67u] = 0x20u;
            R84SioSbRmiTransport intelSb(intelBus, guardSio, lim);
            std::uint8_t dummyB = 0u;
            std::vector<std::uint8_t> dummyAddrs;
            assert(intelSb.initialize() == -ENODEV);
            assert(intelSb.toggleTsiAgents(3u) == -ENODEV);
            assert(intelSb.readRegByte(0x78u, 0x01u, dummyB) == -ENODEV);
            assert(intelSb.writeRegByte(0x78u, 0x01u, 0x55u) == -ENODEV);
            assert(intelSb.mailboxCmd(0x78u, 0x31u, pay, R84S02bMode::SafeHardwareWrite).error == -ENODEV);
            assert(intelSb.processCall(0x78u, 0x73u, {0x86u, 0u, 0u, 0u, 0u, 0u, 0u}).error == -ENODEV);
            assert(intelSb.scanValidAddresses(dummyAddrs) == -ENODEV);
            assert(intelBus.ioReadLog.empty() && intelBus.ioWriteLog.empty());

            // HygonGenuine allowed
            intelBus.onCpuid = [](unsigned, std::uint32_t leaf, std::uint32_t) -> CpuIdReply {
                CpuIdReply r;
                if (leaf == 0u) {
                    r.words[0] = 1u;
                    r.words[1] = 0x6F677948u; // "Hygo"
                    r.words[2] = 0x656E6975u; // "uine"
                    r.words[3] = 0x6E65476Eu; // "nGen"
                }
                return r;
            };
            assert(intelSb.initialize() == 0 && intelSb.smbBase() == 0x0B20u);
        }
    }

    ++gTestsPassed;
}

void testGroupBClkGenAndFivr() {
    // 1. clkgen Mode 0 (all 16 div_cal & 18 div_cal_back + commit 1/2).
    const int expectedDivCal[16] = {3, 6, 7, 14, 4, 8, 1, 2, 5, 10, 9, 18, 4, 8, 1, 2};
    for (unsigned c = 0; c < 16u; ++c) assert(R84ClkGenController::divCal(c) == expectedDivCal[c]);
    assert(R84ClkGenController::divCal(16u) == 10);

    const std::uint8_t expectedBack[18] = {6, 7, 0, 4, 8, 1, 2, 5, 10, 9, 9, 9, 9, 3, 9, 9, 9, 11};
    for (int d = 1; d <= 18; ++d) assert(R84ClkGenController::divCalBack(d) == expectedBack[d - 1]);
    assert(R84ClkGenController::divCalBack(99) == 9u);

    MockEcTransport ec;
    R84ClkGenController cg0(ec, false);
    assert(cg0.applyN(1000u, true) == 0);
    assert(ec.ram[0x02C0u] == 1u);
    assert(cg0.applyDiv(10.0, false) == 0);
    assert(ec.ram[0x02C0u] == 2u);
    const R84ClkGenState st0 = cg0.readState();
    assert(st0.error == 0 && nearEq(st0.nValue, 1000.0) && nearEq(st0.divValue, 10.0) && nearEq(st0.bclkMhz, 100.0));

    // Mode 1 (ADL+ EC-I2C 0xd2): gate check, N no-op, 8-byte fractional nibble round-trip.
    R84ClkGenController cg1(ec, true);
    ec.ram[0x0001u] = 0x01u;
    assert(cg1.readState().error == -ENOTSUP);
    ec.ram[0x0001u] = 0x00u;
    bool wasNoOp = false;
    assert(cg1.applyN(1234u, true, &wasNoOp) == 0 && wasNoOp);
    const double targetDiv = 100.0 + 5.0 / 16.0 + 7.0 / 256.0 + 9.0 / 4096.0 + 11.0 / 65536.0;
    assert(cg1.applyDiv(targetDiv, true) == 0);
    const R84ClkGenState st1 = cg1.readState();
    assert(st1.error == 0 && nearEq(st1.nValue, 10000.0) && nearEq(st1.divValue, targetDiv, 1e-6));
    assert(st1.rawAdlBytes[0] == 100u && st1.rawAdlBytes[7] == 5u &&
           st1.rawAdlBytes[6] == 7u && st1.rawAdlBytes[5] == 9u && st1.rawAdlBytes[4] == 11u);

    // 2. fivr_vtargets: 5 Bank-1 domains + 13 Bank-3 ADC pairs (3.125 mV/LSB, << 6 / >> 6).
    R84FivrVTargetsController fivr(ec);
    for (unsigned d = 0; d < 5u; ++d) {
        const double mvNorm = 900.0 + static_cast<double>(d) * 50.0;
        const double mvRst = 800.0 + static_cast<double>(d) * 25.0;
        assert(fivr.applyDomainTarget(static_cast<R84FivrDomain>(d), mvNorm, false) == 0);
        assert(fivr.applyDomainTarget(static_cast<R84FivrDomain>(d), mvRst, true) == 0);
    }
    const auto &adcs = R84FivrVTargetsController::adcChannelSpecs();
    for (std::size_t i = 0; i < adcs.size(); ++i) {
        const std::uint16_t w = R84FivrVTargetsController::encodeVoltageWord(750.0 + static_cast<double>(i) * 31.25);
        ec.ram[static_cast<std::uint16_t>((3u << 8u) | adcs[i].hiReg)] = static_cast<std::uint8_t>(w >> 8u);
        ec.ram[static_cast<std::uint16_t>((3u << 8u) | adcs[i].loReg)] = static_cast<std::uint8_t>(w & 0xFFu);
    }
    const R84FivrSnapshot fsnap = fivr.refresh();
    assert(fsnap.error == 0);
    assert(nearEq(fsnap.domainNormalMv[0], 900.0) && nearEq(fsnap.domainNormalMv[4], 1100.0));
    assert(nearEq(fsnap.domainResetMv[0], 800.0) && nearEq(fsnap.domainResetMv[4], 900.0));
    assert(nearEq(fsnap.adcMv[0], 750.0) && nearEq(fsnap.adcMv[12], 750.0 + 12.0 * 31.25));

    // R16 FIVR Bank-3 0xFFFF sentinel: all 13 ADC pairs == 0xFFFF -> -ENODEV with ZERO writes to EC[1,0x37]!
    {
        MockEcTransport floatEc;
        floatEc.ram[(1u << 8u) | 0x37u] = 0x00u;
        for (std::size_t i = 0; i < adcs.size(); ++i) {
            floatEc.ram[static_cast<std::uint16_t>((3u << 8u) | adcs[i].hiReg)] = 0xFFu;
            floatEc.ram[static_cast<std::uint16_t>((3u << 8u) | adcs[i].loReg)] = 0xFFu;
        }
        floatEc.writeLog.clear();
        R84FivrVTargetsController floatFivr(floatEc);
        const R84FivrSnapshot unpopSnap = floatFivr.refresh();
        assert(unpopSnap.error == -ENODEV);
        assert(floatEc.writeLog.empty()); // STRICT: ZERO writes to EC[1, 0x37]!
        assert(floatEc.ram[(1u << 8u) | 0x37u] == 0x00u);

        assert(floatFivr.applyDomainTarget(R84FivrDomain::Core, 1000.0, false) == -ENODEV);
        assert(floatEc.writeLog.empty()); // STRICT: ZERO EC writes on applyDomainTarget too!

        // Partial 0xFFFF (12 floating, 1 populated) -> still succeeds!
        floatEc.ram[static_cast<std::uint16_t>((3u << 8u) | adcs[0].hiReg)] = 0x50u;
        floatEc.ram[static_cast<std::uint16_t>((3u << 8u) | adcs[0].loReg)] = 0x00u;
        assert(floatFivr.refresh().error == 0);
        assert(floatFivr.applyDomainTarget(R84FivrDomain::Core, 1000.0, false) == 0);
    }

    // Defect #1 regression: huge finite / NaN / +Inf inputs MUST NOT trigger float-cast-overflow UB.
    assert(R84FivrVTargetsController::encodeVoltageWord(1e30) == static_cast<std::uint16_t>(0x3FFu << 6u));
    assert(R84FivrVTargetsController::encodeVoltageWord(std::numeric_limits<double>::infinity()) == 0u);
    assert(R84FivrVTargetsController::encodeVoltageWord(std::numeric_limits<double>::quiet_NaN()) == 0u);
    assert(cg0.applyDiv(std::numeric_limits<double>::quiet_NaN(), true) == -EINVAL);
    assert(cg0.applyDiv(1e30, true) == -EINVAL);

    ++gTestsPassed;
}

void testGroupCLegacyVrmsAndMps2971() {
    // 1. rawvrm_window3 & vrmread_sa & zenithsoc
    MockLegacyVrm vrm;
    vrm.code = 1;
    vrm.type = R84LegacyVrmType::Vrm1405;
    vrm.table.push_back(std::make_pair("VOUT_OV", 10u));
    R84RawVrmSaController raw3(vrm);
    assert(raw3.refresh("OTHER BOARD").error == -ENOTSUP);
    const auto s3 = raw3.refresh("ROG MAXIMUS XII APEX");
    assert(s3.error == 0 && s3.entries.size() == 1u && vrm.readCalls == 1u); // H14 single-pass!
    assert(raw3.writeEntry("ROG MAXIMUS XII APEX", 0u, 22u) == 0 && vrm.table[0].second == 22u);
    assert(nearEq(R84RawVrmSaController::decodeVrm6926VoutStepMv(0x01u), 5.0));
    assert(nearEq(R84RawVrmSaController::decodeVrm6926VoutStepMv(0x02u), 6.25));
    assert(nearEq(R84RawVrmSaController::decodeVrm6926VoutStepMv(0x00u), 10.0));

    const R84VrmTelemetry t1405 = R84VrmReadSaController::computeVrm1405Telemetry(80u, 10u, 45u, 96u, 16u);
    assert(nearEq(t1405.voutMv, 1250.0) && nearEq(t1405.poutW, 12.5) && nearEq(t1405.vinMv, 12000.0) && nearEq(t1405.iinA, 2.0));
    const R84VrmTelemetry t6926 = R84VrmReadSaController::computeVrm6926Telemetry(1200u, -5, 30u, 50u, 1200u, 250u, 32u);
    assert(nearEq(t6926.ioutA, 0.0) && nearEq(t6926.vinMv, 12000.0) && nearEq(t6926.iinA, 2.5));
    // BUG-09 regression: exact ELF vrm132::get_* (0x3be380..0x3be592) 11-bit (& 0x7FF) mask
    // + 0.25 A/LSB (iout), 0.5 W/LSB (pout/pin), 31.25 mV/LSB (vin), 0.125 A/LSB (iin).
    const R84VrmTelemetry t132 = R84VrmReadSaController::computeVrm132Telemetry(
        4000u,
        static_cast<std::uint16_t>(0xF800u | 200u),
        static_cast<std::uint16_t>(0xF800u | 300u),
        static_cast<std::uint16_t>(0xF800u | 48u),
        static_cast<std::uint16_t>(0xF800u | 384u),
        static_cast<std::uint16_t>(0xF800u | 64u),
        static_cast<std::uint16_t>(0xF800u | 192u));
    assert(nearEq(t132.voutMv, 976.0) && nearEq(t132.ioutA, 50.0) && nearEq(t132.poutW, 150.0) &&
           nearEq(t132.tempC, 48.0) && nearEq(t132.vinMv, 12000.0) && nearEq(t132.iinA, 8.0) &&
           nearEq(t132.pinW, 96.0));

    R84VrmReadSaController readSa(vrm);
    readSa.startPolling();
    readSa.closeAndStopPolling();
    assert(!readSa.isPollingActive());

    R84ZenithSocVrmController zenith(vrm);
    assert(zenith.refresh().error == 0 && zenith.writeEntry(0u, 33u) == 0);

    // 2. rawvrm_window4 (IR3520 on PCH 0x76, strictly read-only)
    MockPchSmbus pch;
    MockClock clk;
    pch.bytes[(0x76u << 8u) | 0xFCu] = 0x00u;
    R84Ir3520PchController ir(pch, clk);
    assert(ir.checkEntryGate() == -ENOTSUP);
    pch.bytes[(0x76u << 8u) | 0xFCu] = 0x49u;
    const auto s4 = ir.refresh();
    assert(s4.error == 0 && s4.entries.size() == 84u && clk.now_ >= 100u);
    assert(ir.attemptWrite(0u, 1u) == -EPERM); // H13 read-only enforcement

    // 3. mps2971 (checkvrm()==4, exact LL LUT, VCore 5 mV/LSB, dis_ocp1 & dis_otp with stopec)
    MockEcTransport ec;
    MockEcSmbus ecSmb;
    ec.ram[0x0040u] = 0xFFu;
    R84Mps2971Controller badMps(ec, ecSmb, 3);
    assert(badMps.checkEntryGate() == -ENOTSUP);
    assert(badMps.setLoadline(4) == -ENOTSUP);

    R84Mps2971Controller mps(ec, ecSmb, 4);
    assert(mps.checkEntryGate() == 0);
    const std::array<std::uint8_t, 8> expectedLut = {{0x47u, 0x3Cu, 0x35u, 0x2Bu, 0x20u, 0x15u, 0x0Bu, 0x00u}};
    assert(R84Mps2971Controller::loadlineLut() == expectedLut);

    for (int lvl = 1; lvl <= 8; ++lvl) {
        ecSmb.words[(0x40u << 16u) | (2u << 8u) | 0x09u] = 0xFFFFu;
        ecSmb.words[(0x40u << 16u) | (2u << 8u) | 0x06u] = 0xAB00u;
        assert(mps.setLoadline(lvl) == 0);
        assert(ecSmb.words[(0x40u << 16u) | (2u << 8u) | 0x09u] == 0xFFFBu);
        assert(ecSmb.words[(0x40u << 16u) | (2u << 8u) | 0x06u] == static_cast<std::uint16_t>(0xAB00u | expectedLut[static_cast<std::size_t>(lvl - 1)]));
    }

    assert(mps.setLoadline(0, false) == -EINVAL);
    assert(mps.setLoadline(9, false) == -EINVAL);
    assert(mps.setVcoreMv(0, false) == -EINVAL);
    assert(mps.setVcoreMv(2500, false) == -EINVAL);

    ecSmb.words[(0x40u << 16u) | (0u << 8u) | 0x21u] = 0xFE00u;
    ecSmb.words[(0x40u << 16u) | (0u << 8u) | 0x6Bu] = 0xFFFFu;
    ecSmb.words[(0x40u << 16u) | (2u << 8u) | 0x03u] = 0x1FFFu;
    assert(mps.setVcoreMv(1250) == 0); // 1250 / 5 = 250 = 0xFA
    assert(ecSmb.words[(0x40u << 16u) | (0u << 8u) | 0x21u] == 0xFEFAu);
    assert(ecSmb.words[(0x40u << 16u) | (0u << 8u) | 0x6Bu] == 0xFFC0u);
    assert(ecSmb.words[(0x40u << 16u) | (2u << 8u) | 0x03u] == 0xBFFFu);

    ecSmb.words[(0x40u << 16u) | (0u << 8u) | 0x5Fu] = 0xFFFFu;
    assert(mps.disableOcp() == 0);
    assert(ec.ram[0x0040u] == 0xBFu);
    assert(ecSmb.words[(0x40u << 16u) | (0u << 8u) | 0x5Fu] == 0x9FFFu);

    assert(mps.disableOtp() == 0);
    assert(ecSmb.words[(0x40u << 16u) | (0u << 8u) | 0x51u] == 0x00FFu);
    assert(ecSmb.words[(0x40u << 16u) | (0u << 8u) | 0x4Fu] == 0x00FFu);
    assert(ecSmb.words[(0x40u << 16u) | (0u << 8u) | 0x50u] == 0x0000u);

    ++gTestsPassed;
}

void testGroupDUsbOscFilterAndOscClamp() {
    // 1. USBOSC2 15-band prescaler table boundary tests + 0.8058608 mV/LSB + CSV validator.
    struct BandTest { double rate; std::uint32_t expected; };
    static const BandTest kBands[] = {
        {0.5, 1500000u}, {0.74, 1500000u}, {0.75, 1360000u}, {0.99, 1360000u},
        {1.0, 1020000u}, {1.494, 1020000u}, {1.495, 682000u}, {1.99, 682000u},
        {2.0, 510000u}, {4.99, 510000u}, {5.0, 204000u}, {7.99, 204000u},
        {8.0, 127500u}, {9.99, 127500u}, {10.0, 102000u}, {19.99, 102000u},
        {20.0, 51000u}, {29.99, 51000u}, {30.0, 34000u}, {39.99, 34000u},
        {40.0, 25500u}, {49.99, 25500u}, {50.0, 20400u}, {99.99, 20400u},
        {100.0, 10200u}, {499.99, 10200u}, {500.0, 2040u}, {999.99, 2040u},
        {1000.0, 1020u}, {5000.0, 1020u}
    };
    for (std::size_t i = 0; i < sizeof(kBands) / sizeof(kBands[0]); ++i) {
        assert(R84UsbOscController::prescalerForSampleRate(kBands[i].rate) == kBands[i].expected);
    }
    const auto pkt = R84UsbOscController::buildPrescalerPacket(1000.0);
    assert(pkt[0] == 'b' && pkt[1] == 'p' && pkt[2] == 's' && pkt[3] == 0xFCu && pkt[4] == 0x03u && pkt[5] == 0u && pkt[6] == 0u);
    assert(nearEq(R84UsbOscController::rawAdc12ToMv(4095u), 3300.0, 0.01));

    MockUsbOsc osc;
    R84UsbOscController oscCtrl(osc);
    assert(oscCtrl.probeAndOpen() == -ENODEV); // H03 no exit(0)!
    osc.present = true;
    osc.scriptedSamples = {1100, 1350, 950};
    assert(oscCtrl.probeAndOpen() == 0);
    oscCtrl.setThresholds(1000.0, 1300.0);
    std::vector<int> samples;
    assert(oscCtrl.acquireChannel1(3u, samples) == 0);
    assert(nearEq(oscCtrl.stats().absLowestMv, 950.0) && nearEq(oscCtrl.stats().absHighestMv, 1350.0));
    assert(oscCtrl.stats().belowHitCount == 1u && oscCtrl.stats().aboveHitCount == 1u);
    oscCtrl.clearStats();
    assert(nearEq(oscCtrl.stats().absLowestMv, 3300.0) && nearEq(oscCtrl.stats().absHighestMv, 0.0));

    const auto csv6 = R84UsbOscController::parseCsvDoubles("1,2,3,4,5,6\n7,8,9,10,11,12\n");
    const auto csv1 = R84UsbOscController::parseCsvDoubles("1.5\n2.5\n");
    const auto csv3 = R84UsbOscController::parseCsvDoubles("1,2,3\n");
    assert(R84UsbOscController::validatePlaybackCsv(csv6) == 0);
    assert(R84UsbOscController::validatePlaybackCsv(csv1) == -EINVAL);
    assert(R84UsbOscController::validateCompareCsv(csv6, csv6) == 0);
    assert(R84UsbOscController::validateCompareCsv(csv1, csv1) == 0);
    assert(R84UsbOscController::validateCompareCsv(csv6, csv1) == -EINVAL);
    assert(R84UsbOscController::validateCompareCsv(csv3, csv3) == -EINVAL);
    // F-07 regressions: reject trailing comma in CSV & reject non-finite / non-positive setSampleRate!
    assert(R84UsbOscController::parseCsvDoubles("1,2,3,4,5,6,\n").error == -EINVAL);
    assert(R84UsbOscController::parseCsvDoubles("1,2,3,4,5,6,   \r\n").error == -EINVAL);
    assert(oscCtrl.setSampleRate(250.0) == 0 && nearEq(oscCtrl.stats().mcuSampleRate, 250.0));
    assert(oscCtrl.setSampleRate(std::numeric_limits<double>::quiet_NaN()) == -EINVAL);
    assert(oscCtrl.setSampleRate(std::numeric_limits<double>::infinity()) == -EINVAL);
    assert(oscCtrl.setSampleRate(0.0) == -EINVAL);
    assert(oscCtrl.setSampleRate(-10.0) == -EINVAL);
    assert(nearEq(oscCtrl.stats().mcuSampleRate, 250.0)); // unchanged after rejected calls!

    // 2. filter stub
    R84OscFilterStub filt;
    assert(!filt.setupUiCalled());
    assert(filt.onApplyClicked().title == "Set Filter");

    // 3. osc_clamp2: board gates, top/bottom-3% band math, and 14 EC Bank-1 BE16 writes (Intel 0x80..86 vs AMD 0x92..98).
    assert(R84OscClampController::checkBoardGate("ROG MAXIMUS Z690 APEX"));
    assert(R84OscClampController::checkBoardGate("ROG CROSSHAIR VIII DARK HERO"));
    assert(!R84OscClampController::checkBoardGate("ROG STRIX Z790-A"));
    assert(R84OscClampController::isSupportedAmdSmuPciId(0x1022u, 0x14B5u));
    assert(R84OscClampController::scaledDuration(2, false, true) == 4000);
    assert(R84OscClampController::scaledDuration(2, false, false) == 16000);

    R84OscClampParams p;
    const R84OscClampCurve curve = R84OscClampController::computeVtClampCurve(
        {900.0, 1300.0, 1400.0}, {30.0, 40.0, 50.0},
        {950.0, 1200.0, 1250.0}, {60.0, 80.0, 90.0},
        p, false, false);
    assert(curve.error == 0);
    assert(nearEq(curve.highVMv, 1400.0) && nearEq(curve.lowVMv, 1200.0));
    assert(nearEq(curve.lowTC, 30.0) && nearEq(curve.highTC, 90.0));
    assert(nearEq(curve.ceilHighVmaxMv, 1380.0) && nearEq(curve.ceilLowVmaxMv, 1180.0));
    assert(nearEq(curve.floorHighVminMv, 1280.0) && nearEq(curve.floorLowVminMv, 1080.0));

    MockEcTransport ec;
    std::vector<R84OscClampEcWrite> intelTrace;
    assert(R84OscClampController::applyDynamicVClamp(ec, curve, false, &intelTrace) == 0);
    assert(intelTrace.size() == 14u);
    assert(intelTrace[0].bank == 1u && intelTrace[0].offset == 0x80u && intelTrace[0].value == 0x00u);
    assert(intelTrace[7].bank == 1u && intelTrace[7].offset == 0x80u && intelTrace[7].value == 0x01u);
    // Verify BE16 encoding of ceilHighVmaxMv = 1380.0 / 6.25 = 220 (0x00DC).
    assert(intelTrace[1].offset == 0x81u && intelTrace[1].value == 0x00u);
    assert(intelTrace[2].offset == 0x82u && intelTrace[2].value == 0xDCu);

    std::vector<R84OscClampEcWrite> amdTrace;
    assert(R84OscClampController::applyDynamicVClamp(ec, curve, true, &amdTrace) == 0);
    assert(amdTrace.size() == 14u);
    assert(amdTrace[0].offset == 0x92u && amdTrace[6].offset == 0x98u);
    assert(amdTrace[7].offset == 0x92u && amdTrace[13].offset == 0x98u);

    // Verify Intel ADC fallback (*1.11) vs AMD ADC fallback (*1.0) & curve bounds [0..115].
    const R84OscClampCurve intelAdc = R84OscClampController::computeVtClampCurve(
        {1100.0}, {35.0}, {1000.0}, {85.0}, p, true, false);
    assert(intelAdc.error == 0 && nearEq(intelAdc.highVMv, 1100.0 * 1.11) && nearEq(intelAdc.lowVMv, 1000.0 * 1.11));
    assert(nearEq(intelAdc.ceilingCurveMv[0], intelAdc.ceilHighVmaxMv));
    assert(nearEq(intelAdc.ceilingCurveMv[115], intelAdc.ceilLowVmaxMv));

    // D05-06 regression: SafeHardwareWrite keeps clean double precision while FaithfulElfReplay
    // matches ELF integer truncation; zero margins allowed.
    {
        R84OscClampParams zeroP;
        zeroP.coldTempMarginC = 0.0;
        zeroP.hotTempMarginC = 0.0;
        zeroP.highVoltMarginMv = 0.0;
        zeroP.lowVoltMarginMv = 0.0;
        const R84OscClampCurve safeC = R84OscClampController::computeVtClampCurve(
            {1300.6, 1301.8}, {30.4, 30.8}, {1100.4, 1101.6}, {80.2, 80.9},
            zeroP, false, false, R84S02bMode::SafeHardwareWrite);
        const R84OscClampCurve replayC = R84OscClampController::computeVtClampCurve(
            {1300.6, 1301.8}, {30.4, 30.8}, {1100.4, 1101.6}, {80.2, 80.9},
            zeroP, false, false, R84S02bMode::FaithfulElfReplay);
        assert(safeC.error == 0 && replayC.error == 0);
        assert(nearEq(safeC.highVMv, 1301.8) && nearEq(replayC.highVMv, 1301.0));
        assert(nearEq(safeC.lowVMv, 1100.4) && nearEq(replayC.lowVMv, 1100.0));
    }

    ++gTestsPassed;
}

} // namespace

int main() {
    testRegistryAndAll20Actions();
    testH01FlashEcHardBlockAndOfflineMock();
    testH02SlipstreamEcOfflineAndBounds();
    testH03AndH09GetAcLlAndUsbOsc();
    testH04BiosAndH11EzValues();
    testGroupAEcSmbusAndPchSmbus();
    testGroupANctSioPeciSbRmi();
    testGroupBClkGenAndFivr();
    testGroupCLegacyVrmsAndMps2971();
    testGroupDUsbOscFilterAndOscClamp();
    std::printf("R8.4-S02b core tests PASSED (%d/10 test groups)\n", gTestsPassed);
    return 0;
}
