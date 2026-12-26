// SPDX-License-Identifier: GPL-2.0-only
// R10 Track 3 Lockstep Oracle B: AMD & Intel CPU OC / OCMB / VF / DieSense
//
// Line-oriented batch oracle exercising rebuilt C++ gui/core/ implementations
// against randomized + boundary vectors fed by diff-r10-lockstep-cpu.py.
// Build ONLY into .tmp-codex/tmp/r10-ls-cpu/ with Static Clang (-static -O2)
// and run via .tmp-codex/vm-probe/run_no_popup.py.

#include "../../gui/core/amd_pstates.h"
#include "../../gui/core/r84_s03_amd_oc.h"
#include "../../gui/core/r84_s04a_intel_ctl.h"
#include "../../gui/core/r84_s04b_xoc_pm_tools.h"
#include "../../gui/core/r84_s05_octvb_vf.h"
#include "../../gui/core/r8_hw_transport.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace octool::core;

std::uint64_t f64ToBits(double v) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

double bitsToF64(std::uint64_t bits) {
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

std::uint64_t parseU64(const std::string &s) {
    return static_cast<std::uint64_t>(std::strtoull(s.c_str(), nullptr, 0));
}

std::int64_t parseI64(const std::string &s) {
    return static_cast<std::int64_t>(std::strtoll(s.c_str(), nullptr, 0));
}

std::string hexU32(std::uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08x", static_cast<unsigned>(v));
    return std::string(buf);
}

std::string hexU64(std::uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "0x%016llx", static_cast<unsigned long long>(v));
    return std::string(buf);
}

class VirtualClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        delays_.push_back(us);
        return 0;
    }
    const std::vector<std::uint32_t> &delays() const { return delays_; }
    void reset() {
        now_ = 0;
        delays_.clear();
    }

private:
    std::uint64_t now_ = 0;
    std::vector<std::uint32_t> delays_;
};

struct MsrWriteRec {
    unsigned cpu;
    std::uint32_t reg;
    std::uint64_t value;
};

struct MsrReadRec {
    unsigned cpu;
    std::uint32_t reg;
};

class MockLowLevelBus final : public R8LowLevelBus {
public:
    int checkpoint() const override { return 0; }

    int ioRead(std::uint16_t, int, std::uint32_t &out) override {
        out = 0;
        return 0;
    }

    int ioWrite(std::uint16_t, int, std::uint32_t) override { return 0; }

    int ecRead(std::uint8_t, std::uint8_t &out) override {
        out = 0;
        return 0;
    }

    int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }

    int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
        mmioReads.push_back(phys);
        auto it = mmioRegs.find(phys);
        out = (it != mmioRegs.end()) ? it->second : 0u;
        return 0;
    }

    int memWrite(std::uint64_t phys, int, std::uint64_t value) override {
        mmioWrites.push_back(std::make_pair(phys, value));
        mmioRegs[phys] = value;
        return 0;
    }

    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        out = 0;
        return 0;
    }

    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override {
        return 0;
    }

    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        msrReads.push_back(MsrReadRec{cpu, reg});
        if (reg == 0x150u && !ocmbReadQueue.empty()) {
            out = ocmbReadQueue.front();
            ocmbReadQueue.erase(ocmbReadQueue.begin());
            return 0;
        }
        auto it = msrRegs.find(reg);
        out = (it != msrRegs.end()) ? it->second : 0u;
        return 0;
    }

    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        msrWrites.push_back(MsrWriteRec{cpu, reg, value});
        if (updateMsrOnWrite && reg != 0x150u) {
            msrRegs[reg] = value;
        }
        return 0;
    }

    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override {
        CpuIdReply r;
        r.error = 0;
        return r;
    }

    R8Clock &clock() override { return clock_; }

    VirtualClock clock_;
    bool updateMsrOnWrite = false;
    std::map<std::uint64_t, std::uint64_t> mmioRegs;
    std::vector<std::uint64_t> mmioReads;
    std::vector<std::pair<std::uint64_t, std::uint64_t> > mmioWrites;
    std::map<std::uint32_t, std::uint64_t> msrRegs;
    std::vector<std::uint64_t> ocmbReadQueue;
    std::vector<MsrReadRec> msrReads;
    std::vector<MsrWriteRec> msrWrites;
};

struct EcWriteRec {
    std::uint8_t bank;
    std::uint8_t off;
    std::uint8_t val;
};

class MockEcTransport final : public R8EcTransport {
public:
    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        auto it = ram.find(std::make_pair(bank, offset));
        out = (it != ram.end()) ? it->second : 0u;
        return 0;
    }

    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        writes.push_back(EcWriteRec{bank, offset, value});
        ram[std::make_pair(bank, offset)] = value;
        return 0;
    }

    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        std::uint8_t lo = 0, hi = 0;
        readEcRamByte(bank, offset, lo);
        readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), hi);
        out = static_cast<std::uint16_t>(lo | (static_cast<std::uint16_t>(hi) << 8));
        return 0;
    }

    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xffu));
        writeEcRamByte(bank, static_cast<std::uint8_t>((value >> 8) & 0xffu), 0u);
        return 0;
    }

    int stopEc() override { return 0; }
    int startEc() override { return 0; }

    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *buf, std::size_t len) override {
        if (buf && len > 0) std::memset(buf, 0, len);
        return 0;
    }

    int writeEcI2c(std::uint8_t addr, std::uint8_t reg,
                   const std::uint8_t *buf, std::size_t len) override {
        std::vector<std::uint8_t> payload(buf, buf + len);
        i2cWrites.push_back(std::make_pair(std::make_pair(addr, reg), payload));
        return 0;
    }

    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> ram;
    std::vector<EcWriteRec> writes;
    std::vector<std::pair<std::pair<std::uint8_t, std::uint8_t>, std::vector<std::uint8_t> > > i2cWrites;
};

struct SmbWriteRec {
    std::uint8_t addr;
    std::uint8_t reg;
    std::uint8_t val;
};

struct SmbBlockRec {
    std::uint8_t addr;
    std::uint8_t cmd;
    std::vector<std::uint8_t> data;
};

class MockSmbusTransport final : public R8SmbusI2cTransport {
public:
    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *) override {
        return R8BusProbeStatus::Hit;
    }

    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, R8BusStatus *) override {
        reads.push_back(std::make_pair(address, command));
        auto it = regs.find(std::make_pair(address, command));
        out = (it != regs.end()) ? it->second : 0u;
        return 0;
    }

    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, R8BusStatus *) override {
        writes.push_back(SmbWriteRec{address, command, value});
        regs[std::make_pair(address, command)] = value;
        return 0;
    }

    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *) override {
        out = 0;
        return 0;
    }

    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *) override {
        return 0;
    }

    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *) override {
        for (std::size_t i = 0; i < outLen; ++i) {
            out[i] = (i < blockReadData.size()) ? blockReadData[i] : 0u;
        }
        return 0;
    }

    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *) override {
        std::uint8_t c = (cmd && cmdLen > 0) ? cmd[0] : 0u;
        std::vector<std::uint8_t> payload(data, data + dataLen);
        blockWrites.push_back(SmbBlockRec{address, c, payload});
        return 0;
    }

    int resetController() override { return 0; }

    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> regs;
    std::vector<std::pair<std::uint8_t, std::uint8_t> > reads;
    std::vector<SmbWriteRec> writes;
    std::vector<std::uint8_t> blockReadData;
    std::vector<SmbBlockRec> blockWrites;
};

class MockAmdSmuTransport final : public R8AmdSmuTransport {
public:
    R8AmdSmuReply biosSmuCmd(std::uint8_t cmd, std::uint64_t arg) override {
        biosCalls.push_back(std::make_pair(cmd, arg));
        R8AmdSmuReply r;
        r.smuStatus = 0x01u;
        return r;
    }

    R8AmdSmuReply mp1SmuCmd(std::uint8_t cmd, std::uint32_t arg) override {
        mp1Calls.push_back(std::make_pair(cmd, arg));
        R8AmdSmuReply r;
        r.smuStatus = 0x01u;
        return r;
    }

    R8AmdSmuReply testSmcCmd(std::uint32_t, std::uint32_t, bool) override {
        R8AmdSmuReply r;
        r.smuStatus = 0x01u;
        return r;
    }

    int setOcMode(bool en) override {
        ocModeCalls.push_back(en);
        return 0;
    }

    int setOcVidMv(int mv) override {
        ocVidCalls.push_back(mv);
        return 0;
    }

    int setAllCoreFreqMhz(int) override { return 0; }
    int setPerCcxFreqMhz(int, int) override { return 0; }
    int setPerCoreFreqMhz(int, int, int, int) override { return 0; }
    int setPboFmaxOffset(std::uint32_t) override { return 0; }
    int setCurveOptAllCore(int) override { return 0; }
    int setCurveOptPerCore(int, int, int) override { return 0; }
    int toggleDynamicMem(bool) override { return 0; }
    int flushCacheX3d() override { return 0; }

    std::vector<std::pair<std::uint8_t, std::uint64_t> > biosCalls;
    std::vector<std::pair<std::uint8_t, std::uint32_t> > mp1Calls;
    std::vector<bool> ocModeCalls;
    std::vector<int> ocVidCalls;
};

class NullVrmController final : public R8VrmController {
public:
    R8VrmFamily family() const override { return R8VrmFamily::Unknown; }
    std::uint8_t address() const override { return 0u; }
    int setLoopOrPage(std::uint8_t) override { return 0; }
    R8VrmTransferResult readWord(std::uint16_t) override { return R8VrmTransferResult(); }
    R8VrmTransferResult writeWord(std::uint16_t, std::uint16_t) override { return R8VrmTransferResult(); }
    R8VrmTransferResult readDword(std::uint16_t) override { return R8VrmTransferResult(); }
    R8VrmTransferResult writeDword(std::uint16_t, std::uint32_t) override { return R8VrmTransferResult(); }
    R8VrmTransferResult disableOcp(unsigned) override { return R8VrmTransferResult(); }
    R8VrmTransferResult writeSvidCmd(std::uint8_t, std::uint8_t, std::uint32_t) override {
        return R8VrmTransferResult();
    }
};

void emitMsrWritesJson(std::ostream &os, const std::vector<MsrWriteRec> &writes) {
    os << "[";
    for (std::size_t i = 0; i < writes.size(); ++i) {
        if (i > 0) os << ",";
        const std::uint32_t lo = static_cast<std::uint32_t>(writes[i].value & UINT64_C(0xffffffff));
        const std::uint32_t hi = static_cast<std::uint32_t>((writes[i].value >> 32) & UINT64_C(0xffffffff));
        os << "[" << writes[i].cpu << ",\"" << hexU32(writes[i].reg) << "\",\""
           << hexU32(lo) << "\",\"" << hexU32(hi) << "\"]";
    }
    os << "]";
}

std::vector<std::string> splitTokens(const std::string &line) {
    std::istringstream iss(line);
    std::vector<std::string> out;
    std::string tok;
    while (iss >> tok) out.push_back(tok);
    return out;
}

void handleLine(const std::string &line, std::ostream &os) {
    const std::vector<std::string> tok = splitTokens(line);
    if (tok.empty()) return;
    const std::string &op = tok[0];

    if (op == "PING") {
        os << "{\"ok\":true,\"oracle\":\"r10_oracle_cpu\",\"version\":1}\n";
        return;
    }

    // 1. AMD FCH BCLK Backend 0 Read
    if (op == "FCH_BCLK_RD0" && tok.size() >= 3) {
        MockLowLevelBus bus;
        bus.mmioRegs[UINT64_C(0xfed80e10)] = parseU64(tok[1]);
        const R84S03Mode mode = (parseI64(tok[2]) != 0)
            ? R84S03Mode::FaithfulElfReplay : R84S03Mode::SafeHardwareWrite;
        double mhz = 0.0;
        const int rc = readFchBclk(0, bus, nullptr, mode, mhz);
        os << "{\"rc\":" << rc << ",\"mhz_bits\":\"" << hexU64(f64ToBits(mhz))
           << "\",\"mhz\":" << std::setprecision(17) << mhz << "}\n";
        return;
    }

    // 2. AMD FCH BCLK Backend 0 Write
    if (op == "FCH_BCLK_WR0" && tok.size() >= 6) {
        MockLowLevelBus bus;
        const double target = bitsToF64(parseU64(tok[1]));
        bus.mmioRegs[UINT64_C(0xfed80e08)] = parseU64(tok[2]);
        bus.mmioRegs[UINT64_C(0xfed80e10)] = parseU64(tok[3]);
        bus.mmioRegs[UINT64_C(0xfed80e40)] = parseU64(tok[4]);
        const R84S03Mode mode = (parseI64(tok[5]) != 0)
            ? R84S03Mode::FaithfulElfReplay : R84S03Mode::SafeHardwareWrite;
        const CpuFunctionsStatus st = applyFchBclk(0, target, 100.0, bus, nullptr, nullptr, mode);
        os << "{\"rc\":" << st.error << ",\"mmio_writes\":[";
        for (std::size_t i = 0; i < bus.mmioWrites.size(); ++i) {
            if (i > 0) os << ",";
            os << "[\"" << hexU64(bus.mmioWrites[i].first) << "\",\""
               << hexU32(static_cast<std::uint32_t>(bus.mmioWrites[i].second)) << "\"]";
        }
        os << "]}\n";
        return;
    }

    // 3. AMD FCH BCLK Backend 1 Read (FD0)
    if (op == "FCH_BCLK_RD1" && tok.size() >= 7) {
        MockLowLevelBus bus;
        MockSmbusTransport smb;
        smb.regs[std::make_pair(std::uint8_t(0xd2u), std::uint8_t(0xe0u))] = static_cast<std::uint8_t>(parseU64(tok[1]));
        smb.regs[std::make_pair(std::uint8_t(0xd2u), std::uint8_t(0xe4u))] = static_cast<std::uint8_t>(parseU64(tok[2]));
        smb.regs[std::make_pair(std::uint8_t(0xd2u), std::uint8_t(0xe5u))] = static_cast<std::uint8_t>(parseU64(tok[3]));
        smb.regs[std::make_pair(std::uint8_t(0xd2u), std::uint8_t(0xe6u))] = static_cast<std::uint8_t>(parseU64(tok[4]));
        smb.regs[std::make_pair(std::uint8_t(0xd2u), std::uint8_t(0xe7u))] = static_cast<std::uint8_t>(parseU64(tok[5]));
        const R84S03Mode mode = (parseI64(tok[6]) != 0)
            ? R84S03Mode::FaithfulElfReplay : R84S03Mode::SafeHardwareWrite;
        double mhz = 0.0;
        const int rc = readFchBclk(1, bus, &smb, mode, mhz);
        os << "{\"rc\":" << rc << ",\"mhz_bits\":\"" << hexU64(f64ToBits(mhz))
           << "\",\"mhz\":" << std::setprecision(17) << mhz << ",\"smb_writes\":[";
        for (std::size_t i = 0; i < smb.writes.size(); ++i) {
            if (i > 0) os << ",";
            os << "[" << static_cast<unsigned>(smb.writes[i].addr) << ","
               << static_cast<unsigned>(smb.writes[i].reg) << ","
               << static_cast<unsigned>(smb.writes[i].val) << "]";
        }
        os << "],\"smb_reads\":[";
        for (std::size_t i = 0; i < smb.reads.size(); ++i) {
            if (i > 0) os << ",";
            os << "[" << static_cast<unsigned>(smb.reads[i].first) << ","
               << static_cast<unsigned>(smb.reads[i].second) << "]";
        }
        os << "]}\n";
        return;
    }

    // 4. AMD FCH BCLK Backend 1 Write (FD0)
    if (op == "FCH_BCLK_WR1" && tok.size() >= 3) {
        MockLowLevelBus bus;
        MockEcTransport ec;
        MockSmbusTransport smb;
        const double target = bitsToF64(parseU64(tok[1]));
        const R84S03Mode mode = (parseI64(tok[2]) != 0)
            ? R84S03Mode::FaithfulElfReplay : R84S03Mode::SafeHardwareWrite;
        const CpuFunctionsStatus st = applyFchBclk(1, target, 100.0, bus, &ec, &smb, mode);
        os << "{\"rc\":" << st.error << ",\"smb_writes\":[";
        for (std::size_t i = 0; i < smb.writes.size(); ++i) {
            if (i > 0) os << ",";
            os << "[" << static_cast<unsigned>(smb.writes[i].addr) << ","
               << static_cast<unsigned>(smb.writes[i].reg) << ","
               << static_cast<unsigned>(smb.writes[i].val) << "]";
        }
        os << "],\"smb_blocks\":[";
        for (std::size_t i = 0; i < smb.blockWrites.size(); ++i) {
            if (i > 0) os << ",";
            os << "[" << static_cast<unsigned>(smb.blockWrites[i].addr) << ","
               << static_cast<unsigned>(smb.blockWrites[i].cmd) << ",[";
            for (std::size_t j = 0; j < smb.blockWrites[i].data.size(); ++j) {
                if (j > 0) os << ",";
                os << static_cast<unsigned>(smb.blockWrites[i].data[j]);
            }
            os << "]]";
        }
        os << "]}\n";
        return;
    }

    // 5. AMD FCH BCLK Backend 2 Read (EC SMBus 0xd2:0x10)
    if (op == "FCH_BCLK_RD2" && tok.size() >= 4) {
        MockLowLevelBus bus;
        MockSmbusTransport smb;
        smb.blockReadData.push_back(static_cast<std::uint8_t>(parseU64(tok[1])));
        smb.blockReadData.push_back(static_cast<std::uint8_t>(parseU64(tok[2])));
        const R84S03Mode mode = (parseI64(tok[3]) != 0)
            ? R84S03Mode::FaithfulElfReplay : R84S03Mode::SafeHardwareWrite;
        double mhz = 0.0;
        const int rc = readFchBclk(2, bus, &smb, mode, mhz);
        os << "{\"rc\":" << rc << ",\"mhz_bits\":\"" << hexU64(f64ToBits(mhz))
           << "\",\"mhz\":" << std::setprecision(17) << mhz << "}\n";
        return;
    }

    // 6. AMD FCH BCLK Backend 2 Write (EC RAM Bank 2 0xc3/0xc4 + 0xc0 strobe)
    if (op == "FCH_BCLK_WR2" && tok.size() >= 6) {
        MockLowLevelBus bus;
        MockEcTransport ec;
        MockSmbusTransport smb;
        const double target = bitsToF64(parseU64(tok[1]));
        const double cur = bitsToF64(parseU64(tok[2]));
        ec.ram[std::make_pair(std::uint8_t(2u), std::uint8_t(0xc3u))] = static_cast<std::uint8_t>(parseU64(tok[3]));
        ec.ram[std::make_pair(std::uint8_t(2u), std::uint8_t(0xc4u))] = static_cast<std::uint8_t>(parseU64(tok[4]));
        const R84S03Mode mode = (parseI64(tok[5]) != 0)
            ? R84S03Mode::FaithfulElfReplay : R84S03Mode::SafeHardwareWrite;
        int curN = 0;
        const int nrc = readEcClkgenN(ec, curN);
        const CpuFunctionsStatus st = applyFchBclk(2, target, cur, bus, &ec, &smb, mode);
        os << "{\"rc\":" << st.error << ",\"n_rc\":" << nrc << ",\"cur_n\":" << curN << ",\"ec_writes\":[";
        for (std::size_t i = 0; i < ec.writes.size(); ++i) {
            if (i > 0) os << ",";
            os << "[" << static_cast<unsigned>(ec.writes[i].bank) << ","
               << static_cast<unsigned>(ec.writes[i].off) << ","
               << static_cast<unsigned>(ec.writes[i].val) << "]";
        }
        os << "]}\n";
        return;
    }

    // 7. AMD PState (Zen 5 & Legacy)
    if (op == "AMD_PSTATE" && tok.size() >= 10) {
        MockLowLevelBus bus;
        R8AmdPlatformContext ctx;
        ctx.isAmd = true;
        ctx.logicalCpus = 1u;
        const bool isZen5 = (parseI64(tok[1]) != 0);
        ctx.isGranite = isZen5;
        ctx.isShimada = false;
        ctx.isGpt = false;

        AmdPStateConfig cfg;
        cfg.pstateIndex = static_cast<unsigned>(parseU64(tok[2]));
        cfg.enable = (parseI64(tok[3]) != 0);
        cfg.targetFreqMhz = static_cast<std::uint32_t>(parseU64(tok[4]));
        cfg.vid = static_cast<std::uint8_t>(parseU64(tok[5]));
        cfg.did = static_cast<std::uint8_t>(parseU64(tok[6]));
        cfg.cpbEnable = (parseI64(tok[7]) != 0);

        const std::uint32_t pstateMsr = 0xc0010064u + cfg.pstateIndex;
        bus.msrRegs[pstateMsr] = parseU64(tok[8]);
        bus.msrRegs[0xc0010015u] = parseU64(tok[9]);

        const CpuFunctionsStatus st = applyAmdPState(ctx, cfg, bus);
        std::uint64_t writtenPstate = 0u;
        for (std::size_t i = 0; i < bus.msrWrites.size(); ++i) {
            if (bus.msrWrites[i].reg == pstateMsr) {
                writtenPstate = bus.msrWrites[i].value;
            }
        }
        const PstateValue dec = decodeAmdPstate(isZen5 ? 0x1au : 0x19u, writtenPstate);
        os << "{\"rc\":" << st.error << ",\"msr_writes\":";
        emitMsrWritesJson(os, bus.msrWrites);
        os << ",\"decoded_valid\":" << (dec.validFrequency ? "true" : "false")
           << ",\"decoded_mhz\":" << std::setprecision(17) << dec.frequencyMHz
           << ",\"decoded_fid\":" << dec.frequencyId
           << ",\"decoded_did\":" << dec.dividerId << "}\n";
        return;
    }

    // 8. AMD Strix Halo TDC/THM + PPT/EDC
    if (op == "STRIX_LIMITS" && tok.size() >= 13) {
        R8AmdPlatformContext ctx;
        ctx.isAmd = true;
        ctx.isStrixHalo = (parseI64(tok[1]) != 0);
        ctx.isGpt = (parseI64(tok[2]) != 0);
        ctx.isPhoenix = (parseI64(tok[3]) != 0);
        ctx.isRaphael = (parseI64(tok[4]) != 0);
        ctx.isGranite = false;

        PerCcxOcLimitsRequest req;
        req.hasPpt = (parseI64(tok[5]) != 0);
        req.pptW = static_cast<std::uint32_t>(parseU64(tok[6]));
        req.hasTdc = (parseI64(tok[7]) != 0);
        req.tdcA = static_cast<std::uint32_t>(parseU64(tok[8]));
        req.hasEdc = (parseI64(tok[9]) != 0);
        req.edcA = static_cast<std::uint32_t>(parseU64(tok[10]));
        req.hasThm = (parseI64(tok[11]) != 0);
        req.thmC = static_cast<std::uint32_t>(parseU64(tok[12]));

        MockAmdSmuTransport smu;
        const CpuFunctionsStatus st = applyPerCcxOcLimits(ctx, req, smu);
        os << "{\"rc\":" << st.error << ",\"mp1_calls\":[";
        for (std::size_t i = 0; i < smu.mp1Calls.size(); ++i) {
            if (i > 0) os << ",";
            os << "[" << static_cast<unsigned>(smu.mp1Calls[i].first) << ","
               << static_cast<unsigned long long>(smu.mp1Calls[i].second) << "]";
        }
        os << "]}\n";
        return;
    }

    // 9. AMD Wr_ocvid core delegation & electrical SVI2/SVI3 decoder cross-check
    if (op == "AMD_OCVID" && tok.size() >= 4) {
        const int mv = static_cast<int>(parseI64(tok[1]));
        const bool isSvi3 = (parseI64(tok[2]) != 0);
        const std::uint32_t elfVid = static_cast<std::uint32_t>(parseU64(tok[3]));

        MockAmdSmuTransport smu;
        const CpuFunctionsStatus st = applyOneCoreValid(0, 0, 0, 5000, true, mv, smu);
        const int forwardedMv = smu.ocVidCalls.empty() ? -1 : smu.ocVidCalls.back();

        // Cross-check amd_pstates.cpp SVI2 (1550 - 6.25*vid) / SVI3 (245 + 5*vid) formula
        std::uint64_t rawPstate = (UINT64_C(1) << 63) | (static_cast<std::uint64_t>(elfVid & 0xffu) << 14);
        if (isSvi3 && ((elfVid & 0x100u) != 0u)) {
            rawPstate |= (UINT64_C(1) << 32);
        }
        const PstateElectricalValue elec = decodeAmdPstateElectrical(
            isSvi3 ? 0x17u : 0x19u,
            isSvi3 ? 0xa0u : 0x50u,
            false,
            rawPstate);

        // Also check entry VID constant from applyCcxProfile
        MockAmdSmuTransport smuEntry;
        std::array<int, 16> ccx{};
        ccx[0] = 5000;
        (void)applyCcxProfile(ccx, smuEntry, R84S03Mode::SafeHardwareWrite);
        const int entryVidMv = smuEntry.ocVidCalls.empty() ? -1 : smuEntry.ocVidCalls.front();

        os << "{\"rc\":" << st.error << ",\"forwarded_mv\":" << forwardedMv
           << ",\"entry_vid_mv\":" << entryVidMv
           << ",\"elec_valid\":" << (elec.voltageStatus == PstateElectricalStatus::Valid ? "true" : "false")
           << ",\"elec_vid\":" << elec.vid
           << ",\"elec_mv\":" << std::setprecision(17) << elec.voltageMv << "}\n";
        return;
    }

    // 10. Intel OCMB wrRatio
    if (op == "INTEL_WR_RATIO" && tok.size() >= 6) {
        MockLowLevelBus bus;
        const bool isNvl = (parseI64(tok[1]) != 0);
        const unsigned coreIdx = static_cast<unsigned>(parseU64(tok[2]));
        const std::uint32_t physId = static_cast<std::uint32_t>(parseU64(tok[3]));
        const std::uint8_t ratio = static_cast<std::uint8_t>(parseU64(tok[4]));
        const std::uint32_t initLo = static_cast<std::uint32_t>(parseU64(tok[5]));

        r84_s04a::R8CoreTopology topo;
        topo.logicalCores = coreIdx + 4u;
        topo.physicalCores = coreIdx + 4u;
        topo.physIds.assign(coreIdx + 4u, 0u);
        topo.physIds[coreIdx] = physId;

        bus.msrRegs[0x150u] = static_cast<std::uint64_t>(initLo);
        const int rc = r84_s04a::wrRatio(bus, topo, coreIdx, ratio, isNvl);
        os << "{\"rc\":" << rc << ",\"msr_writes\":";
        emitMsrWritesJson(os, bus.msrWrites);
        os << "}\n";
        return;
    }

    // 11. Intel OCMB rdFusedPcRatio
    if (op == "INTEL_RD_FUSED" && tok.size() >= 5) {
        MockLowLevelBus bus;
        const bool isNvl = (parseI64(tok[1]) != 0);
        const unsigned coreIdx = static_cast<unsigned>(parseU64(tok[2]));
        const std::uint32_t physId = static_cast<std::uint32_t>(parseU64(tok[3]));
        const std::uint32_t initLo = static_cast<std::uint32_t>(parseU64(tok[4]));

        r84_s04a::R8CoreTopology topo;
        topo.logicalCores = coreIdx + 4u;
        topo.physicalCores = coreIdx + 4u;
        topo.physIds.assign(coreIdx + 4u, 0u);
        topo.physIds[coreIdx] = physId;

        bus.msrRegs[0x150u] = static_cast<std::uint64_t>(initLo);
        std::uint8_t outRatio = 0u;
        const int rc = r84_s04a::rdFusedPcRatio(bus, topo, coreIdx, isNvl, outRatio);
        os << "{\"rc\":" << rc << ",\"ratio\":" << static_cast<unsigned>(outRatio)
           << ",\"msr_writes\":";
        emitMsrWritesJson(os, bus.msrWrites);
        os << "}\n";
        return;
    }

    // 12. Intel OCMB MaxVLimit (IntelCtl3Controller::onApplyVLimits + s04b codecs)
    if (op == "INTEL_MAXVLIMIT" && tok.size() >= 4) {
        MockLowLevelBus bus;
        const unsigned dom = static_cast<unsigned>(parseU64(tok[1]));
        const std::uint32_t mv = static_cast<std::uint32_t>(parseU64(tok[2]));
        const std::uint32_t initLo = static_cast<std::uint32_t>(parseU64(tok[3]));

        r84_s04a::R8CoreTopology topo;
        topo.physicalCores = 1u;
        r84_s04a::IntelCtl3Controller ctl3(topo);
        std::array<std::uint32_t, 7> vlims{};
        vlims.fill(0u);
        // Exact ARL VLimit mapping (R10-D0708-05): hwDom {0,1,2,4,6,7} -> vlims[0..5]
        std::size_t slot = 7u;
        if (dom == 0u) slot = 0u;
        else if (dom == 1u) slot = 1u;
        else if (dom == 2u) slot = 2u;
        else if (dom == 4u) slot = 3u;
        else if (dom == 6u) slot = 4u;
        else if (dom == 7u) slot = 5u;
        if (slot < 7u) vlims[slot] = mv;
        bus.msrRegs[0x150u] = static_cast<std::uint64_t>(initLo);

        const r84_s04a::S04aStatus st = ctl3.onApplyVLimits(bus, vlims);
        const std::uint32_t wantGetHi = 0x80000028u | ((dom & 0xffu) << 8);
        const std::uint32_t wantSetHi = 0x80000029u | ((dom & 0xffu) << 8);
        std::uint32_t getHi = 0u, setLo = 0u, setHi = 0u;
        for (std::size_t wi = 0u; wi + 1u < bus.msrWrites.size(); ++wi) {
            const std::uint32_t hi0 = static_cast<std::uint32_t>(bus.msrWrites[wi].value >> 32);
            const std::uint32_t hi1 = static_cast<std::uint32_t>(bus.msrWrites[wi + 1u].value >> 32);
            if (hi0 == wantGetHi && hi1 == wantSetHi) {
                getHi = hi0;
                setLo = static_cast<std::uint32_t>(bus.msrWrites[wi + 1u].value & UINT64_C(0xffffffff));
                setHi = hi1;
                break;
            }
        }
        const std::uint32_t s04bVid = r84_s04b::encodeOcmbVid(static_cast<int>(mv));
        const int s04bDecMv = r84_s04b::decodeOcmbVid(setLo & 0xfffu);
        os << "{\"rc\":" << st.error
           << ",\"get_hi\":\"" << hexU32(getHi) << "\""
           << ",\"set_lo\":\"" << hexU32(setLo) << "\""
           << ",\"set_hi\":\"" << hexU32(setHi) << "\""
           << ",\"s04b_enc_vid\":" << s04bVid
           << ",\"s04b_dec_mv\":" << s04bDecMv << "}\n";
        return;
    }

    // 13. Intel OCMB percoreoverride_en / dis
    if (op == "INTEL_PERCORE_OV" && tok.size() >= 3) {
        MockLowLevelBus bus;
        const bool enable = (parseI64(tok[1]) != 0);
        const std::uint32_t initLo = static_cast<std::uint32_t>(parseU64(tok[2]));
        bus.msrRegs[0x150u] = static_cast<std::uint64_t>(initLo);
        const int rc = s05SetPerCoreOverride(bus, enable);
        os << "{\"rc\":" << rc << ",\"msr_writes\":";
        emitMsrWritesJson(os, bus.msrWrites);
        os << "}\n";
        return;
    }

    // 14. Intel VF S11.0.10 pure codec (enc / dec / inv)
    if (op == "INTEL_VF_CODEC" && tok.size() >= 4) {
        const std::string &sub = tok[1];
        const int variantIdx = static_cast<int>(parseI64(tok[3]));
        VfCodecVariant var = VfCodecVariant::SafeExact;
        if (variantIdx == 1) var = VfCodecVariant::ElfLegacyCoreTrunc;
        else if (variantIdx == 2) var = VfCodecVariant::ElfRoundingWithSub1;
        else if (variantIdx == 3) var = VfCodecVariant::ElfRoundingWithCallerP1;

        if (sub == "enc") {
            const int mv = static_cast<int>(parseI64(tok[2]));
            std::uint32_t lo32 = 0u;
            const int rc = s05EncodeVfOffsetLo32(mv, var, lo32);
            os << "{\"rc\":" << rc << ",\"lo32\":\"" << hexU32(lo32) << "\"}\n";
        } else if (sub == "dec") {
            const std::uint32_t lo32 = static_cast<std::uint32_t>(parseU64(tok[2]));
            const int mv = s05DecodeVfOffsetMv(lo32, var);
            os << "{\"rc\":0,\"mv\":" << mv << "}\n";
        } else if (sub == "inv") {
            const int mag = static_cast<int>(parseI64(tok[2]));
            const int inv = s05ElfInvertBits(mag);
            os << "{\"rc\":0,\"inv\":" << inv << "}\n";
        } else {
            os << "{\"rc\":-22}\n";
        }
        return;
    }

    // 15. Intel VF Point Write (bus-level: core, ring legacy, NVL per-core)
    if (op == "INTEL_VF_WRITE" && tok.size() >= 11) {
        MockLowLevelBus bus;
        const int genIdx = static_cast<int>(parseI64(tok[1]));
        S05IntelGen gen = S05IntelGen::AdlRplRkl;
        if (genIdx == 0) gen = S05IntelGen::LegacyCml;
        else if (genIdx == 2) gen = S05IntelGen::ArrowLake;
        else if (genIdx == 3) gen = S05IntelGen::NovaLake;

        const int domain = static_cast<int>(parseI64(tok[2]));
        const int coreOrTile = static_cast<int>(parseI64(tok[3]));
        const bool perCore = (parseI64(tok[4]) != 0);
        const int row = static_cast<int>(parseI64(tok[5]));
        const int mv = static_cast<int>(parseI64(tok[6]));
        const std::uint32_t cid0 = static_cast<std::uint32_t>(parseU64(tok[7]));
        const std::uint32_t cid1 = static_cast<std::uint32_t>(parseU64(tok[8]));
        const S05ExecutionMode mode = (parseI64(tok[9]) != 0)
            ? S05ExecutionMode::FaithfulElfReplay : S05ExecutionMode::SafeHardwareWrite;
        const bool useLegacyRingApi = (parseI64(tok[10]) != 0);

        const std::vector<std::uint32_t> cids = {cid0, cid1};
        bus.msrRegs[0x150u] = 0u;
        const int rc = useLegacyRingApi
            ? s05WriteVfPointOffsetRingLegacy(bus, gen, row, mv, cid0, mode)
            : s05WriteVfPointOffset(bus, gen, domain, coreOrTile, perCore, row, mv, cids, mode);
        os << "{\"rc\":" << rc << ",\"msr_writes\":";
        emitMsrWritesJson(os, bus.msrWrites);
        os << "}\n";
        return;
    }

    // 16. Intel encodeOcmbVid + decodeOcmbVid + AdlXocController IVR L2/SA RMW
    if (op == "INTEL_OCMB_VID" && tok.size() >= 5) {
        MockLowLevelBus bus;
        NullVrmController vrm;
        const int mv = static_cast<int>(parseI64(tok[1]));
        const std::uint32_t initL2 = static_cast<std::uint32_t>(parseU64(tok[2]));
        const std::uint32_t initSa = static_cast<std::uint32_t>(parseU64(tok[3]));
        const std::uint32_t rawVid = static_cast<std::uint32_t>(parseU64(tok[4]));
        const r84_s04b::ExecutionMode execMode =
            (tok.size() >= 6 && parseI64(tok[5]) != 0)
                ? r84_s04b::ExecutionMode::FaithfulElfReplay
                : r84_s04b::ExecutionMode::SafeHardwareWrite;

        const std::uint32_t enc = r84_s04b::encodeOcmbVid(mv);
        const int dec = r84_s04b::decodeOcmbVid(rawVid);

        r84_s04b::AdlXocController ctl;
        r84_s04b::AdlXocVoltages vSa;
        vSa.applyIvrSa = true;
        vSa.ivrSaMv = mv;
        bus.msrRegs[0x150u] = static_cast<std::uint64_t>(initSa);
        const r84_s04b::ActionStatus stSa = ctl.applyVoltages(
            bus, vrm, vrm, vSa, execMode);

        MockLowLevelBus busL2;
        r84_s04b::AdlXocVoltages vL2;
        vL2.applyIvrL2 = true;
        vL2.ivrL2Mv = mv;
        busL2.msrRegs[0x150u] = static_cast<std::uint64_t>(initL2);
        const r84_s04b::ActionStatus stL2 = ctl.applyVoltages(
            busL2, vrm, vrm, vL2, execMode);

        os << "{\"enc_vid\":" << enc << ",\"dec_mv\":" << dec
           << ",\"rc_sa\":" << stSa.error << ",\"rc_l2\":" << stL2.error
           << ",\"sa_writes\":";
        emitMsrWritesJson(os, bus.msrWrites);
        os << ",\"l2_writes\":";
        emitMsrWritesJson(os, busL2.msrWrites);
        os << "}\n";
        return;
    }

    // 17. Intel NVL Set/Get_OcTurboRatioLimits
    if (op == "INTEL_NVL_TRL" && tok.size() >= 19) {
        MockLowLevelBus bus;
        const bool isEcore = (parseI64(tok[1]) != 0);
        const int cu = static_cast<int>(parseI64(tok[2]));
        std::vector<int> ratios(8, 0);
        std::vector<int> counts(8, 0);
        for (std::size_t i = 0; i < 8; ++i) {
            ratios[i] = static_cast<int>(parseI64(tok[3 + i]));
            counts[i] = static_cast<int>(parseI64(tok[11 + i]));
        }
        bus.msrRegs[0x150u] = 0u;
        const int rc = s05SetNvlOcTurboRatioLimits(bus, isEcore, cu, ratios, counts);

        // Also test Get_OcTurboRatioLimits readback with the same 8 packed values
        MockLowLevelBus busGet;
        for (std::size_t i = 0; i < 8; ++i) {
            const std::uint32_t lo = (static_cast<std::uint32_t>(ratios[i]) & 0xffu) |
                                     ((static_cast<std::uint32_t>(counts[i]) & 0xffu) << 8);
            busGet.ocmbReadQueue.push_back(static_cast<std::uint64_t>(lo));
        }
        std::vector<int> gotR, gotC;
        const int getRc = s05GetNvlOcTurboRatioLimits(busGet, isEcore, cu, gotR, gotC);

        os << "{\"rc\":" << rc << ",\"msr_writes\":";
        emitMsrWritesJson(os, bus.msrWrites);
        os << ",\"get_rc\":" << getRc << ",\"get_writes\":";
        emitMsrWritesJson(os, busGet.msrWrites);
        os << ",\"get_ratios\":[";
        for (std::size_t i = 0; i < gotR.size(); ++i) {
            if (i > 0) os << ",";
            os << gotR[i];
        }
        os << "],\"get_counts\":[";
        for (std::size_t i = 0; i < gotC.size(); ++i) {
            if (i > 0) os << ",";
            os << gotC[i];
        }
        os << "]}\n";
        return;
    }

    // 18. target_diesense::get_load_current
    if (op == "DIESENSE_LOAD" && tok.size() >= 3) {
        const std::size_t nf = static_cast<std::size_t>(parseU64(tok[1]));
        if (tok.size() < 3u + nf) {
            os << "{\"error\":\"bad_args\"}\n";
            return;
        }
        std::vector<double> feats;
        feats.reserve(nf);
        for (std::size_t i = 0; i < nf; ++i) {
            feats.push_back(bitsToF64(parseU64(tok[2 + i])));
        }
        const std::size_t nw = static_cast<std::size_t>(parseU64(tok[2 + nf]));
        std::vector<double> weights;
        weights.reserve(nw);
        for (std::size_t i = 0; i < nw && (3 + nf + i) < tok.size(); ++i) {
            weights.push_back(bitsToF64(parseU64(tok[3 + nf + i])));
        }
        const double val = s05ComputeDieSenseLoadCurrentA(feats, weights);
        os << "{\"val_bits\":\"" << hexU64(f64ToBits(val))
           << "\",\"val\":" << std::setprecision(17) << val << "}\n";
        return;
    }

    // 19. target_diesense::get_cooler
    if (op == "DIESENSE_COOLER" && tok.size() >= 3) {
        const double powerW = bitsToF64(parseU64(tok[1]));
        const std::size_t nf = static_cast<std::size_t>(parseU64(tok[2]));
        std::vector<double> feats;
        feats.reserve(nf);
        for (std::size_t i = 0; i < nf && (3 + i) < tok.size(); ++i) {
            feats.push_back(bitsToF64(parseU64(tok[3 + i])));
        }
        const double val = s05ComputeDieSenseCoolerScore(feats, powerW);
        os << "{\"val_bits\":\"" << hexU64(f64ToBits(val))
           << "\",\"val\":" << std::setprecision(17) << val << "}\n";
        return;
    }

    os << "{\"error\":\"unknown_op\",\"op\":\"" << op << "\"}\n";
}

} // namespace

int main() {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);

    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        handleLine(line, std::cout);
    }
    std::cout.flush();
    return 0;
}
