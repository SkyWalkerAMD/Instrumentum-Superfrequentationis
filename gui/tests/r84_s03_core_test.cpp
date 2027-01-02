// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "board_panel_registry.h"
#include "bounded_json.h"
#include "r84_s03_amd_oc.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace octool::core;

std::uint32_t floatToBits(float f) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(float));
    return bits;
}

class MockClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override { now_ += us; return 0; }
private:
    std::uint64_t now_ = 0;
};

class MockLowLevelBus final : public R8LowLevelBus {
public:
    std::map<std::uint64_t, std::uint32_t> mmio32;
    std::map<std::uint64_t, std::uint64_t> msrs;
    std::map<std::uint32_t, std::uint32_t> pci32;
    std::map<std::uint32_t, CpuIdReply> cpuidLeaves;
    std::function<CpuIdReply(unsigned, std::uint32_t, std::uint32_t)> cpuidFn;
    std::vector<std::pair<unsigned, std::pair<std::uint32_t, std::uint64_t>>> msrWriteLog;
    int failMsrWriteOnCall = -1;
    int msrWriteCalls = 0;
    int totalBusOps = 0;
    std::uint32_t failMsrReadReg = 0u;
    int failMsrReadErr = -EIO;
    int failMmioReadAtOffset = -1;

    static std::uint64_t msrKey(unsigned cpu, std::uint32_t reg) {
        return (static_cast<std::uint64_t>(cpu) << 32) | reg;
    }
    static std::uint32_t pciKey(unsigned b, unsigned d, unsigned f, std::uint16_t off) {
        return (b << 24) | (d << 19) | (f << 16) | off;
    }

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { ++totalBusOps; out = 0; return 0; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { ++totalBusOps; return 0; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { ++totalBusOps; out = 0; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { ++totalBusOps; return 0; }
    int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
        ++totalBusOps;
        if (failMmioReadAtOffset >= 0 && phys == static_cast<std::uint64_t>(failMmioReadAtOffset)) {
            return -EIO;
        }
        const auto it = mmio32.find(phys);
        out = (it != mmio32.end()) ? it->second : 0u;
        return 0;
    }
    int memWrite(std::uint64_t phys, int, std::uint64_t value) override {
        ++totalBusOps;
        mmio32[phys] = static_cast<std::uint32_t>(value & UINT64_C(0xffffffff));
        return 0;
    }
    int pciRead(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t &out) override {
        ++totalBusOps;
        const auto it = pci32.find(pciKey(b, d, f, off));
        out = (it != pci32.end()) ? it->second : 0u;
        return 0;
    }
    int pciWrite(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t val) override {
        ++totalBusOps;
        pci32[pciKey(b, d, f, off)] = val;
        return 0;
    }
    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        ++totalBusOps;
        if (failMsrReadReg != 0u && reg == failMsrReadReg) return failMsrReadErr;
        const auto it = msrs.find(msrKey(cpu, reg));
        out = (it != msrs.end()) ? it->second : 0u;
        return 0;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        ++totalBusOps;
        ++msrWriteCalls;
        if (failMsrWriteOnCall == msrWriteCalls) return -EIO;
        msrs[msrKey(cpu, reg)] = value;
        msrWriteLog.push_back(std::make_pair(cpu, std::make_pair(reg, value)));
        return 0;
    }
    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) override {
        if (cpuidFn) return cpuidFn(cpu, leaf, subleaf);
        const auto it = cpuidLeaves.find(leaf);
        return (it != cpuidLeaves.end()) ? it->second : CpuIdReply();
    }
    R8Clock &clock() override { return clock_; }
private:
    MockClock clock_;
};

class MockEc final : public R8EcTransport {
public:
    struct EcWriteRec {
        std::uint8_t bank;
        std::uint8_t off;
        std::uint8_t val;
    };
    std::map<std::uint16_t, std::uint8_t> ram;
    std::vector<EcWriteRec> writeLog;
    int writeCount = 0;
    int stopCount = 0;
    int startCount = 0;

    static std::uint16_t k(std::uint8_t b, std::uint8_t o) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(b) << 8) | o);
    }
    int readEcRamByte(std::uint8_t b, std::uint8_t o, std::uint8_t &out) override {
        const auto it = ram.find(k(b, o));
        out = (it != ram.end()) ? it->second : 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t b, std::uint8_t o, std::uint8_t v) override {
        ram[k(b, o)] = v;
        writeLog.push_back(EcWriteRec{b, o, v});
        ++writeCount;
        return 0;
    }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0; return 0; }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return 0; }
    int stopEc() override { ++stopCount; return 0; }
    int startEc() override { ++startCount; return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }
};

class MockSmbus final : public R8SmbusI2cTransport {
public:
    struct BlockWriteRec {
        std::uint8_t addr;
        std::uint8_t cmd;
        std::vector<std::uint8_t> data;
    };
    std::map<std::uint16_t, std::uint8_t> regs;
    std::vector<std::uint8_t> blockResp;
    std::map<std::uint8_t, std::vector<std::vector<std::uint8_t>>> addrBlockQueue;
    std::set<std::uint8_t> probeHits; // if empty -> Hit for all addresses
    std::vector<BlockWriteRec> blockWrites;
    int failWrites = 0;
    int writeCount = 0;
    int readCount = 0;
    std::uint8_t lastAddr = 0;
    std::uint8_t lastReg = 0;
    std::uint8_t lastVal = 0;

    static std::uint16_t k(std::uint8_t a, std::uint8_t r) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(a) << 8) | r);
    }
    R8BusProbeStatus probeAddress(std::uint8_t addr, R8BusStatus *) override {
        if (probeHits.empty() || probeHits.count(addr) != 0u) {
            return R8BusProbeStatus::Hit;
        }
        return R8BusProbeStatus::Miss;
    }
    int readByte(std::uint8_t a, std::uint8_t r, std::uint8_t &out, R8BusStatus *) override {
        ++readCount;
        lastAddr = a; lastReg = r;
        const auto it = regs.find(k(a, r));
        out = (it != regs.end()) ? it->second : 0u;
        return 0;
    }
    int writeByte(std::uint8_t a, std::uint8_t r, std::uint8_t v, R8BusStatus *) override {
        if (failWrites) return -EIO;
        ++writeCount;
        lastAddr = a; lastReg = r; lastVal = v;
        regs[k(a, r)] = v;
        return 0;
    }
    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *) override { out = 0; return 0; }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *) override { return 0; }
    int readBlock(std::uint8_t addr, const std::uint8_t *, std::size_t, std::uint8_t *out, std::size_t outLen, R8BusStatus *) override {
        auto qit = addrBlockQueue.find(addr);
        if (qit != addrBlockQueue.end() && !qit->second.empty()) {
            const std::vector<std::uint8_t> front = qit->second.front();
            qit->second.erase(qit->second.begin());
            if (front.size() < outLen) return -EIO;
            for (std::size_t i = 0; i < outLen; ++i) out[i] = front[i];
            return 0;
        }
        if (blockResp.size() < outLen) return -EIO;
        for (std::size_t i = 0; i < outLen; ++i) out[i] = blockResp[i];
        return 0;
    }
    int writeBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen, const std::uint8_t *data, std::size_t dataLen, R8BusStatus *) override {
        if (failWrites) return -EIO;
        const std::uint8_t c0 = (cmd && cmdLen > 0u) ? cmd[0] : 0u;
        std::vector<std::uint8_t> payload;
        for (std::size_t i = 0; i < dataLen; ++i) {
            payload.push_back(data[i]);
            regs[k(addr, static_cast<std::uint8_t>(c0 + i))] = data[i];
        }
        blockWrites.push_back(BlockWriteRec{addr, c0, payload});
        ++writeCount;
        return 0;
    }
    int resetController() override { return 0; }
};

class MockSmu final : public R8AmdSmuTransport {
public:
    std::uint8_t nextSmuStatus = 0x01u;
    std::uint32_t nextData = 42u;
    int transportError = 0;
    int flushError = 0;
    int perCcxErrorAtCall = -1;
    int ocVidError = 0;

    unsigned flushCalls = 0;
    bool ocEnabled = false;
    int ocModeCalls = 0;
    int lastAllCoreMhz = 0;
    int lastOcVidMv = 0;
    std::uint32_t lastFmax = 0;
    bool lastDynamicMem = false;
    std::vector<std::pair<std::uint8_t, std::uint64_t>> biosCmds;
    std::vector<std::pair<std::uint8_t, std::uint32_t>> mp1Cmds;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> testCmds;
    std::vector<std::pair<int, int>> perCcxWrites;
    std::vector<int> allCoreFreqWrites;
    std::vector<std::string> callOrder;
    int perCoreCalls = 0;
    int legacyCoAllCalls = 0;
    int legacyCoPerCoreCalls = 0;

    R8AmdSmuReply biosSmuCmd(std::uint8_t cmd, std::uint64_t arg) override {
        biosCmds.push_back(std::make_pair(cmd, arg));
        callOrder.push_back("bios:" + std::to_string(cmd));
        R8AmdSmuReply r; r.transportError = transportError; r.smuStatus = nextSmuStatus; r.data = nextData; return r;
    }
    R8AmdSmuReply mp1SmuCmd(std::uint8_t cmd, std::uint32_t arg) override {
        mp1Cmds.push_back(std::make_pair(cmd, arg));
        callOrder.push_back("mp1:" + std::to_string(cmd));
        R8AmdSmuReply r; r.transportError = transportError; r.smuStatus = nextSmuStatus; r.data = nextData; return r;
    }
    R8AmdSmuReply testSmcCmd(std::uint32_t arg, std::uint32_t cmd, bool) override {
        testCmds.push_back(std::make_pair(cmd, arg));
        callOrder.push_back("test:" + std::to_string(cmd));
        R8AmdSmuReply r; r.transportError = transportError; r.smuStatus = nextSmuStatus; r.data = nextData; return r;
    }
    int setOcMode(bool enable) override {
        if (transportError != 0) return transportError;
        ocEnabled = enable; ++ocModeCalls;
        callOrder.push_back(enable ? "oc_on" : "oc_off");
        return 0;
    }
    int setOcVidMv(int mv) override {
        if (ocVidError != 0) return ocVidError;
        lastOcVidMv = mv;
        callOrder.push_back("vid:" + std::to_string(mv));
        return 0;
    }
    int setAllCoreFreqMhz(int mhz) override {
        if (transportError != 0) return transportError;
        lastAllCoreMhz = mhz; allCoreFreqWrites.push_back(mhz);
        callOrder.push_back("all_freq:" + std::to_string(mhz));
        return 0;
    }
    int setPerCcxFreqMhz(int ccx, int mhz) override {
        if (perCcxErrorAtCall == static_cast<int>(perCcxWrites.size()) + 1) return -EIO;
        perCcxWrites.push_back(std::make_pair(ccx, mhz));
        callOrder.push_back("ccx" + std::to_string(ccx) + ":" + std::to_string(mhz));
        return 0;
    }
    int setPerCoreFreqMhz(int, int, int, int) override { ++perCoreCalls; return transportError; }
    int setPboFmaxOffset(std::uint32_t offsetMhz) override { lastFmax = offsetMhz; return transportError; }
    int setCurveOptAllCore(int) override { ++legacyCoAllCalls; return transportError; }
    int setCurveOptPerCore(int, int, int) override { ++legacyCoPerCoreCalls; return transportError; }
    int toggleDynamicMem(bool enable) override { lastDynamicMem = enable; return transportError; }
    int flushCacheX3d() override { ++flushCalls; return flushError; }
};

void assertNear(double a, double b, double eps = 1e-6) {
    assert(std::fabs(a - b) <= eps);
}

// ============================================================================
// Group 1: Strix Halo 12-Group PM Table, Gaps, Mutation, & amd_am3 Projection
// ============================================================================
void testStrixHaloPmAndAm3() {
    MockLowLevelBus bus;
    const std::uint64_t base = UINT64_C(0x100000);
    const unsigned numCores = 16u;

    // Populate all 12 groups with unique sentinel values
    auto fillRange = [&](std::uint64_t off, std::size_t count, float startVal) {
        for (std::size_t i = 0; i < count; ++i) {
            bus.mmio32[base + off + i * 4u] = floatToBits(startVal + static_cast<float>(i));
        }
    };
    fillRange(0x000u, 69u, 1000.0f); // Group 1: Power/Thermal Rails
    fillRange(0x114u, 10u, 2000.0f); // Group 2: VDD & CCD Telemetry
    fillRange(0x13cu, 5u,  3000.0f); // Group 3: SOC Telemetry
    fillRange(0x154u, 47u, 4000.0f); // Group 4: Residency/Throttle (16 CCD0 + 16 CCD1 + 15 GFX)
    fillRange(0x2a0u, 24u, 5000.0f); // Group 5: Voltage Limits
    fillRange(0x300u, 31u, 6000.0f); // Group 6: DF PStates & Fabric
    fillRange(0x4e0u, 14u, 7000.0f); // Group 7a: Target Clocks
    fillRange(0x544u, 14u, 7500.0f); // Group 7b: Actual Clocks
    fillRange(0x694u, 8u,  8000.0f); // Group 8: GFX DPM
    fillRange(0x6d4u, 8u,  8500.0f); // Group 9: NPUCLK DPM
    fillRange(0x8f4u, 5u,  9000.0f); // Group 10: Peak/Aggregate
    fillRange(0xb6cu, 9u,  9500.0f); // Group 11: Per-CCX
    fillRange(0xbb0u, 17u * numCores, 10000.0f); // Group 12: Per-Core 17 x 16

    // Poison skipped gaps with -99999.0f to verify gap skipping!
    const float poison = -99999.0f;
    bus.mmio32[base + 0x150u] = floatToBits(poison);
    for (std::uint64_t g = 0x210u; g < 0x2a0u; g += 4u) bus.mmio32[base + g] = floatToBits(poison);
    for (std::uint64_t g = 0x518u; g < 0x544u; g += 4u) bus.mmio32[base + g] = floatToBits(poison);

    R8StrixHaloPmSnapshot snapSafe;
    assert(readStrixHaloPmTable(bus, base, numCores, R84S03Mode::SafeHardwareWrite, snapSafe, 0x00640105u) == 0);
    // Strict calibration guards
    assert(snapSafe.isStrixHalo);
    assert(!snapSafe.same_boot_verified);
    assert(!snapSafe.physical_unit_verified);
    assert(snapSafe.versionStoredInCtor);
    assert(snapSafe.tableVersion == 0x00640105u);

    // Exact group sizes and start/end sentinels
    assert(snapSafe.powerThermalRails.size() == 69u);
    assertNear(snapSafe.powerThermalRails.front(), 1000.0f);
    assertNear(snapSafe.powerThermalRails.back(), 1068.0f);
    assert(snapSafe.vddCcdTelemetry.size() == 10u);
    assertNear(snapSafe.vddCcdTelemetry.front(), 2000.0f);
    assert(snapSafe.socTelemetry.size() == 5u);
    assertNear(snapSafe.socTelemetry.back(), 3004.0f);
    assert(snapSafe.residencyThrottle.size() == 47u);
    assertNear(snapSafe.residencyThrottle.front(), 4000.0f);
    assertNear(snapSafe.residencyThrottle.back(), 4046.0f);
    assert(snapSafe.voltageLimits.size() == 24u);
    assertNear(snapSafe.voltageLimits.front(), 5000.0f);
    assert(snapSafe.dfPstatesFabric.size() == 31u);
    assertNear(snapSafe.dfPstatesFabric.front(), 6000.0f);
    assert(snapSafe.clocksTarget.size() == 14u);
    assertNear(snapSafe.clocksTarget.front(), 7000.0f);
    assert(snapSafe.clocksActual.size() == 14u);
    assertNear(snapSafe.clocksActual.front(), 7500.0f);
    assert(snapSafe.gfxDpm.size() == 8u);
    assertNear(snapSafe.gfxDpm.front(), 8000.0f);
    assert(snapSafe.npuclkDpm.size() == 8u);
    assertNear(snapSafe.npuclkDpm.front(), 8500.0f);
    assert(snapSafe.peakAggregate.size() == 5u);
    assertNear(snapSafe.peakAggregate.front(), 9000.0f);
    assert(snapSafe.perCcx.size() == 9u);
    assertNear(snapSafe.perCcx.front(), 9500.0f);
    assert(snapSafe.perCore.size() == 17u);
    assert(snapSafe.perCore[0].size() == numCores);
    assertNear(snapSafe.perCore[0][0], 10000.0f);
    assertNear(snapSafe.perCore[16][15], 10000.0f + 16.0f * 16.0f + 15.0f);

    // Quirk #14: pm_log_strix_halo_version_not_stored in Replay
    R8StrixHaloPmSnapshot snapReplay;
    assert(readStrixHaloPmTable(bus, base, numCores, R84S03Mode::FaithfulElfReplay, snapReplay, 0x00640105u) == 0);
    assert(!snapReplay.versionStoredInCtor);
    assert(snapReplay.tableVersion == 0u);
    assert(!snapReplay.same_boot_verified);
    assert(!snapReplay.physical_unit_verified);

    // Mutation verification: shifting base by +4 must fail sentinel alignment (hits gap poison!)
    R8StrixHaloPmSnapshot mutated;
    assert(readStrixHaloPmTable(bus, base + 4u, numCores, R84S03Mode::SafeHardwareWrite, mutated, 0u) == 0);
    assert(std::fabs(mutated.socTelemetry.back() - poison) < 1e-3f);
    assert(std::fabs(mutated.powerThermalRails.front() - 1000.0f) > 0.5f);

    // Bounds & transport error checks
    R8StrixHaloPmSnapshot badSnap;
    assert(readStrixHaloPmTable(bus, base, 0u, R84S03Mode::SafeHardwareWrite, badSnap) == -EINVAL);
    assert(readStrixHaloPmTable(bus, base, 300u, R84S03Mode::SafeHardwareWrite, badSnap) == -EINVAL);
    assert(readStrixHaloPmTable(bus, UINT64_C(0xffffffffffffff00), 16u, R84S03Mode::SafeHardwareWrite, badSnap) == -EINVAL);
    bus.failMmioReadAtOffset = static_cast<int>(base + 0x154u);
    assert(readStrixHaloPmTable(bus, base, 16u, R84S03Mode::SafeHardwareWrite, badSnap) == -EIO);
    bus.failMmioReadAtOffset = -1;

    // amd_am3 projection: 6 dual-rail VDD/CCD labels + 32-entry throttle cap (GFX 32..46 excluded)
    const R8AmdAm3View view = projectAmdAm3View(snapSafe);
    assert(view.isDualRailStrixHalo);
    assert(!view.same_boot_verified);
    assert(!view.physical_unit_verified);
    assert(view.railLabels.size() == 6u);
    assert(view.railLabels[0] == "VDD Voltage");
    assert(view.railLabels[1] == "VDD Current");
    assert(view.railLabels[2] == "VDD Power");
    assert(view.railLabels[3] == "CCD Voltage");
    assert(view.railLabels[4] == "CCD Current");
    assert(view.railLabels[5] == "CCD Power");
    assert(view.railValues.size() == 6u);
    assertNear(view.railValues[0], 2001.0f);
    assertNear(view.railValues[3], 2006.0f);
    assert(view.throttleResidencies.size() == 32u);
    assertNear(view.throttleResidencies.front(), 4000.0f);
    assertNear(view.throttleResidencies.back(), 4031.0f);

    // Non-Strix Halo single-rail projection
    R8StrixHaloPmSnapshot nonSh = snapSafe;
    nonSh.isStrixHalo = false;
    const R8AmdAm3View nonShView = projectAmdAm3View(nonSh);
    assert(!nonShView.isDualRailStrixHalo);
    assert(nonShView.railLabels.size() == 3u);
    assert(nonShView.railLabels[0] == "Core Voltage");
    assert(nonShView.throttleResidencies.size() == 32u);
}

// ============================================================================
// Group 2: Platform Detection, MainWindow Launch Guards & Flush Bounds
// ============================================================================
void testPlatformDetectionAndMainWindow() {
    MockLowLevelBus bus;
    R8AmdPlatformContext ctx;

    // Strix Halo 1022:1507 -> isStrixHalo && isGpt
    bus.pci32[MockLowLevelBus::pciKey(0, 0, 0, 0)] = (0x1507u << 16) | 0x1022u;
    assert(detectAmdPlatformContext(bus, ctx) == 0);
    assert(ctx.isAmd && ctx.isStrixHalo && ctx.isGpt && !ctx.isTr5);

    // TR5 1022:14a4 -> isRaphael && isTr5
    bus.pci32[MockLowLevelBus::pciKey(0, 0, 0, 0)] = (0x14a4u << 16) | 0x1022u;
    assert(detectAmdPlatformContext(bus, ctx) == 0);
    assert(ctx.isAmd && ctx.isRaphael && ctx.isTr5);

    // Raphael 1022:14d8 -> isRaphael && !isTr5
    bus.pci32[MockLowLevelBus::pciKey(0, 0, 0, 0)] = (0x14d8u << 16) | 0x1022u;
    assert(detectAmdPlatformContext(bus, ctx) == 0);
    assert(ctx.isAmd && ctx.isRaphael && !ctx.isTr5);

    // Non-AMD 8086:a700 -> MainWindow leak audit (Quirk #15: mw_prealloc_leak_{bycore,slip,xfr})
    bus.pci32[MockLowLevelBus::pciKey(0, 0, 0, 0)] = (0xa700u << 16) | 0x8086u;
    assert(detectAmdPlatformContext(bus, ctx) == 0);
    assert(!ctx.isAmd);

    const char *const kHiddenLeakActions[] = {
        "actionAMD_By_Core_Use", "actionAMD_OC_Slipper", "actionAMD_XFR_Simulator"
    };
    for (std::size_t i = 0; i < 3u; ++i) {
        const auto safeRes = evaluateMainWindowS03Launch(ctx, kHiddenLeakActions[i], R84S03Mode::SafeHardwareWrite);
        assert(safeRes.error == -ENOTSUP && !safeRes.launched && !safeRes.preallocLeakWitnessed);
        const auto replayRes = evaluateMainWindowS03Launch(ctx, kHiddenLeakActions[i], R84S03Mode::FaithfulElfReplay);
        assert(replayRes.error == -ENOTSUP && !replayRes.launched && replayRes.preallocLeakWitnessed);
    }

    // Monitor dispatch: TR5 > 16C -> amd_am4, else amd_am3
    R8AmdPlatformContext tr5Ctx;
    tr5Ctx.isAmd = true; tr5Ctx.isTr5 = true; tr5Ctx.physicalCores = 32u;
    assert(evaluateMainWindowS03Launch(tr5Ctx, "actionAMD_Monitor", R84S03Mode::SafeHardwareWrite).targetPanel == "amd_am4");
    tr5Ctx.physicalCores = 16u;
    assert(evaluateMainWindowS03Launch(tr5Ctx, "actionAMD_Monitor", R84S03Mode::SafeHardwareWrite).targetPanel == "amd_am3");

    // Quirk #1: flush_cache_x3d_unchecked_malloc bounded safe helper
    std::int32_t sum = 0;
    assert(flushCacheX3dBounded(0u, R84S03Mode::SafeHardwareWrite, sum) == -EINVAL);
    assert(flushCacheX3dBounded(100000000u, R84S03Mode::SafeHardwareWrite, sum) == -ENOMEM);
    assert(flushCacheX3dBounded(256u, R84S03Mode::SafeHardwareWrite, sum) == 0);
}

// ============================================================================
// Group 3: cpufunctions -- All 16 Perf Bias Presets & All R8 Diffs
// ============================================================================
void testCpuFunctionsAllR8Diffs() {
    MockLowLevelBus bus;
    MockSmu smu;

    // SMN Command list filtering (R8 removes GfxVidMargin, adds Strix Halo TDC VDD 0x38)
    const std::vector<std::string> rawCmds = {
        "BIOSSMC_MSG_TestMessage", "BIOSSMC_MSG_SetGfxVidMargin",
        "BIOSSMC_MSG_ForceGfxVidMargin", "BIOSSMC_MSG_SetPPTLimit"
    };
    const std::vector<std::string> filtered = buildCpuFunctionsSmnCmdList(rawCmds);
    assert(filtered.size() == 3u);
    assert(filtered[0] == "BIOSSMC_MSG_TestMessage");
    assert(filtered[1] == "BIOSSMC_MSG_SetPPTLimit");
    assert(filtered[2] == "Strix Halo TDC VDD 0x38");

    // R8 Perf Bias: NEW AIDA (0xC00110E9 / 0xC00110EA across all logical CPUs)
    R8AmdPlatformContext ctx;
    ctx.isStrixHalo = true;
    ctx.isGpt = true;
    ctx.logicalCpus = 4u;
    auto st = applyPerfBiasPreset(ctx, PerfBiasPreset::Aida, bus, smu, R84S03Mode::SafeHardwareWrite);
    assert(st.error == 0);
    assert(smu.flushCalls == 0u);
    assert(bus.msrWriteLog.size() == 8u); // 2 MSRs x 4 CPUs
    assert(bus.msrWriteLog[0].second.first == 0xc00110e9u);
    assert(bus.msrWriteLog[0].second.second == UINT64_C(0x0000006085010000));
    assert(bus.msrWriteLog[1].second.first == 0xc00110eau);
    assert(bus.msrWriteLog[1].second.second == UINT64_C(0x000030640000002e));

    // R8 Perf Bias: NEW 7 Zip 8-Dimm (flush_cache_x3d x2; skips 0xC001102d when !isShimada -> 12 MSRs/CPU)
    bus.msrWriteLog.clear();
    smu.flushCalls = 0u;
    st = applyPerfBiasPreset(ctx, PerfBiasPreset::SevenZip8Dimm, bus, smu, R84S03Mode::SafeHardwareWrite);
    assert(st.error == 0);
    assert(smu.flushCalls == 2u);
    assert(bus.msrWriteLog.size() == 12u * 4u);
    assert(bus.msrWriteLog[0].second.first == 0xc0011020u);
    assert(bus.msrWriteLog[0].second.second == UINT64_C(0x4001400000000000));
    assert(bus.msrWriteLog[5].second.first == 0xc0011029u);
    assert(bus.msrWriteLog[5].second.second == UINT64_C(0x8080010300e08003));
    assert(bus.msrWriteLog[6].second.first == 0xc001102au);
    assert(bus.msrWriteLog[6].second.second == UINT64_C(0x0000000000c08080));
    for (std::size_t i = 0; i < bus.msrWriteLog.size(); ++i) {
        assert(bus.msrWriteLog[i].second.first != 0xc001102du); // skipped when !isShimada
    }

    // R8 Perf Bias: Zen5 Defaults includes 0xC00110E9/EA; Shimada WRITES 0xC001102d on 8 inline bench presets
    bool needsFlush = false;
    const auto zen5Def = perfBiasMsrSequence(ctx, PerfBiasPreset::Defaults, needsFlush);
    assert(!needsFlush && zen5Def.size() == 15u);
    assert(zen5Def[13].msr == 0xc00110e9u && zen5Def[13].value == UINT64_C(0x0000023304ce0002));
    assert(zen5Def[14].msr == 0xc00110eau && zen5Def[14].value == UINT64_C(0x0000107400650053));

    R8AmdPlatformContext shimadaCtx = ctx;
    shimadaCtx.isShimada = true;
    shimadaCtx.logicalCpus = 2u;
    bus.msrWriteLog.clear();
    smu.flushCalls = 0u;
    st = applyPerfBiasPreset(shimadaCtx, PerfBiasPreset::SevenZip8Dimm, bus, smu, R84S03Mode::SafeHardwareWrite);
    assert(st.error == 0 && smu.flushCalls == 2u);
    assert(bus.msrWriteLog.size() == 13u * 2u); // 0xC001102d WRITTEN on Shimada!
    assert(bus.msrWriteLog[9].second.first == 0xc001102du);
    assert(bus.msrWriteLog[9].second.second == UINT64_C(0x0000102c10100030));

    // Standalone helpers Wukong & Cyberpunk write 0xC001102d unconditionally even when !isShimada
    bus.msrWriteLog.clear();
    ctx.logicalCpus = 1u;
    st = applyPerfBiasPreset(ctx, PerfBiasPreset::Wukong, bus, smu, R84S03Mode::SafeHardwareWrite);
    assert(st.error == 0 && bus.msrWriteLog.size() == 14u);
    bool wrote102d = false;
    for (std::size_t i = 0; i < bus.msrWriteLog.size(); ++i) {
        if (bus.msrWriteLog[i].second.first == 0xc001102du) wrote102d = true;
    }
    assert(wrote102d);

    // Exercise ALL 16 Perf Bias presets cleanly
    const PerfBiasPreset kAll16[] = {
        PerfBiasPreset::Defaults, PerfBiasPreset::Aida, PerfBiasPreset::CinebenchGentle,
        PerfBiasPreset::CinebenchAggressive, PerfBiasPreset::GeekBench3, PerfBiasPreset::FinalFantasy14,
        PerfBiasPreset::Wukong, PerfBiasPreset::Cyberpunk, PerfBiasPreset::GpuPi,
        PerfBiasPreset::YCruncher25B4Dimm, PerfBiasPreset::YCruncher25B8Dimm,
        PerfBiasPreset::SevenZip4Dimm, PerfBiasPreset::SevenZip8Dimm,
        PerfBiasPreset::ThreeDMarkCpu, PerfBiasPreset::YCruncher1B8Dimm, PerfBiasPreset::YCruncher1B4Dimm
    };
    ctx.logicalCpus = 1u;
    for (std::size_t i = 0; i < 16u; ++i) {
        bus.msrWriteLog.clear();
        st = applyPerfBiasPreset(ctx, kAll16[i], bus, smu, R84S03Mode::SafeHardwareWrite);
        assert(st.error == 0 && !bus.msrWriteLog.empty());
    }

    // Fault injection on msrWrite aborts cleanly
    bus.msrWriteCalls = 0;
    bus.failMsrWriteOnCall = 2;
    st = applyPerfBiasPreset(ctx, PerfBiasPreset::Aida, bus, smu, R84S03Mode::SafeHardwareWrite);
    assert(st.error == -EIO);
    bus.failMsrWriteOnCall = -1;

    // R8 Per CCX OC (D06-BUG-4 + Delta-46 #18): exact ELF 0x76f140 scaling & Strix Halo dual-branch
    // 1. Strix Halo TDC: *1000 scaling, MP1(0x38) + FALL THROUGH to 0x39 & 0x3a!
    smu.mp1Cmds.clear();
    st = applyPerCcxOcTdcThm(ctx, false, 120u, smu);
    assert(st.error == 0 && smu.mp1Cmds.size() == 3u);
    assert(smu.mp1Cmds[0].first == 0x38u && smu.mp1Cmds[0].second == 120000u);
    assert(smu.mp1Cmds[1].first == 0x39u && smu.mp1Cmds[1].second == 120000u);
    assert(smu.mp1Cmds[2].first == 0x3au && smu.mp1Cmds[2].second == 120000u);
    // 2. Strix Halo THM: unscaled, ALWAYS sends MP1(0x37), skips ONLY 0x38!
    smu.mp1Cmds.clear();
    st = applyPerCcxOcTdcThm(ctx, true, 95u, smu);
    assert(st.error == 0 && smu.mp1Cmds.size() == 1u);
    assert(smu.mp1Cmds[0].first == 0x37u && smu.mp1Cmds[0].second == 95u);
    // 3. Non-Strix GPT / Phoenix THM: sends BOTH 0x37 AND 0x38; TDC sends 0x39 & 0x3a!
    R8AmdPlatformContext gptOnlyCtx;
    gptOnlyCtx.isGpt = true;
    smu.mp1Cmds.clear();
    st = applyPerCcxOcTdcThm(gptOnlyCtx, true, 95u, smu);
    assert(st.error == 0 && smu.mp1Cmds.size() == 2u);
    assert(smu.mp1Cmds[0].first == 0x37u && smu.mp1Cmds[0].second == 95u);
    assert(smu.mp1Cmds[1].first == 0x38u && smu.mp1Cmds[1].second == 95u);
    smu.mp1Cmds.clear();
    st = applyPerCcxOcTdcThm(gptOnlyCtx, false, 100u, smu);
    assert(st.error == 0 && smu.mp1Cmds.size() == 2u);
    assert(smu.mp1Cmds[0].first == 0x39u && smu.mp1Cmds[0].second == 100000u);
    assert(smu.mp1Cmds[1].first == 0x3au && smu.mp1Cmds[1].second == 100000u);
    // 4. Phoenix (f88) & AM5 (f89) & legacy AM4 paths + full 4-field applyPerCcxOcLimits
    R8AmdPlatformContext phxCtx; phxCtx.isPhoenix = true;
    smu.mp1Cmds.clear();
    assert(applyPerCcxOcTdcThm(phxCtx, true, 90u, smu).error == 0 && smu.mp1Cmds.size() == 2u);
    assert(smu.mp1Cmds[0].first == 0x37u && smu.mp1Cmds[1].first == 0x38u);
    R8AmdPlatformContext am5Ctx; am5Ctx.isRaphael = true;
    smu.mp1Cmds.clear();
    assert(applyPerCcxOcTdcThm(am5Ctx, false, 110u, smu).error == 0 && smu.mp1Cmds.size() == 1u);
    assert(smu.mp1Cmds[0].first == 0x57u && smu.mp1Cmds[0].second == 110000u);
    smu.mp1Cmds.clear();
    assert(applyPerCcxOcTdcThm(am5Ctx, true, 85u, smu).error == 0 && smu.mp1Cmds.size() == 1u);
    assert(smu.mp1Cmds[0].first == 0x59u && smu.mp1Cmds[0].second == 85u);
    R8AmdPlatformContext legacyCtx;
    smu.mp1Cmds.clear();
    assert(applyPerCcxOcTdcThm(legacyCtx, false, 110u, smu).error == 0 && smu.mp1Cmds[0].first == 0x54u);
    smu.mp1Cmds.clear();
    assert(applyPerCcxOcTdcThm(legacyCtx, true, 85u, smu).error == 0 && smu.mp1Cmds[0].first == 0x56u);

    PerCcxOcLimitsRequest limReq;
    limReq.hasPpt = true; limReq.pptW = 200u;
    limReq.hasTdc = true; limReq.tdcA = 150u;
    limReq.hasEdc = true; limReq.edcA = 180u;
    limReq.hasThm = true; limReq.thmC = 95u;
    smu.mp1Cmds.clear();
    st = applyPerCcxOcLimits(ctx, limReq, smu);
    assert(st.error == 0 && smu.mp1Cmds.size() == 10u); // 4 PPT + 3 TDC + 2 EDC + 1 THM
    assert(smu.mp1Cmds[0].first == 0x31u && smu.mp1Cmds[0].second == 200000u);
    assert(smu.mp1Cmds[3].first == 0x34u && smu.mp1Cmds[3].second == 200000u);
    assert(smu.mp1Cmds[4].first == 0x38u && smu.mp1Cmds[4].second == 150000u);
    assert(smu.mp1Cmds[5].first == 0x39u && smu.mp1Cmds[5].second == 150000u);
    assert(smu.mp1Cmds[6].first == 0x3au && smu.mp1Cmds[6].second == 150000u);
    assert(smu.mp1Cmds[7].first == 0x3au && smu.mp1Cmds[7].second == 180000u);
    assert(smu.mp1Cmds[8].first == 0x3bu && smu.mp1Cmds[8].second == 180000u);
    assert(smu.mp1Cmds[9].first == 0x37u && smu.mp1Cmds[9].second == 95u);

    // Delta-46 #17: on_per_ccx_oc_apply_3_clicked (0x76ef90, Unicorn-verified 3/3 paths)
    smu.biosCmds.clear(); smu.mp1Cmds.clear();
    st = applyPerCcxOcEnable3(gptOnlyCtx, smu);
    assert(st.error == 0 && smu.biosCmds.size() == 1u && smu.mp1Cmds.size() == 1u);
    assert(smu.biosCmds[0].first == 0x58u && smu.biosCmds[0].second == 1u);
    assert(smu.mp1Cmds[0].first == 0x18u && smu.mp1Cmds[0].second == 1u);

    smu.biosCmds.clear(); smu.mp1Cmds.clear();
    st = applyPerCcxOcEnable3(phxCtx, smu);
    assert(st.error == 0 && smu.biosCmds.empty() && smu.mp1Cmds.size() == 1u);
    assert(smu.mp1Cmds[0].first == 0x18u && smu.mp1Cmds[0].second == 1u);

    smu.biosCmds.clear(); smu.mp1Cmds.clear();
    st = applyPerCcxOcEnable3(legacyCtx, smu);
    assert(st.error == 0 && smu.biosCmds.size() == 1u && smu.mp1Cmds.empty());
    assert(smu.biosCmds[0].first == 0x25u && smu.biosCmds[0].second == 1u);

    // Delta-46 #20: on_per_ccx_oc_apply_7_clicked (0x770370) VRM_PARENT::rd_ocp_warn() + GLOBAL_IS_SHIMADA dual-rail
    {
        MockEc vrmEc;
        MockSmbus vrmSmb;
        // 1. VRM type 0 -> early return, 0 bus ops
        const auto noVrm = readPerCcxOcImaxRailWarn(shimadaCtx, 0u, 0x88u, vrmSmb, &vrmEc);
        assert(noVrm.error == 0 && !noVrm.vrmSupported && vrmEc.stopCount == 0);

        // 2. Shimada dual-rail probing: primary=0x88, Rail0 hits 0xac (0x88 NACK), Rail1 falls back to 0x90 (0xa0/0xb0 NACK)
        vrmSmb.probeHits = {0xacu};
        // Primary @ 0x88: scale idx=0 (512.0), raw=100 -> 400.0 A
        vrmSmb.addrBlockQueue[0x88u] = {{0x00u, 0, 0, 0}, {100u, 0, 0, 0}};
        // Rail0 @ 0xac: scale idx=5 (510.0, bits[5:3]=5 -> 0x28), raw=64 -> 64*4*510/512 = 255.0 A
        vrmSmb.addrBlockQueue[0xacu] = {{0x28u, 0, 0, 0}, {64u, 0, 0, 0}};
        // Rail1 @ 0x90: scale idx=6 (1020.0, bits[5:3]=6 -> 0x30), raw=32 -> 32*4*1020/512 = 255.0 A
        vrmSmb.addrBlockQueue[0x90u] = {{0x30u, 0, 0, 0}, {32u, 0, 0, 0}};
        const auto dualRes = readPerCcxOcImaxRailWarn(shimadaCtx, 0x781u, 0x88u, vrmSmb, &vrmEc);
        assert(dualRes.error == 0 && dualRes.vrmSupported && dualRes.dualRail);
        assert(dualRes.rail0Label == "OC Mode IMax Rail0");
        assert(dualRes.rail0Addr == 0xacu && dualRes.rail1Addr == 0x90u);
        assertNear(dualRes.primaryWarnA, 400.0, 1e-6);
        assertNear(dualRes.rail0WarnA, 255.0, 1e-6);
        assertNear(dualRes.rail1WarnA, 255.0, 1e-6);
        assert(vrmEc.stopCount == 3 && vrmEc.startCount == 3);

        // 3. Single-rail non-Shimada/non-TR5 with vrm2206 (0x89e)
        vrmSmb.blockWrites.clear();
        vrmSmb.addrBlockQueue[0x88u] = {{0x00u, 0, 0, 0}, {50u, 0, 0, 0}}; // 50*4*512/512 = 200.0 A
        const auto singleRes = readPerCcxOcImaxRailWarn(am5Ctx, 0x89eu, 0x88u, vrmSmb, &vrmEc);
        assert(singleRes.error == 0 && singleRes.vrmSupported && !singleRes.dualRail);
        assertNear(singleRes.rail0WarnA, 200.0, 1e-6);
        assert(vrmSmb.blockWrites.size() == 2u && vrmSmb.blockWrites[0].data[3] == 0x21u);
    }

    // R8 GPT Curve Optimizer: all-core smu_cmd2(0x4c) & per-core smu_cmd2(0x4b)
    smu.biosCmds.clear();
    st = applyPerCcxOcCurveOpt(ctx, false, 0, 0, -20, smu);
    assert(st.error == 0 && smu.biosCmds.size() == 1u && smu.biosCmds[0].first == 0x4cu);
    smu.biosCmds.clear();
    st = applyPerCcxOcCurveOpt(ctx, true, 1, 5, 0x1234, smu);
    assert(st.error == 0 && smu.biosCmds.size() == 1u && smu.biosCmds[0].first == 0x4bu);
    assert(smu.biosCmds[0].second == packGptPerCoreCurveOptArg(1, 5, 0x1234));
    assert(smu.biosCmds[0].second == ((1u << 28) | (5u << 20) | 0x1234u));

    // R8 Fmax guard & dynamic mem toggle
    assert(applyPerCcxOcFmax(ctx, 2500u, smu).error == -EINVAL);
    assert(applyPerCcxOcFmax(ctx, 200u, smu).error == 0 && smu.lastFmax == 200u);
    bool dynMem = false;
    assert(toggleCpuFunctionsDynamicMem(dynMem, smu).error == 0 && dynMem && smu.lastDynamicMem);
    assert(toggleCpuFunctionsDynamicMem(dynMem, smu).error == 0 && !dynMem && !smu.lastDynamicMem);

    // SMN Mailbox: all 4 subpanels + R8 0x4a->0x38 + r15d=0xf clamp + trailing-space status codes
    assert(formatAmdSmuFailureCode(0x01u) == "BIOSSMC_Result_OK");
    assert(formatAmdSmuFailureCode(0xfcu) == "BIOSSMC_Result_CmdRejectedBusy");
    assert(formatAmdSmuFailureCode(0xfdu) == "BIOSSMC_Result_CmdRejectedPrereq ");
    assert(formatAmdSmuFailureCode(0xfeu) == "BIOSSMC_Result_UnknownCmd ");
    assert(formatAmdSmuFailureCode(0xffu) == "BIOSSMC_Result_Failed");
    assert(formatAmdSmuFailureCode(0x42u) == "Unknown Error");

    // Subpanel 0 (smu_cmd2 custom hex + failure status) & Subpanel 2 (TEST_SMC_MSG_Generic)
    smu.biosCmds.clear();
    smu.nextSmuStatus = 0x01u;
    smu.nextData = 777u;
    st = applySmnMailbox(0, 0, "0x4c", 10u, false, 0, 0, 0, smu, R84S03Mode::SafeHardwareWrite);
    assert(st.error == 0 && smu.biosCmds.back().first == 0x4cu && st.dialogBody == "Success! \n Data is 777");
    smu.nextSmuStatus = 0xfdu;
    st = applySmnMailbox(0, 5, "", 10u, false, 0, 0, 0, smu, R84S03Mode::SafeHardwareWrite);
    assert(st.error == -EIO && st.dialogBody.find("BIOSSMC_Result_CmdRejectedPrereq 253") != std::string::npos);
    smu.nextSmuStatus = 0x01u;
    smu.testCmds.clear();
    st = applySmnMailbox(2, 0, "0x15", 99u, true, 0, 0, 0, smu, R84S03Mode::SafeHardwareWrite);
    assert(st.error == 0 && smu.testCmds.back().first == 0x15u && smu.testCmds.back().second == 99u);
    assert(applySmnMailbox(2, 0, "not-hex", 0u, false, 0, 0, 0, smu, R84S03Mode::SafeHardwareWrite).error == -EINVAL);

    // Tab 2 (One Core Valid) & Tab 6 (Skew Ratios, Delta-46 #21 1250mV) & Tab 7 (CCX .sav codec)
    smu.perCoreCalls = 0;
    assert(applyOneCoreValid(0, 0, 1, 5350, true, 1280, smu).error == 0 && smu.perCoreCalls == 1 && smu.lastOcVidMv == 1280);
    assert(applyOneCoreValid(-1, 0, 0, 5000, false, 0, smu).error == -EINVAL);
    smu.perCcxWrites.clear();
    smu.ocEnabled = false;
    smu.lastOcVidMv = 0;
    assert(kCpuFunctionsSafeEntryOcVidMv == 1250 && kCpuFunctionsLegacyEntryOcVidMv == 1450);
    assert(applyQuadrantSkewRatios(std::array<int, 4>{{5200, 5100, 5000, 4900}}, 4u, smu).error == 0);
    assert(smu.ocEnabled && smu.lastOcVidMv == 1250); // Delta-46 #21: lowered from 1450mV -> 1250mV (0x4e2)
    assert(smu.perCcxWrites.size() == 4u && smu.perCcxWrites[3].second == 4900);
    std::array<int, 16> ccxSer{};
    ccxSer[0] = 5200; ccxSer[15] = 4800;
    const auto ccxLines = serializeCcxProfileLines(ccxSer);
    assert(ccxLines.size() == 16u && ccxLines[0] == "5200" && ccxLines[1] == "0" && ccxLines[15] == "4800");
    std::array<int, 16> ccxParsed{};
    assert(parseCcxProfileLines(ccxLines, R84S03Mode::SafeHardwareWrite, ccxParsed) == 0);
    assert(ccxParsed[0] == 5200 && ccxParsed[15] == 4800);
    std::vector<std::string> tooManyLines(17u, "5000");
    assert(parseCcxProfileLines(tooManyLines, R84S03Mode::SafeHardwareWrite, ccxParsed) == -EINVAL);

    smu.mp1Cmds.clear();
    st = applySmnMailbox(1, 0x4a, "", 150u, false, 0, 0, 0, smu, R84S03Mode::SafeHardwareWrite);
    assert(st.error == 0 && smu.mp1Cmds.back().first == 0x38u && smu.mp1Cmds.back().second == 150u);
    assert(applySmnMailbox(1, 0x60, "", 10u, false, 0, 0, 0, smu, R84S03Mode::SafeHardwareWrite).error == -EINVAL);
    smu.mp1Cmds.clear();
    st = applySmnMailbox(1, 0x60, "", 10u, false, 0, 0, 0, smu, R84S03Mode::FaithfulElfReplay);
    assert(st.error == 0 && smu.mp1Cmds.back().first == 0x0fu && st.legacyQuirkWitnessed);

    smu.testCmds.clear();
    smu.mp1Cmds.clear();
    st = applySmnMailbox(3, 0, "", 0xabcdu, true, 1, 2, 3, smu, R84S03Mode::SafeHardwareWrite);
    assert(st.error == 0 && smu.testCmds.back().first == 0x0cu);
    assert(smu.testCmds.back().second == ((1u << 28) | (2u << 24) | (3u << 20) | 0xabcdu));
    st = applySmnMailbox(3, 8, "", 0x1234u, false, 0, 1, 2, smu, R84S03Mode::SafeHardwareWrite);
    assert(st.error == 0 && smu.mp1Cmds.back().first == 0x15u);

    // Quirk #2: cpufunctions_amdhk_linux_noop_timer
    smu.allCoreFreqWrites.clear();
    st = triggerAmdHotkey(AmdHotkeyId::AltA, 5200, smu, R84S03Mode::SafeHardwareWrite);
    assert(st.error == 0 && smu.lastAllCoreMhz == 5200 && smu.allCoreFreqWrites.size() == 1u);
    assert(triggerAmdHotkey(AmdHotkeyId::AltB, 0, smu, R84S03Mode::SafeHardwareWrite).error == -EINVAL);
    smu.allCoreFreqWrites.clear();
    st = triggerAmdHotkey(AmdHotkeyId::AltC, 5200, smu, R84S03Mode::FaithfulElfReplay);
    assert(st.error == 0 && smu.allCoreFreqWrites.empty() && st.legacyQuirkWitnessed);
    assert(st.legacyQuirkId == "cpufunctions_amdhk_linux_noop_timer");

    // Quirk #3: cpufunctions_ccx0_double_write + Delta-46 #16 (1250 mV safety Wr_ocvid drop)
    std::array<int, 16> ccxProf{};
    ccxProf[0] = 5100; ccxProf[6] = 5000; ccxProf[7] = 4900;
    smu.perCcxWrites.clear();
    smu.ocEnabled = false;
    smu.lastOcVidMv = 0;
    st = applyCcxProfile(ccxProf, smu, R84S03Mode::SafeHardwareWrite);
    assert(st.error == 0 && smu.ocEnabled && smu.lastOcVidMv == 1250);
    assert(smu.perCcxWrites.size() == 3u && !st.legacyQuirkWitnessed);
    smu.perCcxWrites.clear();
    smu.ocEnabled = false;
    smu.lastOcVidMv = 0;
    st = applyCcxProfile(ccxProf, smu, R84S03Mode::FaithfulElfReplay);
    assert(st.error == 0 && smu.ocEnabled && smu.lastOcVidMv == 1250);
    assert(smu.perCcxWrites.size() == 4u && st.legacyQuirkWitnessed);
    assert(smu.perCcxWrites[0].first == 0 && smu.perCcxWrites[2].first == 0); // double write after CCX6!
    // Invalid negative entry in Safe mode performs 0 SMU writes
    std::array<int, 16> badCcxProf{};
    badCcxProf[0] = 5100; badCcxProf[3] = -100;
    smu.perCcxWrites.clear();
    smu.ocEnabled = false;
    smu.lastOcVidMv = 0;
    assert(applyCcxProfile(badCcxProf, smu, R84S03Mode::SafeHardwareWrite).error == -EINVAL);
    assert(!smu.ocEnabled && smu.lastOcVidMv == 0 && smu.perCcxWrites.empty());

    // Quirk #4: cpufunctions_tabbar_noop_slot
    assert(!dispatchCpuFunctionsTabRefresh(7, R84S03Mode::SafeHardwareWrite).legacyQuirkWitnessed);
    assert(dispatchCpuFunctionsTabRefresh(7, R84S03Mode::FaithfulElfReplay).legacyQuirkWitnessed);

    // R8 FCH SMBus controller selector (port 0 vs port 1) + ASUS DRAM voltage encoder
    MockSmbus smb0;
    MockSmbus smb1;
    std::uint8_t val = 0xab;
    assert(applyCpuSmbusPortOp(0, true, 0x30u, 0x05u, val, smb0, smb1).error == 0);
    assert(smb0.writeCount == 1 && smb1.writeCount == 0);
    assert(applyCpuSmbusPortOp(1, true, 0x30u, 0x05u, val, smb0, smb1).error == 0);
    assert(smb0.writeCount == 1 && smb1.writeCount == 1);
    assert(applyCpuSmbusPortOp(2, true, 0x30u, 0x05u, val, smb0, smb1, R84S03Mode::SafeHardwareWrite).error == -EINVAL);

    // ASUS legacy DRAM voltage formula exact boundary verification
    assert(encodeAsusAmdDramVoltageMv(0u) == 0xc6u);
    assert(encodeAsusAmdDramVoltageMv(499u) == 0xc6u);
    assert(encodeAsusAmdDramVoltageMv(500u) == 0xc6u);
    assert(encodeAsusAmdDramVoltageMv(1190u) == 0x81u);
    assert(encodeAsusAmdDramVoltageMv(1200u) == 0x00u);
    assert(encodeAsusAmdDramVoltageMv(1210u) == 0x01u);
    assert(encodeAsusAmdDramVoltageMv(1350u) == 0x0fu);
    assert(encodeAsusAmdDramVoltageMv(2200u) == 0x64u);
    assert(encodeAsusAmdDramVoltageMv(2500u) == 0x64u);

    st = applyLegacyAsusDramMv(0, 1350u, smb0);
    assert(st.error == 0 && smb0.lastAddr == 0x22u && smb0.lastReg == 0x03u && smb0.lastVal == 0x0fu && st.dialogBody == "Applied!");
    st = applyLegacyAsusDramMv(1, 1400u, smb0);
    assert(st.error == 0 && smb0.lastAddr == 0x28u && smb0.lastReg == 0x03u && smb0.lastVal == 0x14u);
    st = applyLegacyAsusDramMv(2, 1100u, smb0);
    assert(st.error == 0 && smb0.lastAddr == 0x22u && smb0.lastReg == 0x02u && smb0.lastVal == 0x8au);
    smb0.failWrites = 1;
    st = applyLegacyAsusDramMv(0, 1350u, smb0);
    assert(st.error == -EIO && st.dialogTitle == "Failed" && st.dialogBody == "SMBUS Write Failed!");
    smb0.failWrites = 0;

    // FCH CGPLL BCLK backends 0, 1, 2 (D06-BUG-1, D06-BUG-2, D06-BUG-3)
    double mhz = 0.0;
    // Backend 0: FCH MISC 0x10 [12:4] LUT (96..151 MHz, OOB -> 151.0) + [28:25]*0.0625 + disable_SSC/LoadEn
    bus.mmio32[UINT64_C(0xfed80e08)] = 0x1u; // SSC initially enabled
    bus.mmio32[UINT64_C(0xfed80e10)] = 0x0u;
    bus.mmio32[UINT64_C(0xfed80e40)] = 0x0u;
    assert(applyFchBclk(0, 102.5, 100.0, bus, nullptr, nullptr).error == 0);
    assert((bus.mmio32[UINT64_C(0xfed80e08)] & 1u) == 0u);          // disable_SSC cleared bit 0
    assert((bus.mmio32[UINT64_C(0xfed80e40)] & (1u << 25)) != 0u);  // CG1_FBDIV_LoadEn set bit 25
    assert((bus.mmio32[UINT64_C(0xfed80e40)] & 0x40000000u) != 0u); // CG1_cfg_update_req set bit 30
    assert(((bus.mmio32[UINT64_C(0xfed80e10)] >> 4) & 0x1ffu) == 2u); // LUT[2] == 102
    assert(((bus.mmio32[UINT64_C(0xfed80e10)] >> 25) & 0x0fu) == 8u); // 8 * 0.0625 = 0.5
    assert(readFchBclk(0, bus, nullptr, R84S03Mode::SafeHardwareWrite, mhz) == 0);
    assertNear(mhz, 102.5, 1e-6);
    // OOB LUT index 99 -> fallback 151.0 + 8*0.0625 = 151.5 MHz (exact ELF 0x23aa30)
    bus.mmio32[UINT64_C(0xfed80e10)] = (8u << 25) | (99u << 4);
    assert(readFchBclk(0, bus, nullptr, R84S03Mode::SafeHardwareWrite, mhz) == 0);
    assertNear(mhz, 151.5, 1e-6);
    assert(applyFchBclk(0, 250.0, 100.0, bus, nullptr, nullptr).error == -EINVAL);

    // Backend 1: FD0 ClockGen via EC-SMBus 0xd2 page 0xfd=1, regs 0xe7..0xe4 & 0xe0
    MockEc ec;
    MockSmbus ecSmb;
    assert(readFchBclk(1, bus, &ecSmb, R84S03Mode::SafeHardwareWrite, mhz) == -EINVAL); // divTotal==0 guard
    assert(applyFchBclk(1, 105.0, 100.0, bus, nullptr, &ecSmb).error == 0);
    assert(ecSmb.regs[MockSmbus::k(0xd2u, 0xfdu)] == 0x01u);
    assert(ecSmb.blockWrites.size() == 1u && ecSmb.blockWrites[0].addr == 0xd2u &&
           ecSmb.blockWrites[0].cmd == 0xe0u && ecSmb.blockWrites[0].data.size() == 8u);
    assert(ecSmb.blockWrites[0].data[0] == 95u); // int(10000 / 105) = 95 (0x5f)
    assert(readFchBclk(1, bus, &ecSmb, R84S03Mode::SafeHardwareWrite, mhz) == 0);
    assertNear(mhz, 105.0, 1e-4);

    // Backend 2: D06-BUG-1 (& 0x3fu on buf[1] before << 2) & D06-BUG-2 (12-bit EC Bank 2 0xc3/0xc4)
    ecSmb.blockResp = {0x40u, 0x64u}; // div = 0x40 & 0x1f = 0 -> MUST fail!
    assert(readFchBclk(2, bus, &ecSmb, R84S03Mode::SafeHardwareWrite, mhz) == -EINVAL);
    ecSmb.blockResp = {0x44u, 0x24u}; // div = 4, num = (1 << 8) | ((0x24 & 0x3f) << 2) = 400 -> 100.0 MHz
    assert(readFchBclk(2, bus, &ecSmb, R84S03Mode::SafeHardwareWrite, mhz) == 0);
    assertNear(mhz, 100.0);
    // D06-BUG-1 regression: buf[1] = 0xe4 (>= 0x40, upper 2 bits set!) MUST still mask & 0x3f -> 100.0 MHz (NOT 228.0!)
    ecSmb.blockResp = {0x44u, 0xe4u};
    assert(readFchBclk(2, bus, &ecSmb, R84S03Mode::SafeHardwareWrite, mhz) == 0);
    assertNear(mhz, 100.0);

    // D06-BUG-2 regression: rd_ec_clkgen_n / wr_ec_clkgen_n 12-bit EC RAM Bank 2 0xc3/0xc4 (0xc4 written TWICE!)
    ec.ram[MockEc::k(2u, 0xc3u)] = 0xa5u; // high nibble 0xa preserved, low nibble 0x5 -> 0x53c
    ec.ram[MockEc::k(2u, 0xc4u)] = 0x3cu;
    int clkN = 0;
    assert(readEcClkgenN(ec, clkN) == 0 && clkN == 0x53c);
    ec.writeLog.clear();
    assert(writeEcClkgenN(ec, 0x678, R84S03Mode::SafeHardwareWrite) == 0);
    assert(ec.writeLog.size() == 3u);
    assert(ec.writeLog[0].bank == 2u && ec.writeLog[0].off == 0xc3u && ec.writeLog[0].val == 0xa6u);
    assert(ec.writeLog[1].bank == 2u && ec.writeLog[1].off == 0xc4u && ec.writeLog[1].val == 0x78u);
    assert(ec.writeLog[2].bank == 2u && ec.writeLog[2].off == 0xc4u && ec.writeLog[2].val == 0x78u);
    assert(writeEcClkgenN(ec, 4096, R84S03Mode::SafeHardwareWrite) == -ERANGE);

    ec.writeLog.clear();
    const int ecSmbWritesBefore = ecSmb.writeCount;
    st = applyFchBclk(2, 101.0, 100.0, bus, &ec, &ecSmb);
    // deltaSteps = +5 -> 0x678 + 5 = 0x67d; ZERO writes to invented 0xd2:0x11!
    assert(st.error == 0 && ecSmb.writeCount == ecSmbWritesBefore);
    assert(ec.writeLog.size() == 4u);
    assert(ec.writeLog[0].bank == 2u && ec.writeLog[0].off == 0xc3u && ec.writeLog[0].val == 0xa6u);
    assert(ec.writeLog[1].bank == 2u && ec.writeLog[1].off == 0xc4u && ec.writeLog[1].val == 0x7du);
    assert(ec.writeLog[2].bank == 2u && ec.writeLog[2].off == 0xc4u && ec.writeLog[2].val == 0x7du);
    assert(ec.writeLog[3].bank == 2u && ec.writeLog[3].off == 0xc0u && ec.writeLog[3].val == 0x01u);
    assert(ec.ram.count(MockEc::k(0xc0u, 2u)) == 0u);

    // PStates & SMUIO (D06-BUG-5: Zen 5 12-bit FID vs pre-Zen 5 8-bit FID + 6-bit DID)
    AmdPStateConfig pcfg;
    pcfg.pstateIndex = 0u; pcfg.fid = 0xa0u; pcfg.did = 0x40u; // > 6-bit max -> -EINVAL
    assert(applyAmdPState(am5Ctx, pcfg, bus).error == -EINVAL);
    pcfg.did = 0u; // pre-Zen5 did==0 -> -EINVAL
    assert(applyAmdPState(am5Ctx, pcfg, bus).error == -EINVAL);
    pcfg.did = 8u; pcfg.vid = 0x30u; pcfg.cpbEnable = false;
    R8AmdPlatformContext badCpuCtx = am5Ctx;
    badCpuCtx.logicalCpus = 600u;
    assert(applyAmdPState(badCpuCtx, pcfg, bus).error == -EINVAL);
    am5Ctx.logicalCpus = 1u;
    assert(applyAmdPState(am5Ctx, pcfg, bus).error == 0);
    assert((bus.msrs[MockLowLevelBus::msrKey(0, 0xc0010064u)] & 0x3fffu) == ((8u << 8) | 0xa0u));
    assert((bus.msrs[MockLowLevelBus::msrKey(0, 0xc0010015u)] & (UINT64_C(1) << 25)) != 0u);

    // D06-BUG-5: Zen 5 (isGranite || isShimada || isGpt) 12-bit FID encoding (MHz / 5 in bits [11:0])
    const R8AmdPlatformContext zen5Platforms[3] = {
        [](){ R8AmdPlatformContext c; c.isGranite = true; c.logicalCpus = 1u; return c; }(),
        [](){ R8AmdPlatformContext c; c.isShimada = true; c.logicalCpus = 1u; return c; }(),
        [](){ R8AmdPlatformContext c; c.isGpt = true; c.logicalCpus = 1u; return c; }()
    };
    for (std::size_t i = 0; i < 3u; ++i) {
        AmdPStateConfig z5;
        z5.pstateIndex = 0u; z5.enable = true; z5.vid = 0x30u; z5.targetFreqMhz = 5200u; // 5200/5 = 1040 = 0x410
        assert(applyAmdPState(zen5Platforms[i], z5, bus).error == 0);
        const std::uint64_t rawP0 = bus.msrs[MockLowLevelBus::msrKey(0, 0xc0010064u)];
        assert((rawP0 & (UINT64_C(1) << 63)) != 0u);
        assert((rawP0 & 0xfffu) == 0x410u);
        assert(((rawP0 >> 12) & 0x3u) == 0u); // no DID bits clobbering [11:8]!
        assert(((rawP0 >> 14) & 0xffu) == 0x30u);

        AmdPStateConfig z5Direct;
        z5Direct.fid = 0x3e8u; z5Direct.did = 0u; z5Direct.vid = 0x20u;
        assert(applyAmdPState(zen5Platforms[i], z5Direct, bus).error == 0);
        assert((bus.msrs[MockLowLevelBus::msrKey(0, 0xc0010064u)] & 0xfffu) == 0x3e8u);
        z5Direct.fid = 0x1000u; // > 12-bit max -> -EINVAL
        assert(applyAmdPState(zen5Platforms[i], z5Direct, bus).error == -EINVAL);
    }

    assert(applySmuioField("", 0, 0, 0, 0x80, 0, 8, bus).dialogBody == "Nothing to Write!");
    assert(applySmuioField("7", 0, 0, 0, 0x80, 0xffffffffu, 2u, bus).error == -EINVAL);
    assert(applySmuioField("7", 0, 0, 0, 0x80, 30u, 4u, bus).error == -EINVAL);
    assert(applySmuioField("7", 0, 0, 0, 0x80, 4, 4, bus).error == 0);
    assert(bus.pci32[MockLowLevelBus::pciKey(0, 0, 0, 0x80)] == 0x70u);
}

// ============================================================================
// Group 4: percore_cppc, clkstretch, slip, amd_bycore
// ============================================================================
void testSmallClassesAndByCore() {
    // --- percore_cppc (Quirks #5 & #6: dfs==9 & div_by_zero) ---
    MockLowLevelBus bus;
    // did == 0 -> -EINVAL
    std::uint32_t mhz = 0;
    assert(decodePState0FreqMhz(0x00000090u, R84S03Mode::SafeHardwareWrite, mhz) == -EINVAL);

    // dfs == 9, fid = 180: Safe = (180*25)/(9*0.125) = 4000 MHz; Replay bug = (180*25)/1.25 = 3600 MHz
    const std::uint64_t msrDfs9 = (UINT64_C(9) << 8) | UINT64_C(180);
    bool dfs9Bug = false;
    assert(decodePState0FreqMhz(msrDfs9, R84S03Mode::SafeHardwareWrite, mhz, &dfs9Bug) == 0);
    assert(mhz == 4000u && !dfs9Bug);
    assert(decodePState0FreqMhz(msrDfs9, R84S03Mode::FaithfulElfReplay, mhz, &dfs9Bug) == 0);
    assert(mhz == 3600u && dfs9Bug);

    // nomPerf == 0 -> -EINVAL (no SIGFPE)
    bus.msrs[MockLowLevelBus::msrKey(0, 0xc0010064u)] = msrDfs9;
    bus.msrs[MockLowLevelBus::msrKey(0, 0xc00102b3u)] = 0x000000a0u; // nomPerf = 0
    PercoreCppcState cppc;
    assert(readPercoreCppc(0u, bus, R84S03Mode::SafeHardwareWrite, cppc) == -EINVAL);

    // Valid read & write round-trip
    bus.msrs[MockLowLevelBus::msrKey(0, 0xc00102b3u)] = (0x80u << 8) | 0xa0u; // nom=128, max=160
    assert(readPercoreCppc(0u, bus, R84S03Mode::SafeHardwareWrite, cppc) == 0);
    assert(cppc.p0FreqMhz == 4000u && cppc.maxPerf == 160u && cppc.nomPerf == 128u);
    assert(cppc.freqMhz == 4950u); // ((4000-25)*160/128) = 4968 -> quantized to 25 MHz = 4950
    cppc.freqMhz = 4500u;
    assert(writePercoreCppc(0u, cppc, bus, R84S03Mode::SafeHardwareWrite) == 0);
    PercoreCppcState cppcAfter;
    assert(readPercoreCppc(0u, bus, R84S03Mode::SafeHardwareWrite, cppcAfter) == 0);
    assert(cppcAfter.freqMhz == 4475u || cppcAfter.freqMhz == 4500u);

    // --- clkstretch (Quirk #7: untracked QTimer leak + 20-sample threshold) ---
    ClkStretchDetector detSafe(R84S03Mode::SafeHardwareWrite);
    detSafe.start();
    detSafe.start(); // repeated start must NOT leak in Safe mode
    assert(detSafe.activeTimerCount() == 1u && detSafe.leakedTimerCount() == 0u);

    ClkStretchDetector detReplay(R84S03Mode::FaithfulElfReplay);
    detReplay.start();
    detReplay.start();
    assert(detReplay.activeTimerCount() == 2u && detReplay.leakedTimerCount() == 1u);

    // Ignored samples: c0 <= 90.0f or set <= eff + 0.025
    assert(!detSafe.ingest({90.0f, 5.200f, 5.100f}));
    assert(!detSafe.ingest({95.0f, 5.200f, 5.175f}));
    assert(detSafe.sampleCount() == 0u);

    // 20 valid stretch samples (delta = 0.050 GHz = 50 MHz)
    for (int i = 0; i < 19; ++i) {
        assert(!detSafe.ingest({98.0f, 5.200f, 5.150f}));
    }
    assert(detSafe.ingest({98.0f, 5.200f, 5.150f}));
    assert(detSafe.sampleCount() == 20u);
    assert(detSafe.state() == ClkStretchDetector::State::Complete);
    assertNear(detSafe.averageStretchMhz(), 50.0, 0.05);
    detSafe.reset();
    assert(detSafe.sampleCount() == 0u && detSafe.state() == ClkStretchDetector::State::Idle);

    // --- slip (Quirks #8 & #9: Linux GetCPULoad()==0 stub & 18-vs-19 line .sav bug) ---
    SlipProfile orig;
    orig.ccxMhz[0] = 5200; orig.ccxMhz[1] = 5150;
    orig.voltageMv = 1225;
    orig.loadThresholdPct = 40;
    orig.tempThresholdC = 85;
    orig.manualVoltageMode = false; // VID mode!
    const auto savLines = serializeSlipProfileLines(orig, false);
    assert(savLines.size() == 19u);

    SlipProfile parsedSafe;
    assert(parseSlipProfileLines(savLines, R84S03Mode::SafeHardwareWrite, parsedSafe) == 0);
    assert(parsedSafe.ccxMhz[0] == 5200 && parsedSafe.voltageMv == 1225);
    assert(parsedSafe.loadThresholdPct == 40 && !parsedSafe.manualVoltageMode);
    assert(!parsedSafe.legacy18LineBugWitnessed);

    // Replay witnesses 18-line stop forcing manualVoltageMode = true!
    SlipProfile parsedReplay;
    assert(parseSlipProfileLines(savLines, R84S03Mode::FaithfulElfReplay, parsedReplay) == 0);
    assert(parsedReplay.manualVoltageMode && parsedReplay.legacy18LineBugWitnessed);

    // Truncated profile rejected in Safe mode
    std::vector<std::string> shortLines(savLines.begin(), savLines.begin() + 18);
    assert(parseSlipProfileLines(shortLines, R84S03Mode::SafeHardwareWrite, parsedSafe) == -EINVAL);

    // Slip governor: Safe engages on injected load, rolls back on over-temp; Replay stuck at 0% load
    MockSmu smu;
    bool ocActive = false;
    bool linuxStub = false;
    assert(stepSlipGovernor(orig, 75.0f, 70.0f, smu, R84S03Mode::FaithfulElfReplay, ocActive, &linuxStub) == 0);
    assert(!ocActive && linuxStub);
    assert(stepSlipGovernor(orig, 75.0f, 70.0f, smu, R84S03Mode::SafeHardwareWrite, ocActive, &linuxStub) == 0);
    assert(ocActive && !linuxStub && smu.ocEnabled && smu.lastOcVidMv == 1225);
    assert(stepSlipGovernor(orig, 75.0f, 88.0f, smu, R84S03Mode::SafeHardwareWrite, ocActive) == 0);
    assert(!ocActive && !smu.ocEnabled); // rolled back on over-temp!

    // Slip error rollback: if OC is active and next step fails mid-write, OC disables safely
    assert(stepSlipGovernor(orig, 75.0f, 70.0f, smu, R84S03Mode::SafeHardwareWrite, ocActive) == 0 && ocActive);
    smu.ocVidError = -EIO;
    assert(stepSlipGovernor(orig, 75.0f, 70.0f, smu, R84S03Mode::SafeHardwareWrite, ocActive) == -EIO);
    assert(!ocActive && !smu.ocEnabled);
    smu.ocVidError = 0;

    // --- amd_bycore (3-tab governor + profile.csv) ---
    std::vector<ByCoreRuleRow> rows;
    assert(parseByCoreCsv("1,5200,5100,0,0,1250\n4,5000,4900,4800,4700,1180\n", rows) == 0);
    assert(rows.size() == 2u);
    const std::string roundTripCsv = serializeByCoreCsv(rows);
    std::vector<ByCoreRuleRow> rowsRt;
    assert(parseByCoreCsv(roundTripCsv, rowsRt) == 0 && rowsRt.size() == 2u && rowsRt[1].ocVidMv == 1180);
    std::vector<ByCoreRuleRow> badRows;
    assert(parseByCoreCsv("1,5200,5100\n", badRows) == -EINVAL); // short row guard (no std::out_of_range)

    std::vector<ByCoreRuleRow> powerRules;
    assert(parseByCoreCsv("100,4950,4900,4800,4700,1170\n", powerRules) == 0);
    std::vector<ByCoreRuleRow> tempRules;
    assert(parseByCoreCsv("70,4900,4850,4750,4650,1150\n", tempRules) == 0);

    ByCoreTelemetry tele;
    tele.coreCount = 16u;
    tele.coreC0Pct = {95.0f, 92.0f, 80.0f, 50.0f, 10.0f, 5.0f}; // 4 cores > 30%
    tele.packagePowerW = 140.0f;
    tele.coreTempC[0] = 65.0f; tele.coreTempC[4] = 72.0f; tele.coreTempC[8] = 68.0f; tele.coreTempC[12] = 70.0f;
    std::string log;
    smu.perCcxWrites.clear();
    smu.callOrder.clear();
    assert(evaluateByCoreStep(rows, powerRules, tempRules, tele, smu, log) == 0);
    // D06-R10-06: CCX0(65C) & CCX2(68C) < 70C inherit non-temp baseline (4950/4800, 1170 mV);
    // CCX1(72C) & CCX3(70C) hit 70C rule (4850/4650, 1150 mV); max(vid) preserves 1170 mV so CCX0 isn't undervolted!
    assert(smu.ocEnabled && smu.lastOcVidMv == 1170 && smu.perCcxWrites.size() == 4u);
    assert(smu.perCcxWrites[0].second == 4950 && smu.perCcxWrites[1].second == 4850 &&
           smu.perCcxWrites[2].second == 4800 && smu.perCcxWrites[3].second == 4650);
    // VID MUST be raised BEFORE frequency changes!
    assert(smu.callOrder.size() >= 6u && smu.callOrder[0] == "vid:1170" && smu.callOrder[1] == "oc_on");
    assert(log.find("Loaded Cores: 4") != std::string::npos);
    assert(log.find("Power: 140w") != std::string::npos);
    assert(log.find("CCX3 Temp: 70C") != std::string::npos);
}

// ============================================================================
// Group 5: xfr_sim & amdvf + All 10 QThread Workers
// ============================================================================
void testXfrSimAndAmdVf() {
    // --- xfr_sim (92.0C temp_guard, 41/29-LD calculate_vid, Quirk #10 closeEvent) ---
    MockSmu smu;
    XfrSimState xfr;
    xfr.ocEnabled = true;
    xfr.xfrLoopConnected = true;
    xfr.xfrLoop2Connected = true;

    // Trip at 92.1C -> 3600 MHz, 1280 mV, disable OC
    assert(stepXfrTempGuard(92.1f, xfr, smu) == 0);
    assert(!xfr.ocEnabled && xfr.thermalTripped);
    assert(smu.lastAllCoreMhz == 3600 && smu.lastOcVidMv == 1280 && !smu.ocEnabled);

    // Recover at 92.0C -> re-enable OC
    assert(stepXfrTempGuard(92.0f, xfr, smu) == 0);
    assert(xfr.ocEnabled && !xfr.thermalTripped && smu.ocEnabled);

    // calculate_vid: feature[13] == 0 short-circuit, >8 vs <=8 tables, [0.0, 1.55] clamp
    bool unverified = false;
    std::vector<double> fZero(20, 0.0);
    assertNear(evaluateXfrVidModel(fZero, true, unverified), 0.0);
    assert(unverified);

    std::vector<double> fHigh(40, 0.0);
    fHigh[13] = 1.0;
    fHigh[21] = 10.0; // pushes > 1.55 V -> clamped to 1.55 V
    assertNear(evaluateXfrVidModel(fHigh, true, unverified), 1.55);
    assert(unverified);

    std::vector<double> fNeg(28, 0.0);
    fNeg[13] = 1.0;
    fNeg[0] = -1000.0; // tbl[1] = +0.01577566... -> negative sum clamped to 0.0
    assertNear(evaluateXfrVidModel(fNeg, false, unverified), 0.0);
    assert(unverified);
    fNeg[0] = 0.0;
    fNeg[1] = 1000.0;  // tbl[2] = -0.03415046... -> negative sum clamped to 0.0
    assertNear(evaluateXfrVidModel(fNeg, false, unverified), 0.0);

    std::vector<double> fMid(28, 0.0);
    fMid[13] = 1.0;
    const double vidGt8 = evaluateXfrVidModel(fMid, true, unverified);
    const double vidLe8 = evaluateXfrVidModel(fMid, false, unverified);
    assert(vidGt8 > 0.0 && vidGt8 <= 1.55 && vidLe8 > 0.0 && vidLe8 <= 1.55);
    assert(std::fabs(vidGt8 - vidLe8) > 0.01);

    // Quirk #10: xfr_sim_closeevent_leak_xfrloop2
    XfrSimState xfrReplay = xfr;
    closeXfrSim(xfrReplay, R84S03Mode::FaithfulElfReplay, &smu);
    assert(!xfrReplay.xfrLoopConnected && xfrReplay.xfrLoop2Connected && xfrReplay.legacyLoop2LeakWitnessed);
    closeXfrSim(xfr, R84S03Mode::SafeHardwareWrite, &smu);
    assert(!xfr.xfrLoopConnected && !xfr.xfrLoop2Connected && !xfr.legacyLoop2LeakWitnessed);

    // --- amdvf (all 13 buttons, MSR 0xC0010293, SVI3, score, LUT, CSV, 10 workers) ---
    R8AmdPlatformContext raphCtx; raphCtx.isRaphael = true;
    R8AmdPlatformContext tr5Ctx;  tr5Ctx.isRaphael = true; tr5Ctx.isTr5 = true;
    assert(isKnownRaphaelBrandSku("AMD Ryzen 9 7950X3D 16-Core Processor"));
    assert(!isKnownRaphaelBrandSku("Generic Unknown CPU"));
    assert(std::string(resolveAmdVfButtonDispatch(raphCtx, AmdVfButton::GetSp).helperName) == "raphael_pred");
    assert(std::string(resolveAmdVfButtonDispatch(tr5Ctx, AmdVfButton::GetVf).helperName) == "tr5_get_vf");
    assert(std::string(resolveAmdVfButtonDispatch(tr5Ctx, AmdVfButton::GetBoostCurve).helperName) == "tr5_get_boost_curve");
    assert(std::string(resolveAmdVfButtonDispatch(tr5Ctx, AmdVfButton::GetBoth).helperName) == "tr5_get_both");
    assert(std::string(resolveAmdVfButtonDispatch(tr5Ctx, AmdVfButton::LoopFocusCores).helperName) == "tr5_loop_focus_cores");

    // Quirk #11: amdvf_div_by_zero_did on MSR 0xC0010293 + SVI3 5*vid+245 mV
    AmdVfCoreSample vfSample;
    assert(decodeAmdMsrC0010293(0x000000a0u, vfSample) == -EINVAL); // did == 0
    // fid = 200 (0xc8), did = 8, vid = 200 (0xc8) -> freq = 5000 MHz, vid = 200*5+245 = 1245 mV
    const std::uint64_t validMsr = (UINT64_C(200) << 14) | (UINT64_C(8) << 8) | UINT64_C(200);
    assert(decodeAmdMsrC0010293(validMsr, vfSample) == 0);
    assert(vfSample.freqMhz == 5000u && vfSample.vidMv == 1245u && vfSample.empirical_model_unverified);

    // All-Round Perf score: 1100.431 - 24.34 * t
    assertNear(computeAllRoundPerfStepScore(10.0), 1100.431 - 243.4, 1e-6);
    assert(scaleitFixedPoint(1000000LL, 2000000LL, 5LL) == 11LL);

    // All 13 buttons dispatch cleanly
    for (int b = static_cast<int>(AmdVfButton::GetMaxFreq); b <= static_cast<int>(AmdVfButton::TraceVf); ++b) {
        const auto d = resolveAmdVfButtonDispatch(tr5Ctx, static_cast<AmdVfButton>(b));
        assert(d.label != nullptr && d.label[0] != '\0' && d.helperName != nullptr && d.helperName[0] != '\0');
    }

    // Fixed-point LUT evaluators (get_output /1e6 vs get_output_norm /2e6)
    const std::vector<std::int64_t> lutTable = {
        200, 300,           // row 0: upper bounds (> key)
        100, 200,           // row 1: lower bounds (<= key)
        2000000, 4000000,   // row 2: base
        1000000, 1000000,   // row 3: feature[0] coeff
        2000000, 0          // row 4: norm offset
    };
    assert(evalAmdVfLut(lutTable, 4u, 2u, std::vector<std::int64_t>{3}, 150, false) == 5LL);
    assert(evalAmdVfLut(lutTable, 5u, 2u, std::vector<std::int64_t>{4}, 150, true) == 4LL);
    assert(evalAmdVfLut(lutTable, 4u, 2u, std::vector<std::int64_t>{3}, 50, false) == 0LL);

    // Extra regression models (xfr_sim & amdvf) preserve empirical_model_unverified = true
    unverified = false;
    (void)evaluateXfrFreqcModel(std::vector<double>{1.0, 2.0}, unverified); assert(unverified);
    unverified = false;
    (void)evaluateXfrVoltcModel(std::vector<double>{1.0, 2.0}, unverified); assert(unverified);
    unverified = false;
    (void)evaluateXfrFreq2Model(std::vector<double>{1.0, 2.0}, unverified); assert(unverified);
    unverified = false;
    (void)computeAmdVfCurrentThresh(std::vector<double>{1.0}, unverified); assert(unverified);
    unverified = false;
    (void)computeAmdVfSilQuality(std::vector<double>{1.0}, unverified); assert(unverified);
    unverified = false;
    (void)computeAmdVfScaling(std::vector<double>{1.0}, unverified); assert(unverified);

    // amdvf regression models keep empirical_model_unverified = true & 930.0 mV floor
    unverified = false;
    assertNear(computeAmdVfVoltc(std::vector<double>{0.0}, unverified), 930.0);
    assert(unverified);

    // CSV bundle export (all_core_vf.csv, co_vf.csv, per_core_vf.csv)
    const auto emptyExport = exportAmdVfCsvBundle({}, {}, {});
    assert(emptyExport.error == -ENODATA && emptyExport.dialogBody == "No Data to Save!");
    const auto fullExport = exportAmdVfCsvBundle({{"Freq", "V"}, {"5000", "1200"}},
                                                 {{"CO", "-20"}},
                                                 {{"Core0", "5100"}});
    assert(fullExport.error == 0 && fullExport.writtenFilenames.size() == 3u && fullExport.dialogBody == "Saved!");
    assert(fullExport.writtenFilenames[0] == "all_core_vf.csv");
    assert(fullExport.writtenFilenames[1] == "co_vf.csv");
    assert(fullExport.writtenFilenames[2] == "per_core_vf.csv");

    // 10 QThread worker contracts: percore 2-float/3-float, Reader c0>92, Trace c0>50 & BCLK (0,200)
    const std::vector<float> c0 = {99.5f, 94.0f, 60.0f, 20.0f};
    const std::vector<float> setG = {5.30f, 5.10f, 4.90f, 3.60f};
    const std::vector<float> effG = {5.25f, 5.05f, 4.88f, 3.60f};

    const auto r1 = stepAmdVfReaderWorker(AmdVfWorkerKind::PercoreReadingThread, c0, setG, effG, 0u, 85.0f, 100.0);
    assert(r1.sampleAccepted && r1.tuple.size() == 2u);
    const auto r2 = stepAmdVfReaderWorker(AmdVfWorkerKind::PercoreReadingThread2, c0, setG, effG, 0u, 85.0f, 100.0);
    assert(r2.sampleAccepted && r2.tuple.size() == 3u && std::fabs(r2.tuple[2] - 85.0f) < 1e-4f);
    const auto r3 = stepAmdVfReaderWorker(AmdVfWorkerKind::ReaderThread, c0, setG, effG, 0u, 0.0f, 100.0);
    assert(r3.sampleAccepted && r3.activeCores.size() == 2u && std::fabs(r3.maxFreqMhz - 5300.0) < 0.5);
    const auto r4 = stepAmdVfReaderWorker(AmdVfWorkerKind::TraceThread, c0, setG, effG, 0u, 0.0f, 250.0);
    assert(r4.sampleAccepted && r4.activeCores.size() == 3u && std::fabs(r4.clampedBclkMhz - 100.0) < 1e-6);

    // Quirks #12 & #13: amdvf_closeevent_this_deletelater_bug & amdvf_nonatomic_threads_left
    AmdVfWorkerPool pool;
    pool.threadsLeft.store(3);
    assert(completeAmdVfWorkingThread(pool) == 2);
    assert(completeAmdVfWorkingThread(pool) == 1);
    const AmdVfWorkerKind kAll10[] = {
        AmdVfWorkerKind::GroupThread, AmdVfWorkerKind::WorkingThread, AmdVfWorkerKind::WorkingThread2,
        AmdVfWorkerKind::PercoreReadingThread, AmdVfWorkerKind::PercoreReadingThread2,
        AmdVfWorkerKind::ReaderThread, AmdVfWorkerKind::ReaderThreadAff,
        AmdVfWorkerKind::TraceThread, AmdVfWorkerKind::WorkingThreadBase, AmdVfWorkerKind::WorkingThreadAff
    };
    for (std::size_t i = 0; i < 10u; ++i) {
        AmdVfWorkerRecord rec;
        rec.kind = kAll10[i];
        rec.running = true;
        rec.linuxNoOp = (kAll10[i] == AmdVfWorkerKind::GroupThread);
        pool.workers.push_back(rec);
    }

    shutdownAmdVfWorkers(pool, R84S03Mode::FaithfulElfReplay);
    assert(pool.leakedWorkerCount == 10u && pool.selfDeleteLaterCount == 10u && pool.deletedWorkerCount == 0u);

    for (std::size_t i = 0; i < pool.workers.size(); ++i) pool.workers[i].running = true;
    shutdownAmdVfWorkers(pool, R84S03Mode::SafeHardwareWrite);
    assert(pool.leakedWorkerCount == 0u && pool.selfDeleteLaterCount == 0u && pool.deletedWorkerCount == 10u);
    assert(pool.primerStopRequested);
}

// ============================================================================
// Group 6: Board Panel Registry (All 11 Actions + Capture Decode + Mutations)
// ============================================================================
void testPanelActionRegistryAndDecoders() {
    // Compile-time ABI check matching board_panel.cpp::findR8PanelAction
    using RegistryFn = PanelActionTable (*)();
    const RegistryFn fn = &r84S03Actions;
    const PanelActionTable tbl = fn();
    assert(tbl.entries != nullptr);
    assert(tbl.count == 11u);

    const std::pair<const char *, const char *> kExpected[11] = {
        {"gpt",    "r84-s03-strix-halo-pm"},
        {"global", "r84-s03-cpufunctions-perfbias"},
        {"global", "r84-s03-cpufunctions-mailbox"},
        {"global", "r84-s03-cpufunctions-smbus"},
        {"global", "r84-s03-cpufunctions-hotkey"},
        {"global", "r84-s03-percore-cppc"},
        {"global", "r84-s03-clkstretch"},
        {"global", "r84-s03-slip"},
        {"global", "r84-s03-bycore"},
        {"global", "r84-s03-xfr-sim"},
        {"global", "r84-s03-amdvf"}
    };
    for (std::size_t i = 0; i < 11u; ++i) {
        const PanelAction *act = findPanelActionInTable(tbl, kExpected[i].first, kExpected[i].second);
        assert(act != nullptr && act->decode != nullptr);
    }
    assert(findPanelActionInTable(tbl, "global", "r84-s03-nonexistent") == nullptr);

    auto runAction = [&](const char *board, const char *name, const std::string &inputsJson,
                         const std::map<std::string, std::string> *edits = nullptr) -> BoardPanelResult {
        const PanelAction *act = findPanelActionInTable(tbl, board, name);
        assert(act != nullptr);
        const auto root = capture_json::Parser(inputsJson).parse();
        BoardPanelResult res;
        act->decode(root, res, edits);
        return res;
    };

    // 1. Strix Halo PM capture
    const auto rPm = runAction("gpt", "r84-s03-strix-halo-pm",
                               "{\"mode\":\"safe\",\"num_cores\":8,\"layout_version\":65536,"
                               "\"pm_words\":{\"0x0\":45.5,\"0x118\":1.15,\"0x154\":12.0}}");
    assert(rPm.fields.size() == 6u);
    assert(rPm.fields[0].raw == "false" && rPm.fields[1].raw == "false");
    assert(rPm.fields[3].raw == "6" && rPm.fields[4].raw == "32");

    // 2. PerfBias capture + edit override
    std::map<std::string, std::string> pbEdits;
    pbEdits["preset"] = "7 Zip 8-Dimm";
    const auto rPb = runAction("global", "r84-s03-cpufunctions-perfbias",
                               "{\"mode\":\"safe\",\"preset\":\"AIDA\",\"logical_cpus\":2}", &pbEdits);
    assert(rPb.fields[0].raw == "7 Zip 8-Dimm" && rPb.fields[2].raw == "2");

    // 3. Mailbox capture (0x4a -> 0x38)
    const auto rMb = runAction("global", "r84-s03-cpufunctions-mailbox",
                               "{\"mode\":\"safe\",\"subpanel\":1,\"combo_idx\":74,\"arg\":110,\"smu_status\":1}");
    assert(rMb.fields[0].raw == "mp1_c2pmsg(0x38)");

    // 4. SMBus capture + edit override
    std::map<std::string, std::string> smbEdits;
    smbEdits["dram_mv"] = "1400";
    const auto rSmb = runAction("global", "r84-s03-cpufunctions-smbus",
                                "{\"mode\":\"safe\",\"port\":1,\"dram_mv\":1350,\"rail_kind\":0}", &smbEdits);
    assert(rSmb.fields[0].raw == "1" && rSmb.fields[1].raw == "0x14");

    // 5. Hotkey capture (Replay quirk witness vs Safe)
    const auto rHk = runAction("global", "r84-s03-cpufunctions-hotkey",
                               "{\"mode\":\"replay\",\"freq_mhz\":5200}");
    assert(rHk.fields[0].raw == "0" && rHk.fields[1].raw == "true");

    // 6. percore_cppc capture (dfs == 9)
    const auto rCppc = runAction("global", "r84-s03-percore-cppc",
                                 "{\"mode\":\"safe\",\"msr_c0010064_lo\":\"0x000009b4\",\"msr_c00102b3_lo\":\"0x000080a0\"}");
    assert(rCppc.fields[0].raw == "4000" && rCppc.fields[2].raw == "false");

    // 7. clkstretch capture
    const auto rClk = runAction("global", "r84-s03-clkstretch",
                                "{\"mode\":\"safe\",\"samples\":[{\"c0\":95.0,\"set\":5.2,\"eff\":5.15}]}");
    assert(rClk.fields[0].raw == "1");

    // 8. slip capture
    const auto rSlip = runAction("global", "r84-s03-slip",
                                 "{\"mode\":\"safe\",\"sav_lines\":[\"5000\",\"0\",\"0\",\"0\",\"0\",\"0\",\"0\",\"0\","
                                 "\"0\",\"0\",\"0\",\"0\",\"0\",\"0\",\"0\",\"0\",\"1200\",\"30\",\"0\"],"
                                 "\"cpu_load_pct\":60,\"temp_c\":65,\"temp_threshold_c\":85}");
    assert(rSlip.fields[0].raw == "false" && rSlip.fields[1].raw == "true");

    // 9. amd_bycore capture
    const auto rBy = runAction("global", "r84-s03-bycore",
                               "{\"core_rules_csv\":\"1,5000,4900,0,0,1200\\n\",\"core_count\":8,"
                               "\"power_w\":120,\"core_c0\":[90,85,10,5]}");
    assert(rBy.fields[0].raw == "true");

    // 10. xfr_sim capture
    const auto rXfr = runAction("global", "r84-s03-xfr-sim",
                                "{\"mode\":\"safe\",\"temp_c\":95,\"gt8_cores\":true,"
                                "\"vid_features\":[0,0,0,0,0,0,0,0,0,0,0,0,0,1]}");
    assert(rXfr.fields[0].raw == "true" && rXfr.fields[2].raw == "false");

    // 11. amdvf capture
    const auto rVf = runAction("global", "r84-s03-amdvf",
                               "{\"mode\":\"safe\",\"msr_c0010293_lo\":\"0x003208c8\",\"elapsed_sec\":10,\"worker_count\":4}");
    assert(rVf.fields[0].raw == "5000" && rVf.fields[1].raw == "1245" && rVf.fields[3].raw == "0");

    // Mutation verification: invalid capture inputs & edits on read-only actions MUST throw
    bool threw = false;
    try {
        (void)runAction("global", "r84-s03-amdvf",
                        "{\"mode\":\"safe\",\"msr_c0010293_lo\":\"0x000000c8\",\"elapsed_sec\":10}");
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    assert(threw);

    std::map<std::string, std::string> illegalEdits;
    illegalEdits["override"] = "1";
    threw = false;
    try {
        (void)runAction("gpt", "r84-s03-strix-halo-pm",
                        "{\"mode\":\"safe\",\"num_cores\":8,\"pm_words\":{\"0x0\":1.0}}", &illegalEdits);
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    assert(threw);

    threw = false;
    try {
        (void)runAction("global", "r84-s03-clkstretch",
                        "{\"mode\":\"safe\",\"samples\":[]}", &illegalEdits);
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    assert(threw);

    // F-03: Embedded NUL byte and hex float MUST be rejected in elapsed_sec edits!
    std::map<std::string, std::string> nulEdits;
    nulEdits["elapsed_sec"] = std::string("5.0\0EVIL", 8);
    threw = false;
    try {
        (void)runAction("global", "r84-s03-amdvf",
                        "{\"mode\":\"safe\",\"msr_c0010293_lo\":\"0x003208c8\",\"elapsed_sec\":10,\"worker_count\":4}",
                        &nulEdits);
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    assert(threw);

    std::map<std::string, std::string> hexFloatEdits;
    hexFloatEdits["elapsed_sec"] = "0x1.8p+1";
    threw = false;
    try {
        (void)runAction("global", "r84-s03-amdvf",
                        "{\"mode\":\"safe\",\"msr_c0010293_lo\":\"0x003208c8\",\"elapsed_sec\":10,\"worker_count\":4}",
                        &hexFloatEdits);
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    assert(threw);
}

// ============================================================================
// Group 7: R10 Wave 2 D06 Regressions (D06-R10-01..11, BUG-LS-CPU-02/03, -20, F-03/F-08)
// ============================================================================
class MockSmnLowLevelBus final : public R8LowLevelBus {
public:
    std::map<std::uint64_t, std::uint64_t> msrs;
    std::map<std::uint32_t, std::uint32_t> smn;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> smnWrites;
    std::vector<std::pair<unsigned, std::pair<std::uint32_t, std::uint64_t>>> msrWrites;
    std::vector<std::string> orderedEvents;
    std::uint32_t lastSmnIdx = 0;
    CpuIdReply cpuidLeaf0;
    int totalBusOps = 0;

    MockSmnLowLevelBus() {
        smn[0x03b10978u] = 0x01u;
        smn[0x03b1097cu] = 0x01u;
        smn[0x03b10578u] = 0x01u;
        smn[0x03b10970u] = 0x01u;
        smn[0x03b10570u] = 0x01u;
        smn[0x03b1057cu] = 0x01u;
        smn[0x03b10a80u] = 0x01u;
    }

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0; return 0; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return 0; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0; return 0; }
    int memWrite(std::uint64_t phys, int, std::uint64_t) override {
        orderedEvents.push_back("mmio:" + std::to_string(phys));
        return 0;
    }
    int pciRead(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t &out) override {
        ++totalBusOps;
        if (b == 0u && d == 0u && f == 0u && off == 0xfcu) {
            const auto it = smn.find(lastSmnIdx);
            out = (it != smn.end()) ? it->second : 0u;
            return 0;
        }
        out = 0;
        return 0;
    }
    int pciWrite(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t val) override {
        ++totalBusOps;
        if (b == 0u && d == 0u && f == 0u && off == 0xf8u) {
            lastSmnIdx = val;
            return 0;
        }
        if (b == 0u && d == 0u && f == 0u && off == 0xfcu) {
            smn[lastSmnIdx] = val;
            smnWrites.push_back(std::make_pair(lastSmnIdx, val));
            // Complete mailbox writes immediately with OK=0x01
            if (lastSmnIdx == 0x03b10928u) smn[0x03b10978u] = 0x01u;
            else if (lastSmnIdx == 0x03b10930u) smn[0x03b1097cu] = 0x01u;
            else if (lastSmnIdx == 0x03b10528u) smn[0x03b10578u] = 0x01u;
            else if (lastSmnIdx == 0x03b10924u) smn[0x03b10970u] = 0x01u;
            else if (lastSmnIdx == 0x03b10524u) smn[0x03b10570u] = 0x01u;
            else if (lastSmnIdx == 0x03b10530u) smn[0x03b1057cu] = 0x01u;
            else if (lastSmnIdx == 0x03b10a20u) smn[0x03b10a80u] = 0x01u;
            return 0;
        }
        return 0;
    }
    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        ++totalBusOps;
        const std::uint64_t k = (static_cast<std::uint64_t>(cpu) << 32) | reg;
        const auto it = msrs.find(k);
        out = (it != msrs.end()) ? it->second : 0u;
        return 0;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        ++totalBusOps;
        const std::uint64_t k = (static_cast<std::uint64_t>(cpu) << 32) | reg;
        msrs[k] = value;
        msrWrites.push_back(std::make_pair(cpu, std::make_pair(reg, value)));
        orderedEvents.push_back("msr:" + std::to_string(cpu) + ":" + std::to_string(reg));
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        return (leaf == 0x00000000u) ? cpuidLeaf0 : CpuIdReply();
    }
    R8Clock &clock() override { return clk_; }
private:
    MockClock clk_;
};

void testR10Wave2D06Regressions() {
    // 1. D06-R10-01 + BUG-LS-CPU-03: encodeAmdOcVidCode & R8LiveAmdSmuTransport
    {
        R8AmdPlatformContext am5;
        am5.isGranite = true;
        am5.logicalCpus = 2u;
        std::uint32_t vid = 0;
        assert(encodeAmdOcVidCode(am5, 0, R84S03Mode::SafeHardwareWrite, vid) == -EINVAL);
        // SVI3: (1250 - 245) / 5 = 201 (0xc9), NEVER raw 1250!
        assert(encodeAmdOcVidCode(am5, 1250, R84S03Mode::SafeHardwareWrite, vid) == 0 && vid == 201u);
        assert(encodeAmdOcVidCode(am5, 500, R84S03Mode::SafeHardwareWrite, vid) == 0 && vid == 91u); // clamped to 700 mV
        assert(encodeAmdOcVidCode(am5, 3000, R84S03Mode::SafeHardwareWrite, vid) == 0 && vid == 431u); // clamped to 2400 mV

        // SVI2 (Zen 2/3): (1550 - mv) / 6.25; Safe clamps <= 1550 mV (vid == 0, no negative underflow!)
        R8AmdPlatformContext zen2;
        zen2.logicalCpus = 2u;
        assert(encodeAmdOcVidCode(zen2, 1250, R84S03Mode::SafeHardwareWrite, vid) == 0 && vid == 48u);
        assert(encodeAmdOcVidCode(zen2, 1700, R84S03Mode::SafeHardwareWrite, vid) == 0 && vid == 0u);
        assert(encodeAmdOcVidCode(zen2, 1700, R84S03Mode::FaithfulElfReplay, vid) == 0 &&
               static_cast<std::int32_t>(vid) == -24); // Replay witnesses ELF underflow!

        // Live transport on AM5 Granite: BIOS-SMU mailbox 0x03b10530/0x03b1057c/0x03b109c4
        // (0x24/0x25, 0x28(vid=201), 0x27 x 8 cores, SMU_ARG2..5 zeroed, lock_tsc!)
        MockSmnLowLevelBus bus;
        bus.smn[0x03b109ccu] = 0xdeadbeefu; // dirty BIOS-SMU SMU_ARG2 (0x03b109c4 + 8)
        bus.smn[0x03b109d8u] = 0xbaadf00du; // dirty BIOS-SMU SMU_ARG5 (0x03b109c4 + 20)
        R8LiveAmdSmuTransport smu(bus, am5, R84S03Mode::SafeHardwareWrite);
        assert(smu.setOcMode(true) == 0);
        assert(smu.trace().size() == 1u && smu.trace()[0].cmd == 0x24u && smu.trace()[0].arg == 1u);
        // SMU_ARG2..ARG5 explicitly zeroed on BIOS-SMU mailbox 0x03b109c4!
        assert(bus.smn[0x03b109ccu] == 0u && bus.smn[0x03b109d0u] == 0u &&
               bus.smn[0x03b109d4u] == 0u && bus.smn[0x03b109d8u] == 0u);
        // Verify BIOS-SMU message register 0x03b10530 was written (NOT RSMU 0x03b10524)!
        bool sawBios0530 = false;
        bool sawRsmu0524 = false;
        for (std::size_t i = 0; i < bus.smnWrites.size(); ++i) {
            if (bus.smnWrites[i].first == 0x03b10530u && bus.smnWrites[i].second == 0x24u) sawBios0530 = true;
            if (bus.smnWrites[i].first == 0x03b10524u) sawRsmu0524 = true;
        }
        assert(sawBios0530 && !sawRsmu0524);
        // lock_tsc() set bit 21 on MSR 0xC0010015 across both logical CPUs!
        assert((bus.msrs[(UINT64_C(0) << 32) | 0xc0010015u] & (UINT64_C(1) << 21)) != 0u);
        assert((bus.msrs[(UINT64_C(1) << 32) | 0xc0010015u] & (UINT64_C(1) << 21)) != 0u);

        assert(smu.setOcVidMv(1250) == 0);
        assert(smu.trace().back().cmd == 0x28u && smu.trace().back().arg == 201u); // SVI3 VID 201, NOT 1250!

        smu.clearTrace();
        assert(smu.setPerCcxFreqMhz(1, 5200) == 0);
        assert(smu.trace().size() == 8u); // 8-core CCD loop!
        for (unsigned c = 0; c < 8u; ++c) {
            assert(smu.trace()[c].cmd == 0x27u);
            assert(smu.trace()[c].arg == ((UINT64_C(1) << 28) | (static_cast<std::uint64_t>(c) << 20) | 5200u));
        }

        // Live transport on Zen 2 (4-core CCX loop)
        smu.setPlatformContext(zen2);
        smu.clearTrace();
        assert(smu.setPerCcxFreqMhz(3, 4400) == 0); // ccd=1, localCcx=1, core=0..3
        assert(smu.trace().size() == 4u);
        assert(smu.trace()[0].arg == ((UINT64_C(1) << 28) | (UINT64_C(1) << 24) | 4400u));
        assert(smu.trace()[3].arg == ((UINT64_C(1) << 28) | (UINT64_C(1) << 24) | (UINT64_C(3) << 20) | 4400u));

        // Live transport on GPT/Strix Halo: 0x57+0x17, 0x5b+0x1b(vid), 0x5a+0x1a x 8, MP1 0x03b10a20/a80/a88
        R8AmdPlatformContext gpt;
        gpt.isGpt = true;
        gpt.isStrixHalo = true;
        gpt.logicalCpus = 1u;
        smu.setPlatformContext(gpt);
        smu.clearTrace();
        assert(smu.setOcMode(true) == 0);
        assert(smu.trace().size() == 2u && smu.trace()[0].cmd == 0x57u && smu.trace()[1].cmd == 0x17u);
        assert(smu.setOcVidMv(1250) == 0);
        assert(smu.trace().size() == 4u && smu.trace()[2].cmd == 0x5bu && smu.trace()[2].arg == 201u &&
               smu.trace()[3].cmd == 0x1bu && smu.trace()[3].arg == 201u);
        assert(smu.setOcMode(false) == 0);
        assert(smu.trace().back().kind == "mp1_smu" && smu.trace().back().cmd == 0x18u);
        // Curve Opt GPT uses 0x4c (sign-extended int64) and 0x4b
        assert(smu.setCurveOptAllCore(-15) == 0);
        assert(smu.trace().back().cmd == 0x4cu && smu.trace().back().arg == static_cast<std::uint64_t>(static_cast<std::int64_t>(-15)));
    }

    // 2. D06-R10-02: applySmnMailbox subpanel 1 exact switch/LUT + customCmdHex
    {
        MockSmu smu;
        // customCmdHex overrides comboIdx!
        auto st = applySmnMailbox(1, 0, "0x38", 55u, false, 0, 0, 0, smu, R84S03Mode::SafeHardwareWrite);
        assert(st.error == 0 && smu.mp1Cmds.back().first == 0x38u && smu.mp1Cmds.back().second == 55u);
        // comboIdx 0 -> MP1 0x53 (PPT), NOT 0x00!
        st = applySmnMailbox(1, 0x00, "", 100u, false, 0, 0, 0, smu, R84S03Mode::SafeHardwareWrite);
        assert(st.error == 0 && smu.mp1Cmds.back().first == 0x53u);
        // comboIdx 0x0a -> TEST_SMC_MSG 0x0e with arg; 0x0b -> TEST_SMC_MSG 0x0f with arg=0
        st = applySmnMailbox(1, 0x0a, "", 77u, false, 0, 0, 0, smu, R84S03Mode::SafeHardwareWrite);
        assert(st.error == 0 && smu.testCmds.back().first == 0x0eu && smu.testCmds.back().second == 77u);
        st = applySmnMailbox(1, 0x0b, "", 77u, false, 0, 0, 0, smu, R84S03Mode::SafeHardwareWrite);
        assert(st.error == 0 && smu.testCmds.back().first == 0x0fu && smu.testCmds.back().second == 0u);
        // comboIdx 0x40 -> MP1 0x6e (NOT kMp1GptOpcodeLut[0]=0x17!), 0x46 -> 0xde, 0x47 -> 0x33
        st = applySmnMailbox(1, 0x40, "", 1u, false, 0, 0, 0, smu, R84S03Mode::SafeHardwareWrite);
        assert(st.error == 0 && smu.mp1Cmds.back().first == 0x6eu);
        st = applySmnMailbox(1, 0x46, "", 1u, false, 0, 0, 0, smu, R84S03Mode::SafeHardwareWrite);
        assert(st.error == 0 && smu.mp1Cmds.back().first == 0xdeu);
        st = applySmnMailbox(1, 0x47, "", 1u, false, 0, 0, 0, smu, R84S03Mode::SafeHardwareWrite);
        assert(st.error == 0 && smu.mp1Cmds.back().first == 0x33u);
    }

    // 3. D06-R10-03: perfBiasMsrSequence (YCruncher25B4Dimm active vector, Granite Defaults/GB3, GpuPi Replay)
    {
        bool fl = false;
        R8AmdPlatformContext granite; granite.isGranite = true; granite.logicalCpus = 1u;
        R8AmdPlatformContext preZen5; preZen5.logicalCpus = 1u;

        // YCruncher25B4Dimm active vector (0x77a444)
        const auto yc = perfBiasMsrSequence(granite, PerfBiasPreset::YCruncher25B4Dimm, fl);
        assert(fl && yc.size() == 13u);
        assert(yc[0].msr == 0xc0011020u && yc[0].value == UINT64_C(0x4404400000620000));
        assert(yc[5].msr == 0xc0011029u && yc[5].value == UINT64_C(0x8080050300e09003));
        assert(yc[8].msr == 0xc001102cu && yc[8].value == UINT64_C(0x0000058c00000000));
        assert(yc[9].msr == 0xc001102du && yc[9].value == UINT64_C(0x0000102c12280020));
        assert(yc[10].msr == 0xc001102eu && yc[10].value == UINT64_C(0x0000000000420000));

        // Granite Defaults (Wr_perf_bias_chunk 13 MSRs + 0x10e9/0x10ea) vs Pre-Zen5 Defaults (7 + 2 = 9 MSRs)
        const auto grDef = perfBiasMsrSequence(granite, PerfBiasPreset::Defaults, fl);
        assert(!fl && grDef.size() == 15u);
        assert(grDef[1].msr == 0xc0011021u && grDef[1].value == UINT64_C(0x2020000000000040));
        assert(grDef[2].msr == 0xc001102du && grDef[2].value == UINT64_C(0x0100102c00000020));
        assert(grDef[13].msr == 0xc00110e9u && grDef[14].msr == 0xc00110eau);

        const auto preDef = perfBiasMsrSequence(preZen5, PerfBiasPreset::Defaults, fl);
        assert(!fl && preDef.size() == 9u && preDef[7].msr == 0xc00110e9u && preDef[8].msr == 0xc00110eau);

        // Granite GeekBench3 dedicated 3-MSR branch
        const auto grGb3 = perfBiasMsrSequence(granite, PerfBiasPreset::GeekBench3, fl);
        assert(!fl && grGb3.size() == 3u);
        assert(grGb3[0].value == UINT64_C(0x4004400010c00800));
        assert(grGb3[1].value == UINT64_C(0x202b0c0000000040));
        assert(grGb3[2].value == UINT64_C(0x0370000010080000));

        // GpuPi Replay rbx-reuse witness
        const auto gpSafe = perfBiasMsrSequence(granite, PerfBiasPreset::GpuPi, fl, R84S03Mode::SafeHardwareWrite);
        const auto gpRep = perfBiasMsrSequence(granite, PerfBiasPreset::GpuPi, fl, R84S03Mode::FaithfulElfReplay);
        assert(gpSafe[4].value == UINT64_C(0x0) && gpRep[4].value == UINT64_C(0x810202c000000000));
        assert(gpRep[10].value == UINT64_C(0x0000102c10000020) && gpRep[12].value == UINT64_C(0x0000102c10000020));
        MockSmnLowLevelBus pbBus;
        MockSmu pbSmu;
        const auto gpSt = applyPerfBiasPreset(granite, PerfBiasPreset::GpuPi, pbBus, pbSmu, R84S03Mode::FaithfulElfReplay);
        assert(gpSt.error == 0 && gpSt.legacyQuirkWitnessed && gpSt.legacyQuirkId == "perfbias_gpupi_rbx_reuse");
    }

    // 4. D06-R10-04 + BUG-LS-CPU-02: applyAmdPState RMW [62:22], Pre-Zen5 DID=8, HWCR b21+b25 BEFORE PState
    {
        MockSmnLowLevelBus bus;
        const std::uint64_t sentinelUpper = UINT64_C(0x000000014ac00000); // preserves [62:22] incl bit32 & Idd
        bus.msrs[(UINT64_C(0) << 32) | 0xc0010064u] = sentinelUpper;
        bus.msrs[(UINT64_C(1) << 32) | 0xc0010064u] = sentinelUpper;

        R8AmdPlatformContext zen3;
        zen3.logicalCpus = 2u;
        AmdPStateConfig cfg;
        cfg.pstateIndex = 0u;
        cfg.enable = true;
        cfg.did = 16u; // MUST be forced to DID=8 when targetFreqMhz > 0!
        cfg.targetFreqMhz = 4000u; // 4000 / 25 = 160 = 0xa0
        cfg.targetVidMv = 1250u;   // SVI2 (1550 - 1250) / 6.25 = 48 = 0x30
        cfg.cpbEnable = false;
        const auto st = applyAmdPState(zen3, cfg, bus);
        assert(st.error == 0);
        // Pass 1 (HWCR 0xC0010015 on CPUs 0,1) MUST happen strictly BEFORE Pass 2 (PState 0xC0010064)!
        assert(bus.msrWrites.size() == 4u);
        assert(bus.msrWrites[0].second.first == 0xc0010015u && bus.msrWrites[1].second.first == 0xc0010015u);
        assert(bus.msrWrites[2].second.first == 0xc0010064u && bus.msrWrites[3].second.first == 0xc0010064u);
        // Both bit 21 (lock_tsc) AND bit 25 (CpbDis) set!
        assert((bus.msrWrites[0].second.second & ((UINT64_C(1) << 21) | (UINT64_C(1) << 25))) ==
               ((UINT64_C(1) << 21) | (UINT64_C(1) << 25)));
        // Preserved [62:22], forced DID=8, FID=0xa0, VID=0x30!
        const std::uint64_t p0 = bus.msrs[(UINT64_C(0) << 32) | 0xc0010064u];
        assert((p0 & UINT64_C(0x7fffffffffc00000)) == sentinelUpper);
        assert((p0 & 0xffu) == 0xa0u);
        assert(((p0 >> 8) & 0x3fu) == 8u);
        assert(((p0 >> 14) & 0xffu) == 0x30u);
    }

    // 5. D06-R10-05 + D06-R10-06: Safe DVFS ordering in slip & bycore (step-up VID-first, step-down freq-first)
    {
        // Slip rejects >1560 mV and <800 mV (non-zero) in Safe parser, clamps & raises VID BEFORE freq!
        SlipProfile sp;
        sp.ccxMhz[0] = 5200; sp.ccxMhz[1] = 5100;
        sp.voltageMv = 2000; // over 1560 -> clamped to 1560 in stepSlipGovernor!
        sp.loadThresholdPct = 40;
        sp.tempThresholdC = 90;
        const auto badLines = serializeSlipProfileLines(sp, false);
        SlipProfile outBad;
        assert(parseSlipProfileLines(badLines, R84S03Mode::SafeHardwareWrite, outBad) == -EINVAL);
        sp.voltageMv = 750;
        assert(parseSlipProfileLines(serializeSlipProfileLines(sp, false), R84S03Mode::SafeHardwareWrite, outBad) == -EINVAL);

        sp.voltageMv = 2000;
        MockSmu smu;
        bool ocActive = false;
        assert(stepSlipGovernor(sp, 80.0f, 60.0f, smu, R84S03Mode::SafeHardwareWrite, ocActive) == 0);
        assert(ocActive && smu.lastOcVidMv == 1560);
        assert(smu.callOrder.size() == 4u);
        assert(smu.callOrder[0] == "vid:1560" && smu.callOrder[1] == "oc_on" &&
               smu.callOrder[2] == "ccx0:5200" && smu.callOrder[3] == "ccx1:5100");

        // By-Core stateful step-up (VID BEFORE freq) & step-down (freq BEFORE VID)!
        std::vector<ByCoreRuleRow> coreR;
        assert(parseByCoreCsv("1,5200,5200,5200,5200,1350\n4,4600,4600,4600,4600,1180\n", coreR) == 0);
        ByCoreGovernorState govState;
        ByCoreTelemetry tele;
        tele.coreCount = 8u;
        tele.coreC0Pct = {90.0f, 5.0f, 5.0f, 5.0f}; // 1 loaded core -> 5200 MHz @ 1350 mV
        std::string logOut;
        smu.callOrder.clear();
        assert(evaluateByCoreStep(coreR, {}, {}, tele, govState, smu, logOut) == 0);
        assert(smu.callOrder[0] == "vid:1350" && smu.callOrder[1] == "oc_on" && smu.callOrder[2] == "ccx0:5200");

        // Now step down to 4 loaded cores -> 4600 MHz @ 1180 mV: MUST drop freqs BEFORE lowering VID!
        tele.coreC0Pct = {90.0f, 90.0f, 90.0f, 90.0f};
        smu.callOrder.clear();
        assert(evaluateByCoreStep(coreR, {}, {}, tele, govState, smu, logOut) == 0);
        assert(smu.callOrder.size() == 5u);
        assert(smu.callOrder[0] == "ccx0:4600" && smu.callOrder[3] == "ccx3:4600" &&
               smu.callOrder[4] == "vid:1180");
    }

    // 6. D06-R10-09: applyQuadrantSkewRatios ELF floor division ccxCount / 4
    {
        MockSmu smu;
        const std::array<int, 4> qMhz{{5300, 5200, 5100, 5000}};
        // ccxCount = 10 -> q = 2: [0,1]=5300, [2,3]=5200, [4,5]=5100, [6,7,8,9]=5000
        assert(applyQuadrantSkewRatios(qMhz, 10u, smu).error == 0);
        assert(smu.perCcxWrites.size() == 10u);
        assert(smu.perCcxWrites[1].second == 5300 && smu.perCcxWrites[2].second == 5200 &&
               smu.perCcxWrites[5].second == 5100 && smu.perCcxWrites[6].second == 5000 &&
               smu.perCcxWrites[9].second == 5000);
        // ccxCount = 2 -> q = 0: all CCXs map to Q3 (5000)
        smu.perCcxWrites.clear();
        assert(applyQuadrantSkewRatios(qMhz, 2u, smu).error == 0);
        assert(smu.perCcxWrites.size() == 2u && smu.perCcxWrites[0].second == 5000 && smu.perCcxWrites[1].second == 5000);
    }

    // 7. D06-R10-10: ClkStretchDetector 20/20 consecutive all-core window (19+1 clean+1 MUST NOT trigger!)
    {
        ClkStretchDetector det(R84S03Mode::SafeHardwareWrite);
        det.start();
        for (int i = 0; i < 19; ++i) assert(!det.ingest({98.0f, 5.200f, 5.150f}));
        assert(!det.ingest({98.0f, 5.200f, 5.190f})); // clean sample resets streak!
        assert(det.sampleCount() == 0u && !det.stretchDetected());
        assert(!det.ingest({98.0f, 5.200f, 5.150f})); // only 1, NOT 20!
        assert(det.sampleCount() == 1u && !det.stretchDetected());

        // Multi-core 20/20 snapshot window
        det.reset();
        det.start();
        const std::vector<ClkStretchSample> hotTick = {{50.0f, 5.2f, 5.2f}, {95.0f, 5.2f, 5.1f}};
        const std::vector<ClkStretchSample> cleanTick = {{95.0f, 5.2f, 5.19f}, {95.0f, 5.2f, 5.18f}};
        for (int i = 0; i < 19; ++i) assert(!det.ingestSnapshot(hotTick));
        assert(!det.ingestSnapshot(cleanTick)); // 19/20 -> window resets without triggering!
        assert(!det.stretchDetected() && det.windowTickCount() == 0u);
        for (int i = 0; i < 19; ++i) assert(!det.ingestSnapshot(hotTick));
        assert(det.ingestSnapshot(hotTick)); // 20/20 consecutive -> triggers!
        assert(det.stretchDetected() && det.state() == ClkStretchDetector::State::Complete);
    }

    // 8. D06-R10-11: lock_tsc() before FCH BCLK read(0) and apply(0)
    {
        MockSmnLowLevelBus bus;
        assert(applyFchBclk(0, 101.0, 100.0, bus, nullptr, nullptr, R84S03Mode::SafeHardwareWrite, 2u).error == 0);
        assert(!bus.orderedEvents.empty() && bus.orderedEvents[0] == "msr:0:3221291029"); // 0xc0010015
        assert((bus.msrs[(UINT64_C(0) << 32) | 0xc0010015u] & (UINT64_C(1) << 21)) != 0u);
        assert((bus.msrs[(UINT64_C(1) << 32) | 0xc0010015u] & (UINT64_C(1) << 21)) != 0u);
    }

    // 9. R10-D0708-20: applyPerCcxOcLimits Fields 5 & 6 (Fmax 0x6d/0x70 & FIT Scalar 0x2f/0x5b)
    {
        MockSmu smu;
        PerCcxOcLimitsRequest req;
        req.hasFmax = true; req.fmaxMhz = 200u;
        req.hasScalar = true; req.scalar = 10u;

        // AM5 / Shimada: MP1(0x70, 200) + MP1(0x5b, 10)
        R8AmdPlatformContext shimada; shimada.isShimada = true;
        assert(applyPerCcxOcLimits(shimada, req, smu).error == 0);
        assert(smu.mp1Cmds.size() == 2u && smu.biosCmds.empty());
        assert(smu.mp1Cmds[0].first == 0x70u && smu.mp1Cmds[0].second == 200u);
        assert(smu.mp1Cmds[1].first == 0x5bu && smu.mp1Cmds[1].second == 10u);

        // Legacy AM4: MP1(0x6d, 200) + biosSmuCmd(0x2f, 10)
        smu.mp1Cmds.clear(); smu.biosCmds.clear();
        R8AmdPlatformContext legacy;
        assert(applyPerCcxOcLimits(legacy, req, smu).error == 0);
        assert(smu.mp1Cmds.size() == 1u && smu.mp1Cmds[0].first == 0x6du && smu.mp1Cmds[0].second == 200u);
        assert(smu.biosCmds.size() == 1u && smu.biosCmds[0].first == 0x2fu && smu.biosCmds[0].second == 10u);

        // GPT/Strix Halo: skips Field 5 (Fmax), still sends Field 6 via biosSmuCmd(0x2f)
        smu.mp1Cmds.clear(); smu.biosCmds.clear();
        R8AmdPlatformContext gpt; gpt.isGpt = true;
        assert(applyPerCcxOcLimits(gpt, req, smu).error == 0);
        assert(smu.mp1Cmds.empty() && smu.biosCmds.size() == 1u && smu.biosCmds[0].first == 0x2fu);
    }

    // 10. F-08: parseByCoreCsv rejects trailing comma, garbage tokens, and embedded NUL
    {
        std::vector<ByCoreRuleRow> out;
        assert(parseByCoreCsv("4,5200,5200,5100,5100,1250,\n", out) == -EINVAL);
        assert(parseByCoreCsv("4,5200,5200,5100,5100,1250,garbage\n", out) == -EINVAL);
        assert(parseByCoreCsv(std::string("4,5200,5200,5100,5100,1250\0extra", 32), out) == -EINVAL);
    }
}

// ============================================================================
// Group 8: R11 Zen 5 (Family 0x1A) Platform Detection, Brand/Topology & FID12
// ============================================================================
void seedMockBrandLeaves(MockLowLevelBus &bus, const std::string &brand) {
    char buf[48];
    std::memset(buf, 0, sizeof(buf));
    const std::size_t n = std::min<std::size_t>(brand.size(), sizeof(buf));
    for (std::size_t i = 0; i < n; ++i) buf[i] = brand[i];
    for (unsigned leafIdx = 0; leafIdx < 3u; ++leafIdx) {
        CpuIdReply rep;
        for (unsigned w = 0; w < 4u; ++w) {
            const std::size_t off = static_cast<std::size_t>(leafIdx * 16u + w * 4u);
            rep.words[w] =
                static_cast<std::uint32_t>(static_cast<unsigned char>(buf[off + 0u])) |
                (static_cast<std::uint32_t>(static_cast<unsigned char>(buf[off + 1u])) << 8) |
                (static_cast<std::uint32_t>(static_cast<unsigned char>(buf[off + 2u])) << 16) |
                (static_cast<std::uint32_t>(static_cast<unsigned char>(buf[off + 3u])) << 24);
        }
        bus.cpuidLeaves[0x80000002u + leafIdx] = rep;
    }
}

void testR11Zen5GraniteDetectAndFid12() {
    // 1. Granite Ridge 9950X (Family 0x1A, Model 0x44, Stepping 0, PCI 1022:14d8, SMT-off 16P/16L)
    {
        MockLowLevelBus bus;
        bus.pci32[MockLowLevelBus::pciKey(0, 0, 0, 0)] = 0x14d81022u;

        CpuIdReply r0;
        r0.words[0] = 0x10u;
        r0.words[1] = 0x68747541u; // "Auth"
        r0.words[3] = 0x69746e65u; // "enti"
        r0.words[2] = 0x444d4163u; // "cAMD"
        bus.cpuidLeaves[0x00000000u] = r0;

        CpuIdReply r1;
        r1.words[0] = 0x00b40f40u; // Family 0x1A (0xF + 0xB), Model 0x44, Stepping 0
        bus.cpuidLeaves[0x00000001u] = r1;

        CpuIdReply rExtMax;
        rExtMax.words[0] = 0x80000028u;
        bus.cpuidLeaves[0x80000000u] = rExtMax;

        seedMockBrandLeaves(bus, "  AMD Ryzen 9 9950X 16-Core Processor   ");

        CpuIdReply r8;
        r8.words[0] = 0x00003030u; // 48-bit phys/lin addr
        r8.words[2] = 15u;         // NC = 15 -> 16 logical threads
        bus.cpuidLeaves[0x80000008u] = r8;

        CpuIdReply r1e;
        r1e.words[1] = 0x00000000u; // ThreadsPerCore = 0 + 1 = 1 (SMT disabled)
        bus.cpuidLeaves[0x8000001eu] = r1e;

        R8AmdPlatformContext ctx;
        assert(detectAmdPlatformContext(bus, ctx) == 0);
        assert(ctx.isAmd);
        assert(ctx.isGranite);
        assert(!ctx.isRaphael);
        assert(!ctx.isTr5 && !ctx.isShimada && !ctx.isStrixHalo && !ctx.isGpt && !ctx.isPhoenix);
        assert(ctx.familyType == 0x1Au && ctx.cpuModel == 0x44u);
        assert(ctx.cpuBrand == "AMD Ryzen 9 9950X 16-Core Processor");
        assert(ctx.logicalCpus == 16u && ctx.physicalCores == 16u && ctx.ccxCount == 2u);
        assert(isAmdZen5Bus(bus));

        // SMT enabled (32L / 16P -> 2 threads/core)
        bus.cpuidLeaves[0x80000008u].words[2] = 31u;
        bus.cpuidLeaves[0x8000001eu].words[1] = (1u << 8);
        assert(detectAmdPlatformContext(bus, ctx) == 0);
        assert(ctx.logicalCpus == 32u && ctx.physicalCores == 16u && ctx.ccxCount == 2u);

        // Shimada Peak TR5 (PCI 1022:14a4 + Family 0x1A) -> isShimada=true, isTr5=true, isRaphael=false
        bus.pci32[MockLowLevelBus::pciKey(0, 0, 0, 0)] = 0x14a41022u;
        assert(detectAmdPlatformContext(bus, ctx) == 0);
        assert(ctx.isAmd && ctx.isShimada && ctx.isTr5 && !ctx.isRaphael && !ctx.isGranite);

        // Strix Halo (PCI 1022:1507 + Family 0x1A) stays Strix Halo + GPT (not Granite)
        bus.pci32[MockLowLevelBus::pciKey(0, 0, 0, 0)] = 0x15071022u;
        assert(detectAmdPlatformContext(bus, ctx) == 0);
        assert(ctx.isAmd && ctx.isStrixHalo && ctx.isGpt && !ctx.isGranite && !ctx.isRaphael);
    }

    // 2. Raphael (Family 0x19, Model 0x61 + PCI 1022:14d8) -> isRaphael=true, isGranite=false
    {
        MockLowLevelBus bus;
        bus.pci32[MockLowLevelBus::pciKey(0, 0, 0, 0)] = 0x14d81022u;
        CpuIdReply r1;
        r1.words[0] = 0x00a60f12u; // Family 0x19 (0xF + 0xA), Model 0x61, Stepping 2
        bus.cpuidLeaves[0x00000001u] = r1;

        R8AmdPlatformContext ctx;
        assert(detectAmdPlatformContext(bus, ctx) == 0);
        assert(ctx.isAmd && ctx.isRaphael && !ctx.isGranite);
        assert(ctx.familyType == 0x19u && ctx.cpuModel == 0x61u);
        assert(!isAmdZen5Bus(bus));
    }

    // 3. Intel / Non-AMD safety: 0x80000008 EAX!=0 / ECX=0 must NOT clobber core counts or claim Zen 5
    {
        MockLowLevelBus bus;
        bus.pci32[MockLowLevelBus::pciKey(0, 0, 0, 0)] = 0xa7008086u;
        CpuIdReply r0;
        r0.words[0] = 0x20u;
        r0.words[1] = 0x756e6547u; // "Genu"
        r0.words[3] = 0x49656e69u; // "ineI"
        r0.words[2] = 0x6c65746eu; // "ntel"
        bus.cpuidLeaves[0x00000000u] = r0;
        CpuIdReply r1;
        r1.words[0] = 0x000b0671u; // Family 6
        bus.cpuidLeaves[0x00000001u] = r1;
        CpuIdReply rExtMax;
        rExtMax.words[0] = 0x80000008u;
        bus.cpuidLeaves[0x80000000u] = rExtMax;
        CpuIdReply r8;
        r8.words[0] = 0x0000302eu;
        r8.words[2] = 0u;
        bus.cpuidLeaves[0x80000008u] = r8;

        R8AmdPlatformContext ctx;
        assert(detectAmdPlatformContext(bus, ctx) == 0);
        assert(!ctx.isAmd && !ctx.isGranite && !ctx.isRaphael && !isAmdZen5Bus(bus));
        assert(ctx.logicalCpus == 16u && ctx.physicalCores == 8u && ctx.ccxCount == 0u);
    }

    // 4. MSR 0xC0010064 = 0x800000004ab44438 (physical 9950X) on Family 0x1A vs Family 0x19
    {
        const std::uint64_t real9950xP0 = UINT64_C(0x800000004ab44438);
        std::uint32_t mhz = 0;
        bool dfs9 = false;
        assert(decodePState0FreqMhz(real9950xP0, R84S03Mode::SafeHardwareWrite, mhz, &dfs9, true) == 0);
        assert(mhz == 5400u && !dfs9); // 0x438 * 5 = 5400 MHz
        assert(decodePState0FreqMhz(real9950xP0, R84S03Mode::SafeHardwareWrite, mhz, &dfs9, false) == 0);
        assert(mhz == 2800u && !dfs9); // Zen 4 formula: 200 * 0x38 / 4 = 2800 MHz
        assert(decodePState0FreqMhz(UINT64_C(0x800000004ab44000), R84S03Mode::SafeHardwareWrite, mhz, &dfs9, true) == -EINVAL);

        // Live readPercoreCppc & writePercoreCppc auto-detect Family 0x1A via CPUID
        MockLowLevelBus bus;
        bus.cpuidLeaves[0x00000001u].words[0] = 0x00b40f40u; // Family 0x1A
        bus.msrs[MockLowLevelBus::msrKey(0u, 0xc0010064u)] = real9950xP0;
        bus.msrs[MockLowLevelBus::msrKey(0u, 0xc00102b3u)] = (0x80u << 24) | (166u << 8) | 166u;

        PercoreCppcState cppc;
        assert(readPercoreCppc(0u, bus, R84S03Mode::SafeHardwareWrite, cppc) == 0);
        assert(cppc.p0FreqMhz == 5400u && cppc.freqMhz == 5375u);

        cppc.freqMhz = 4500u;
        assert(writePercoreCppc(0u, cppc, bus, R84S03Mode::SafeHardwareWrite) == 0);
        PercoreCppcState afterWrite;
        assert(readPercoreCppc(0u, bus, R84S03Mode::SafeHardwareWrite, afterWrite) == 0);
        assert(afterWrite.p0FreqMhz == 5400u);
        assert(afterWrite.freqMhz == 4475u || afterWrite.freqMhz == 4500u);

        // Switch bus to Family 0x19 -> same MSR uses Zen 4 formula (2800 MHz)
        bus.cpuidLeaves[0x00000001u].words[0] = 0x00a60f12u;
        bus.msrs[MockLowLevelBus::msrKey(0u, 0xc00102b3u)] = (0x80u << 24) | (100u << 8) | 100u;
        PercoreCppcState z4Cppc;
        assert(readPercoreCppc(0u, bus, R84S03Mode::SafeHardwareWrite, z4Cppc) == 0);
        assert(z4Cppc.p0FreqMhz == 2800u && z4Cppc.freqMhz == 2775u);
    }

    // 5. MSR 0xC0010293 = 0x00000040002e8438 (physical 9950X) on Zen 5 vs Zen 4
    {
        const std::uint64_t real9950x293 = UINT64_C(0x00000040002e8438);
        AmdVfCoreSample sample;
        assert(decodeAmdMsrC0010293(real9950x293, sample, true) == 0);
        assert(sample.freqMhz == 5400u && sample.vidMv == 1175u && sample.empirical_model_unverified);

        assert(decodeAmdMsrC0010293(real9950x293, sample, false) == 0);
        assert(sample.freqMhz == 2800u && sample.vidMv == 1175u && sample.empirical_model_unverified);

        assert(decodeAmdMsrC0010293(UINT64_C(0x00000040002e8000), sample, true) == -EINVAL);
    }

    // 6. Offline panel actions with is_zen5=true
    {
        const PanelActionTable tbl = r84S03Actions();
        const PanelAction *cppcAct = findPanelActionInTable(tbl, "global", "r84-s03-percore-cppc");
        assert(cppcAct != nullptr);
        const auto cppcJson = capture_json::Parser(
            "{\"mode\":\"safe\",\"is_zen5\":true,\"msr_c0010064_lo\":\"0x4ab44438\",\"msr_c00102b3_lo\":\"0x0000a6a6\"}").parse();
        BoardPanelResult cppcRes;
        cppcAct->decode(cppcJson, cppcRes, nullptr);
        assert(cppcRes.fields[0].raw == "5400");

        const PanelAction *vfAct = findPanelActionInTable(tbl, "global", "r84-s03-amdvf");
        assert(vfAct != nullptr);
        const auto vfJson = capture_json::Parser(
            "{\"mode\":\"safe\",\"is_zen5\":true,\"msr_c0010293_lo\":\"0x002e8438\",\"elapsed_sec\":10,\"worker_count\":2}").parse();
        BoardPanelResult vfRes;
        vfAct->decode(vfJson, vfRes, nullptr);
        assert(vfRes.fields[0].raw == "5400" && vfRes.fields[1].raw == "1175");
    }
}

// ============================================================================
// Group 9: R13 P0 BIOS-SMU Mailbox, Zen 5 9-Bit VID, 9950X3D2 Dual-V-Cache & 2-CCD ByCore
// ============================================================================
CpuIdReply makeL3Leaf(std::uint32_t sets, unsigned ways, unsigned lineBytes, unsigned sharingCap) {
    CpuIdReply r;
    // type=3 (unified), level=3 (L3), sharingCap-1 in [25:14]
    r.words[0] = 3u | (3u << 5) | (((sharingCap - 1u) & 0xfffu) << 14);
    r.words[1] = ((lineBytes - 1u) & 0xfffu) | (0u << 12) | (((ways - 1u) & 0x3ffu) << 22);
    r.words[2] = sets - 1u;
    r.words[3] = 1u;
    return r;
}

void testR13DualX3dAnd9BitVidRegressions() {
    // 1. P0 BIOS-SMU vs MP1 RSMU mailbox separation on Granite Ridge, Raphael & Shimada Peak
    {
        auto assertHasSmnWrite = [](const MockSmnLowLevelBus &b, std::uint32_t addr, std::uint32_t val) {
            for (std::size_t i = 0; i < b.smnWrites.size(); ++i) {
                if (b.smnWrites[i].first == addr && b.smnWrites[i].second == val) return true;
            }
            return false;
        };

        // Granite Ridge: biosSmuCmd -> 0x3b10530/0x3b1057c/0x3b109c4; mp1SmuCmd -> 0x3b10524/0x3b10570/0x3b10a40
        MockSmnLowLevelBus grBus;
        R8AmdPlatformContext grCtx; grCtx.isGranite = true; grCtx.logicalCpus = 1u;
        R8LiveAmdSmuTransport grSmu(grBus, grCtx, R84S03Mode::SafeHardwareWrite);
        assert(grSmu.setOcVidMv(1250) == 0);
        assert(assertHasSmnWrite(grBus, 0x03b109c4u, 201u));
        assert(assertHasSmnWrite(grBus, 0x03b10530u, 0x28u));
        assert(!assertHasSmnWrite(grBus, 0x03b10524u, 0x28u));
        grBus.smnWrites.clear();
        assert(grSmu.setPboFmaxOffset(200u) == 0);
        assert(assertHasSmnWrite(grBus, 0x03b10a40u, 200u));
        assert(assertHasSmnWrite(grBus, 0x03b10524u, 0x70u));

        // Raphael: same BIOS-SMU 0x3b10530/0x3b1057c/0x3b109c4 vs MP1 RSMU 0x3b10524/0x3b10570/0x3b10a40
        MockSmnLowLevelBus raBus;
        R8AmdPlatformContext raCtx; raCtx.isRaphael = true; raCtx.logicalCpus = 1u;
        R8LiveAmdSmuTransport raSmu(raBus, raCtx, R84S03Mode::SafeHardwareWrite);
        assert(raSmu.setCurveOptAllCore(-15) == 0);
        assert(assertHasSmnWrite(raBus, 0x03b10530u, 0x36u));
        assert(!assertHasSmnWrite(raBus, 0x03b10524u, 0x36u));
        assert(raSmu.toggleDynamicMem(true) == 0);
        assert(assertHasSmnWrite(raBus, 0x03b10530u, 0x56u));

        // Shimada Peak: biosSmuCmd -> 0x3b10930/0x3b1097c/0x3b109c4; mp1SmuCmd -> 0x3b10924/0x3b10970/0x3b10a40
        MockSmnLowLevelBus shBus;
        R8AmdPlatformContext shCtx; shCtx.isShimada = true; shCtx.isTr5 = true; shCtx.logicalCpus = 1u;
        R8LiveAmdSmuTransport shSmu(shBus, shCtx, R84S03Mode::SafeHardwareWrite);
        assert(shSmu.setOcMode(true) == 0);
        assert(assertHasSmnWrite(shBus, 0x03b109c4u, 1u));
        assert(assertHasSmnWrite(shBus, 0x03b10930u, 0x24u));
        assert(!assertHasSmnWrite(shBus, 0x03b10924u, 0x24u));
        shBus.smnWrites.clear();
        assert(shSmu.setPboFmaxOffset(150u) == 0);
        assert(assertHasSmnWrite(shBus, 0x03b10a40u, 150u));
        assert(assertHasSmnWrite(shBus, 0x03b10924u, 0x70u));
    }

    // 2. Zen 5 9-bit SVI3 VID decoding in decodeAmdMsrC0010293 & 9-bit AmdPStateConfig::vid
    {
        // fid12 = 0x44c (1100 -> 5500 MHz), vid9 = 0x101 (257 -> 257*5 + 245 = 1530 mV)
        const std::uint64_t msr9Bit = (UINT64_C(1) << 32) | (UINT64_C(1) << 14) | UINT64_C(0x44c);
        AmdVfCoreSample s5;
        assert(decodeAmdMsrC0010293(msr9Bit, s5, true) == 0);
        assert(s5.freqMhz == 5500u && s5.vidMv == 1530u);

        // Max 9-bit VID (511 = 0x1ff -> 511*5 + 245 = 2800 mV)
        const std::uint64_t msrMax9 = (UINT64_C(1) << 32) | (UINT64_C(0xff) << 14) | UINT64_C(0x44c);
        assert(decodeAmdMsrC0010293(msrMax9, s5, true) == 0);
        assert(s5.vidMv == 2800u);

        // Pre-Zen5 keeps 8-bit VID (ignores bit 32)
        const std::uint64_t z4WithBit32 = (UINT64_C(1) << 32) | (UINT64_C(200) << 14) | (UINT64_C(8) << 8) | UINT64_C(200);
        AmdVfCoreSample s4;
        assert(decodeAmdMsrC0010293(z4WithBit32, s4, false) == 0);
        assert(s4.freqMhz == 5000u && s4.vidMv == 1245u); // 200*5 + 245 = 1245, NOT 2525!

        // Offline r84-s03-amdvf capture with msr_c0010293_hi
        const PanelActionTable tbl = r84S03Actions();
        const PanelAction *vfAct = findPanelActionInTable(tbl, "global", "r84-s03-amdvf");
        assert(vfAct != nullptr);
        const auto vfJson = capture_json::Parser(
            "{\"mode\":\"safe\",\"is_zen5\":true,\"msr_c0010293_lo\":\"0x0000444c\","
            "\"msr_c0010293_hi\":\"0x00000001\",\"elapsed_sec\":10,\"worker_count\":2}").parse();
        BoardPanelResult vfRes;
        vfAct->decode(vfJson, vfRes, nullptr);
        assert(vfRes.fields[0].raw == "5500" && vfRes.fields[1].raw == "1530");

        // applyAmdPState with 9-bit raw cfg.vid on Zen 5 vs 8-bit cap on pre-Zen 5
        MockLowLevelBus bus;
        R8AmdPlatformContext grCtx; grCtx.isGranite = true; grCtx.logicalCpus = 1u;
        AmdPStateConfig cfg;
        cfg.pstateIndex = 0u; cfg.enable = true; cfg.fid = 0x44cu; cfg.vid = 0x104u; // 260
        assert(applyAmdPState(grCtx, cfg, bus).error == 0);
        const std::uint64_t raw260 = bus.msrs[MockLowLevelBus::msrKey(0u, 0xc0010064u)];
        assert(((raw260 >> 32) & 1u) == 1u);
        assert(((raw260 >> 14) & 0xffu) == 0x04u);

        // Writing raw 8-bit VID (<256) on Zen 5 MUST clear stale bit 32!
        cfg.vid = 0x40u;
        assert(applyAmdPState(grCtx, cfg, bus).error == 0);
        const std::uint64_t raw64 = bus.msrs[MockLowLevelBus::msrKey(0u, 0xc0010064u)];
        assert(((raw64 >> 32) & 1u) == 0u);
        assert(((raw64 >> 14) & 0xffu) == 0x40u);

        // Out-of-range VID rejected: >511 on Zen 5, >255 on pre-Zen 5
        cfg.vid = 512u;
        assert(applyAmdPState(grCtx, cfg, bus).error == -EINVAL);
        R8AmdPlatformContext raphCtx; raphCtx.isRaphael = true; raphCtx.logicalCpus = 1u;
        cfg.fid = 0xa0u; cfg.did = 8u; cfg.vid = 256u;
        assert(applyAmdPState(raphCtx, cfg, bus).error == -EINVAL);
    }

    // 3. CPUID 0x8000001D L3 detection (9950X3D2 dual-V-Cache, 9950X3D asymmetric, 9950X, 9800X3D) + flush cap
    {
        auto buildGraniteBus = [](unsigned logicalCpus, unsigned threadsPerCore,
                                  const std::string &brand,
                                  std::uint32_t ccd0Sets, std::uint32_t ccd1Sets,
                                  unsigned sharingCap) -> MockLowLevelBus {
            MockLowLevelBus b;
            b.pci32[MockLowLevelBus::pciKey(0, 0, 0, 0)] = 0x14d81022u;
            seedMockBrandLeaves(b, brand);
            const std::map<std::uint32_t, CpuIdReply> brandLeaves = b.cpuidLeaves;
            b.cpuidFn = [logicalCpus, threadsPerCore, ccd0Sets, ccd1Sets, sharingCap, brandLeaves](
                            unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) -> CpuIdReply {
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
                    const auto it = brandLeaves.find(leaf);
                    return (it != brandLeaves.end()) ? it->second : CpuIdReply();
                }
                if (leaf == 0x80000008u) {
                    CpuIdReply r; r.words[0] = 0x00003030u; r.words[2] = logicalCpus - 1u; return r;
                }
                if (leaf == 0x8000001eu) {
                    CpuIdReply r; r.words[0] = cpu; r.words[1] = ((threadsPerCore - 1u) << 8); return r;
                }
                if (leaf == 0x8000001du) {
                    if (subleaf == 0u) { CpuIdReply r; r.words[0] = 1u | (1u << 5); return r; } // L1D
                    if (subleaf == 1u) { CpuIdReply r; r.words[0] = 2u | (1u << 5); return r; } // L1I
                    if (subleaf == 2u) { CpuIdReply r; r.words[0] = 3u | (2u << 5); return r; } // L2
                    if (subleaf == 3u) {
                        const bool isCcd1 = (cpu >= sharingCap);
                        return makeL3Leaf(isCcd1 ? ccd1Sets : ccd0Sets, 16u, 64u, sharingCap);
                    }
                    return CpuIdReply(); // type=0 terminator
                }
                return CpuIdReply();
            };
            return b;
        };

        // 9950X3D2: 16C SMT-off (16L/16P/2 CCD), 96 MiB x 2 = 192 MiB (98304 sets * 16 ways * 64 B)
        MockLowLevelBus b9950x3d2 = buildGraniteBus(16u, 1u, "AMD Ryzen 9 9950X3D2 16-Core Processor", 98304u, 98304u, 8u);
        R8AmdPlatformContext ctxDual;
        assert(detectAmdPlatformContext(b9950x3d2, ctxDual) == 0);
        assert(ctxDual.isGranite && ctxDual.logicalCpus == 16u && ctxDual.physicalCores == 16u && ctxDual.ccxCount == 2u);
        assert(ctxDual.l3PerCcdBytes == UINT64_C(100663296));
        assert(ctxDual.l3TotalBytes == UINT64_C(201326592));
        assert(ctxDual.isX3d && ctxDual.isDualX3d);
        assert(recommendedFlushCacheX3dWords(ctxDual) == kAmdX3dFlushDualX3dWords);
        assert(kAmdX3dFlushDualX3dWords == 33554432u); // 256 MiB (32 Mi words)

        // 9950X3D asymmetric: CCD0 = 96 MiB (98304 sets), CCD1 = 32 MiB (32768 sets) -> 128 MiB, isX3d=true, isDualX3d=false!
        MockLowLevelBus b9950x3d = buildGraniteBus(16u, 1u, "AMD Ryzen 9 9950X3D 16-Core Processor", 98304u, 32768u, 8u);
        R8AmdPlatformContext ctxAsym;
        assert(detectAmdPlatformContext(b9950x3d, ctxAsym) == 0);
        assert(ctxAsym.l3PerCcdBytes == UINT64_C(100663296));
        assert(ctxAsym.l3TotalBytes == UINT64_C(134217728));
        assert(ctxAsym.isX3d && !ctxAsym.isDualX3d);
        assert(recommendedFlushCacheX3dWords(ctxAsym) == kAmdX3dFlushElfDefaultWords); // ELF-compatible default!

        // 9950X non-X3D: CCD0 = 32 MiB, CCD1 = 32 MiB -> 64 MiB, isX3d=false, isDualX3d=false
        MockLowLevelBus b9950x = buildGraniteBus(16u, 1u, "AMD Ryzen 9 9950X 16-Core Processor", 32768u, 32768u, 8u);
        R8AmdPlatformContext ctxNonX3d;
        assert(detectAmdPlatformContext(b9950x, ctxNonX3d) == 0);
        assert(ctxNonX3d.l3PerCcdBytes == UINT64_C(33554432));
        assert(ctxNonX3d.l3TotalBytes == UINT64_C(67108864));
        assert(!ctxNonX3d.isX3d && !ctxNonX3d.isDualX3d);

        // 9800X3D single-CCD X3D: 8C -> 96 MiB, isX3d=true, isDualX3d=false
        MockLowLevelBus b9800x3d = buildGraniteBus(8u, 1u, "AMD Ryzen 7 9800X3D 8-Core Processor", 98304u, 0u, 8u);
        R8AmdPlatformContext ctxSingleX3d;
        assert(detectAmdPlatformContext(b9800x3d, ctxSingleX3d) == 0);
        assert(ctxSingleX3d.ccxCount == 1u && ctxSingleX3d.l3TotalBytes == UINT64_C(100663296));
        assert(ctxSingleX3d.isX3d && !ctxSingleX3d.isDualX3d);

        // flushCacheX3dBounded safe cap = 256 MiB (33554432 words)
        std::int32_t sum = 0;
        assert(flushCacheX3dBounded(kAmdX3dFlushSafeMaxWords + 1u, R84S03Mode::SafeHardwareWrite, sum) == -ENOMEM);
    }

    // 4. Granite Ridge SKU detection & resolveAmdVfButtonDispatch
    {
        assert(isKnownGraniteBrandSku("AMD Ryzen 9 9950X3D2 16-Core Processor"));
        assert(isKnownGraniteBrandSku("AMD Ryzen 9 9950X3D 16-Core Processor"));
        assert(isKnownGraniteBrandSku("AMD Ryzen 9 9950X 16-Core Processor"));
        assert(isKnownGraniteBrandSku("AMD Ryzen 7 9800X3D 8-Core Processor"));
        assert(!isKnownGraniteBrandSku("AMD Ryzen 9 7950X3D 16-Core Processor"));
        assert(isKnownRaphaelBrandSku("AMD Ryzen 9 9950X3D2 16-Core Processor"));
        assert(isKnownRaphaelBrandSku("AMD Ryzen 9 7950X3D 16-Core Processor"));

        R8AmdPlatformContext grCtx;
        grCtx.isGranite = true;
        grCtx.isRaphael = false;
        const auto dFreq = resolveAmdVfButtonDispatch(grCtx, AmdVfButton::GetMaxFreq);
        assert(dFreq.usesRaphaelPath && std::string(dFreq.helperName) == "get_output+scaleit");
        const auto dSp = resolveAmdVfButtonDispatch(grCtx, AmdVfButton::GetSp);
        assert(dSp.usesRaphaelPath && std::string(dSp.helperName) == "raphael_pred");
        const auto dSc = resolveAmdVfButtonDispatch(grCtx, AmdVfButton::GetScaling);
        assert(dSc.usesRaphaelPath && std::string(dSc.helperName) == "raphael_scaling_charts");
    }

    // 5. evaluateByCoreStep 2-CCD 16-core fix (9950X3D2: 2 CCD x 8 cores, NEVER writes CCD 2 & 3!)
    {
        std::vector<ByCoreRuleRow> coreRules;
        assert(parseByCoreCsv("2,5500,5400,5300,5200,1260\n", coreRules) == 0);
        std::vector<ByCoreRuleRow> tempRules;
        // Temp rule at 70C MUST NOT be falsely triggered by unused CCX2/CCX3 (99C sentinel)!
        assert(parseByCoreCsv("70,4800,4800,4800,4800,1150\n", tempRules) == 0);

        ByCoreTelemetry tele;
        tele.coreCount = 16u;
        tele.ccxCount = 2u; // 2 CCD x 8 cores!
        tele.coreC0Pct = {95.0f, 90.0f, 10.0f, 5.0f}; // 2 loaded cores
        tele.packagePowerW = 120.0f;
        // CCD0 = cores 0..7 (peak at core 7 = 66C); CCD1 = cores 8..15 (peak at core 14 = 62C)
        for (std::size_t i = 0; i < 16u; ++i) tele.coreTempC[i] = 55.0f;
        tele.coreTempC[7] = 66.0f;
        tele.coreTempC[14] = 62.0f;

        MockSmu smu;
        std::string logOut;
        assert(evaluateByCoreStep(coreRules, {}, tempRules, tele, smu, logOut) == 0);
        // MUST write ONLY CCD 0 and CCD 1 (NEVER invalid CCD 2 or CCD 3!)
        assert(smu.perCcxWrites.size() == 2u);
        assert(smu.perCcxWrites[0].first == 0 && smu.perCcxWrites[0].second == 5500);
        assert(smu.perCcxWrites[1].first == 1 && smu.perCcxWrites[1].second == 5400);
        assert(smu.lastOcVidMv == 1260);
        assert(logOut.find("CCX0 Temp: 66C") != std::string::npos);
        assert(logOut.find("CCX1 Temp: 62C") != std::string::npos);
        assert(logOut.find("CCX2 Temp:") == std::string::npos);
        assert(logOut.find("CCX3 Temp:") == std::string::npos);
    }
}

// ============================================================================
// Group 10: R14 writePercoreCppc Explicit Presence Mask & Zero-Restore Guard
// ============================================================================
void testR14PercoreCppcExplicitMaskRegressions() {
    MockLowLevelBus bus;
    // Family 0x1A Zen 5 PState0 = 5500 MHz (fid12 = 0x44c -> 1100 * 5 = 5500 MHz)
    bus.cpuidLeaves[0x00000001u].words[0] = 0x00b40f40u;
    bus.msrs[MockLowLevelBus::msrKey(15u, 0xc0010064u)] = UINT64_C(0x800000004ab3444c);
    // Upper 32 bits sentinel + maxPerf=171 (0xab), nomPerf=171 (0xab), desPerf=0, epp=0
    const std::uint64_t hiBits = UINT64_C(0x1234567800000000);
    bus.msrs[MockLowLevelBus::msrKey(15u, 0xc00102b3u)] = hiBits | UINT64_C(0x0000abab);

    PercoreCppcState rd;
    assert(readPercoreCppc(15u, bus, R84S03Mode::SafeHardwareWrite, rd) == 0);
    assert(rd.p0FreqMhz == 5500u && rd.maxPerf == 171u && rd.nomPerf == 171u &&
           rd.desPerf == 0u && rd.epp == 0u && rd.freqMhz == 5475u);
    assert(!rd.hasMaxPerf && !rd.hasNomPerf && !rd.hasDesPerf && !rd.hasEpp);

    // 1. Explicit epp=1 ONLY MUST preserve existing maxPerf=171 (NEVER clobber to 0!)
    {
        PercoreCppcState req;
        req.epp = 1u;
        req.hasEpp = true;
        assert(writePercoreCppc(15u, req, bus, R84S03Mode::SafeHardwareWrite) == 0);
        assert(bus.msrs[MockLowLevelBus::msrKey(15u, 0xc00102b3u)] == (hiBits | UINT64_C(0x0100abab)));
        assert(readPercoreCppc(15u, bus, R84S03Mode::SafeHardwareWrite, rd) == 0);
        assert(rd.maxPerf == 171u && rd.nomPerf == 171u && rd.desPerf == 0u && rd.epp == 1u && rd.freqMhz == 5475u);
    }

    // 2. Explicit epp=0 ONLY MUST clear epp 1 -> 0 while preserving maxPerf=171 (ignoring unmasked fields!)
    {
        PercoreCppcState req;
        req.freqMhz = 4200u; // unmasked: MUST be ignored because hasMaxPerf == false
        req.maxPerf = 55u;   // unmasked: MUST be ignored
        req.nomPerf = 66u;   // unmasked: MUST be ignored
        req.desPerf = 77u;   // unmasked: MUST be ignored
        req.epp = 0u;
        req.hasEpp = true;
        assert(writePercoreCppc(15u, req, bus, R84S03Mode::SafeHardwareWrite) == 0);
        assert(bus.msrs[MockLowLevelBus::msrKey(15u, 0xc00102b3u)] == (hiBits | UINT64_C(0x0000abab)));
        assert(readPercoreCppc(15u, bus, R84S03Mode::SafeHardwareWrite, rd) == 0);
        assert(rd.maxPerf == 171u && rd.nomPerf == 171u && rd.desPerf == 0u && rd.epp == 0u && rd.freqMhz == 5475u);
    }

    // 3. Explicit desPerf=0 and nomPerf=0 MUST write 0 cleanly while preserving maxPerf & epp
    {
        bus.msrs[MockLowLevelBus::msrKey(15u, 0xc00102b3u)] = hiBits | UINT64_C(0x0764abab);
        PercoreCppcState req;
        req.desPerf = 0u;
        req.nomPerf = 0u;
        req.hasDesPerf = true;
        req.hasNomPerf = true;
        assert(writePercoreCppc(15u, req, bus, R84S03Mode::SafeHardwareWrite) == 0);
        assert(bus.msrs[MockLowLevelBus::msrKey(15u, 0xc00102b3u)] == (hiBits | UINT64_C(0x070000ab)));

        // readPercoreCppc still guards nomPerf==0 with -EINVAL while populating raw fields
        PercoreCppcState zeroNomRd;
        assert(readPercoreCppc(15u, bus, R84S03Mode::SafeHardwareWrite, zeroNomRd) == -EINVAL);
        assert(zeroNomRd.p0FreqMhz == 5500u && zeroNomRd.freqMhz == 0u &&
               zeroNomRd.maxPerf == 171u && zeroNomRd.nomPerf == 0u &&
               zeroNomRd.desPerf == 0u && zeroNomRd.epp == 7u);
    }

    // 4. Explicit freqMhz > 0 with explicit nomPerf=0 MUST reject with -EINVAL without modifying MSR
    {
        bus.msrs[MockLowLevelBus::msrKey(15u, 0xc00102b3u)] = hiBits | UINT64_C(0x0764abab);
        PercoreCppcState req;
        req.freqMhz = 4500u;
        req.nomPerf = 0u;
        req.hasMaxPerf = true;
        req.hasNomPerf = true;
        assert(writePercoreCppc(15u, req, bus, R84S03Mode::SafeHardwareWrite) == -EINVAL);
        assert(bus.msrs[MockLowLevelBus::msrKey(15u, 0xc00102b3u)] == (hiBits | UINT64_C(0x0764abab)));
    }

    // 5. Explicit maxPerf=170 (and maxPerf=0) updates ONLY bits [7:0]
    {
        bus.msrs[MockLowLevelBus::msrKey(15u, 0xc00102b3u)] = hiBits | UINT64_C(0x0564abab);
        PercoreCppcState req;
        req.maxPerf = 170u;
        req.hasMaxPerf = true;
        assert(writePercoreCppc(15u, req, bus, R84S03Mode::SafeHardwareWrite) == 0);
        assert(bus.msrs[MockLowLevelBus::msrKey(15u, 0xc00102b3u)] == (hiBits | UINT64_C(0x0564abaa)));
        assert(readPercoreCppc(15u, bus, R84S03Mode::SafeHardwareWrite, rd) == 0);
        assert(rd.maxPerf == 170u && rd.freqMhz == 5425u && rd.nomPerf == 171u && rd.desPerf == 100u && rd.epp == 5u);

        req.maxPerf = 0u;
        assert(writePercoreCppc(15u, req, bus, R84S03Mode::SafeHardwareWrite) == 0);
        assert(bus.msrs[MockLowLevelBus::msrKey(15u, 0xc00102b3u)] == (hiBits | UINT64_C(0x0564ab00)));
    }

    // 6. GUI all-4-flags-set write clears desPerf and epp back to 0 while keeping raw maxPerf & nomPerf
    {
        bus.msrs[MockLowLevelBus::msrKey(15u, 0xc00102b3u)] = hiBits | UINT64_C(0x2233abab);
        PercoreCppcState guiReq;
        guiReq.freqMhz = 0u;
        guiReq.maxPerf = 171u;
        guiReq.nomPerf = 171u;
        guiReq.desPerf = 0u;
        guiReq.epp = 0u;
        guiReq.hasMaxPerf = true;
        guiReq.hasNomPerf = true;
        guiReq.hasDesPerf = true;
        guiReq.hasEpp = true;
        assert(writePercoreCppc(15u, guiReq, bus, R84S03Mode::SafeHardwareWrite) == 0);
        assert(bus.msrs[MockLowLevelBus::msrKey(15u, 0xc00102b3u)] == (hiBits | UINT64_C(0x0000abab)));
    }

    // 7. Legacy caller (explicitMask == false) retains backward compatibility
    {
        bus.msrs[MockLowLevelBus::msrKey(15u, 0xc00102b3u)] = hiBits | UINT64_C(0x0564abab);
        PercoreCppcState legacyReq;
        legacyReq.maxPerf = 170u;
        assert(writePercoreCppc(15u, legacyReq, bus, R84S03Mode::SafeHardwareWrite) == 0);
        assert(bus.msrs[MockLowLevelBus::msrKey(15u, 0xc00102b3u)] == (hiBits | UINT64_C(0x0564abaa)));
    }

    // 8. readPercoreCppc resets out cleanly when second MSR read (0xC00102B3) fails
    {
        bus.failMsrReadReg = 0xc00102b3u;
        bus.failMsrReadErr = -EINVAL;
        PercoreCppcState failRd;
        failRd.p0FreqMhz = 9999u;
        assert(readPercoreCppc(15u, bus, R84S03Mode::SafeHardwareWrite, failRd) == -EINVAL);
        assert(failRd.p0FreqMhz == 0u && failRd.maxPerf == 0u && failRd.nomPerf == 0u);
        bus.failMsrReadReg = 0u;
    }
}

// ============================================================================
// Group 11: R16 Symmetric AMD-Only -ENODEV Guards, Hygon Allow & Intel ccx_count == 0
// ============================================================================
CpuIdReply makeCpuVendorLeaf0(const char vendor[12]) {
    CpuIdReply r;
    r.words[0] = 0x16u;
    auto pack4 = [](const char *p) -> std::uint32_t {
        return static_cast<std::uint32_t>(static_cast<unsigned char>(p[0])) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(p[1])) << 8) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(p[2])) << 16) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(p[3])) << 24);
    };
    r.words[1] = pack4(vendor + 0); // EBX
    r.words[3] = pack4(vendor + 4); // EDX
    r.words[2] = pack4(vendor + 8); // ECX
    return r;
}

void testR16AmdOnlyEnodevGuardsAndIntelCcxZero() {
    const CpuIdReply kIntelLeaf0 = makeCpuVendorLeaf0("GenuineIntel");
    const CpuIdReply kHygonLeaf0 = makeCpuVendorLeaf0("HygonGenuine");

    // 1. detectAmdPlatformContext on Intel host: exempt, isAmd=false, ccxCount=0, logical/physical untouched
    {
        MockLowLevelBus bus;
        bus.pci32[MockLowLevelBus::pciKey(0, 0, 0, 0)] = 0x34518086u;
        bus.cpuidLeaves[0x00000000u] = kIntelLeaf0;
        R8AmdPlatformContext ctx;
        assert(detectAmdPlatformContext(bus, ctx) == 0);
        assert(!ctx.isAmd && ctx.ccxCount == 0u);
        assert(ctx.logicalCpus == 16u && ctx.physicalCores == 8u);
    }

    // 2. GenuineIntel refused with -ENODEV and ZERO hardware bus/EC/SMBus/SMU ops across all live core helpers
    {
        MockLowLevelBus bus;
        bus.cpuidLeaves[0x00000000u] = kIntelLeaf0;
        MockSmnLowLevelBus smnBus;
        smnBus.cpuidLeaf0 = kIntelLeaf0;
        MockEc ec;
        MockSmbus ecSmb;
        MockSmu mockSmu;
        R8AmdPlatformContext ctx;
        ctx.isGranite = true;
        ctx.logicalCpus = 4u;

        // lockAmdTscAllThreads
        assert(lockAmdTscAllThreads(bus, 4u) == -ENODEV);
        assert(bus.totalBusOps == 0);

        // R8LiveAmdSmuTransport: biosSmuCmd, mp1SmuCmd, testSmcCmd, setOcMode, setOcVidMv, setAllCoreFreqMhz
        R8LiveAmdSmuTransport liveSmu(smnBus, ctx, R84S03Mode::SafeHardwareWrite);
        assert(liveSmu.biosSmuCmd(0x24u, 1u).transportError == -ENODEV);
        assert(liveSmu.mp1SmuCmd(0x70u, 200u).transportError == -ENODEV);
        assert(liveSmu.testSmcCmd(0u, 0x36u, false).transportError == -ENODEV);
        assert(liveSmu.setOcMode(true) == -ENODEV);
        assert(liveSmu.setOcVidMv(1250) == -ENODEV);
        assert(liveSmu.setAllCoreFreqMhz(5200) == -ENODEV);
        assert(smnBus.totalBusOps == 0 && liveSmu.trace().empty());

        // readStrixHaloPmTable
        R8StrixHaloPmSnapshot snap;
        assert(readStrixHaloPmTable(bus, UINT64_C(0x100000), 8u, R84S03Mode::SafeHardwareWrite, snap) == -ENODEV);
        assert(!snap.same_boot_verified && !snap.physical_unit_verified);
        assert(bus.totalBusOps == 0);

        // applyPerfBiasPreset (must refuse BEFORE flushCacheX3d and MSR writes)
        const CpuFunctionsStatus pbSt = applyPerfBiasPreset(
            ctx, PerfBiasPreset::SevenZip8Dimm, bus, mockSmu, R84S03Mode::SafeHardwareWrite);
        assert(pbSt.error == -ENODEV && bus.totalBusOps == 0 && mockSmu.flushCalls == 0u);

        // readFchBclk (backends 0, 1, 2)
        double mhz = 999.0;
        for (int backend = 0; backend <= 2; ++backend) {
            assert(readFchBclk(backend, bus, &ecSmb, R84S03Mode::SafeHardwareWrite, mhz, 4u) == -ENODEV);
            assert(mhz == 0.0);
        }
        assert(bus.totalBusOps == 0 && ecSmb.readCount == 0 && ecSmb.writeCount == 0);

        // applyFchBclk (backends 0, 1, 2)
        for (int backend = 0; backend <= 2; ++backend) {
            const CpuFunctionsStatus bclkSt = applyFchBclk(
                backend, 102.0, 100.0, bus, &ec, &ecSmb, R84S03Mode::SafeHardwareWrite, 4u);
            assert(bclkSt.error == -ENODEV);
        }
        assert(bus.totalBusOps == 0 && ec.writeCount == 0 && ecSmb.readCount == 0 && ecSmb.writeCount == 0);

        // applyAmdPState
        AmdPStateConfig psCfg;
        psCfg.pstateIndex = 0u;
        psCfg.enable = true;
        psCfg.fid = 0x44cu;
        psCfg.vid = 0x80u;
        assert(applyAmdPState(ctx, psCfg, bus).error == -ENODEV);
        assert(bus.totalBusOps == 0);

        // applySmuioField
        assert(applySmuioField("1", 0u, 0u, 0u, 0x10u, 0u, 4u, bus).error == -ENODEV);
        assert(bus.totalBusOps == 0);

        // readPercoreCppc & writePercoreCppc
        PercoreCppcState cppc;
        assert(readPercoreCppc(0u, bus, R84S03Mode::SafeHardwareWrite, cppc) == -ENODEV);
        cppc.epp = 1u;
        cppc.hasEpp = true;
        assert(writePercoreCppc(0u, cppc, bus, R84S03Mode::SafeHardwareWrite) == -ENODEV);
        assert(bus.totalBusOps == 0);
    }

    // 3. HygonGenuine host is ALLOWED across all guarded core helpers
    {
        MockLowLevelBus bus;
        bus.cpuidLeaves[0x00000000u] = kHygonLeaf0;
        bus.mmio32[UINT64_C(0xfed80e10)] = (4u << 4); // LUT idx 4 -> 100 MHz
        bus.msrs[MockLowLevelBus::msrKey(0u, 0xc0010064u)] = (8u << 8) | 0xa0u; // 4000 MHz
        bus.msrs[MockLowLevelBus::msrKey(0u, 0xc00102b3u)] = (166u << 8) | 166u;
        MockSmnLowLevelBus smnBus;
        smnBus.cpuidLeaf0 = kHygonLeaf0;
        MockEc ec;
        MockSmbus ecSmb;
        MockSmu mockSmu;
        R8AmdPlatformContext ctx;
        ctx.isRaphael = true;
        ctx.logicalCpus = 1u;

        std::string vendor;
        assert(r8RequireAmdCpu(bus, &vendor) == 0 && vendor == "HygonGenuine");
        assert(lockAmdTscAllThreads(bus, 1u) == 0);

        R8LiveAmdSmuTransport liveSmu(smnBus, ctx, R84S03Mode::SafeHardwareWrite);
        assert(liveSmu.biosSmuCmd(0x24u, 1u).transportError == 0);
        assert(liveSmu.mp1SmuCmd(0x70u, 100u).transportError == 0);
        assert(liveSmu.testSmcCmd(0u, 0x36u, false).transportError == 0);

        R8StrixHaloPmSnapshot snap;
        assert(readStrixHaloPmTable(bus, UINT64_C(0x100000), 1u, R84S03Mode::SafeHardwareWrite, snap) == 0);
        assert(applyPerfBiasPreset(ctx, PerfBiasPreset::Defaults, bus, mockSmu, R84S03Mode::SafeHardwareWrite).error == 0);

        double mhz = 0.0;
        assert(readFchBclk(0, bus, &ecSmb, R84S03Mode::SafeHardwareWrite, mhz, 1u) == 0 && mhz > 90.0);
        assert(applyFchBclk(0, 100.5, 100.0, bus, &ec, &ecSmb, R84S03Mode::SafeHardwareWrite, 1u).error == 0);

        AmdPStateConfig psCfg;
        psCfg.pstateIndex = 0u;
        psCfg.enable = true;
        psCfg.fid = 0xa0u;
        psCfg.did = 8u;
        psCfg.vid = 0x40u;
        assert(applyAmdPState(ctx, psCfg, bus).error == 0);
        assert(applySmuioField("1", 0u, 0u, 0u, 0x10u, 0u, 4u, bus).error == 0);

        PercoreCppcState cppc;
        assert(readPercoreCppc(0u, bus, R84S03Mode::SafeHardwareWrite, cppc) == 0);
        cppc.epp = 1u;
        cppc.hasEpp = true;
        assert(writePercoreCppc(0u, cppc, bus, R84S03Mode::SafeHardwareWrite) == 0);
    }
}

} // namespace

int main() {
    testStrixHaloPmAndAm3();
    testPlatformDetectionAndMainWindow();
    testCpuFunctionsAllR8Diffs();
    testSmallClassesAndByCore();
    testXfrSimAndAmdVf();
    testPanelActionRegistryAndDecoders();
    testR10Wave2D06Regressions();
    testR11Zen5GraniteDetectAndFid12();
    testR13DualX3dAnd9BitVidRegressions();
    testR14PercoreCppcExplicitMaskRegressions();
    testR16AmdOnlyEnodevGuardsAndIntelCcxZero();
    std::cout << "r84_s03_core_test: 11 scenario groups passed (all 17 S03 classes, Strix Halo PM/AM3, 15 legacy quirks, 11 registry actions, R10/R11/R13/R14/R16 regressions)\n";
    return 0;
}
