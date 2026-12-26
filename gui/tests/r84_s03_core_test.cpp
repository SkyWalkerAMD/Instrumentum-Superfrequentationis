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
    std::vector<std::pair<unsigned, std::pair<std::uint32_t, std::uint64_t>>> msrWriteLog;
    int failMsrWriteOnCall = -1;
    int msrWriteCalls = 0;
    int failMmioReadAtOffset = -1;

    static std::uint64_t msrKey(unsigned cpu, std::uint32_t reg) {
        return (static_cast<std::uint64_t>(cpu) << 32) | reg;
    }
    static std::uint32_t pciKey(unsigned b, unsigned d, unsigned f, std::uint16_t off) {
        return (b << 24) | (d << 19) | (f << 16) | off;
    }

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0; return 0; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return 0; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }
    int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
        if (failMmioReadAtOffset >= 0 && phys == static_cast<std::uint64_t>(failMmioReadAtOffset)) {
            return -EIO;
        }
        const auto it = mmio32.find(phys);
        out = (it != mmio32.end()) ? it->second : 0u;
        return 0;
    }
    int memWrite(std::uint64_t phys, int, std::uint64_t value) override {
        mmio32[phys] = static_cast<std::uint32_t>(value & UINT64_C(0xffffffff));
        return 0;
    }
    int pciRead(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t &out) override {
        const auto it = pci32.find(pciKey(b, d, f, off));
        out = (it != pci32.end()) ? it->second : 0u;
        return 0;
    }
    int pciWrite(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t val) override {
        pci32[pciKey(b, d, f, off)] = val;
        return 0;
    }
    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        const auto it = msrs.find(msrKey(cpu, reg));
        out = (it != msrs.end()) ? it->second : 0u;
        return 0;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        ++msrWriteCalls;
        if (failMsrWriteOnCall == msrWriteCalls) return -EIO;
        msrs[msrKey(cpu, reg)] = value;
        msrWriteLog.push_back(std::make_pair(cpu, std::make_pair(reg, value)));
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { return CpuIdReply(); }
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
    int perCoreCalls = 0;
    int legacyCoAllCalls = 0;
    int legacyCoPerCoreCalls = 0;

    R8AmdSmuReply biosSmuCmd(std::uint8_t cmd, std::uint64_t arg) override {
        biosCmds.push_back(std::make_pair(cmd, arg));
        R8AmdSmuReply r; r.transportError = transportError; r.smuStatus = nextSmuStatus; r.data = nextData; return r;
    }
    R8AmdSmuReply mp1SmuCmd(std::uint8_t cmd, std::uint32_t arg) override {
        mp1Cmds.push_back(std::make_pair(cmd, arg));
        R8AmdSmuReply r; r.transportError = transportError; r.smuStatus = nextSmuStatus; r.data = nextData; return r;
    }
    R8AmdSmuReply testSmcCmd(std::uint32_t arg, std::uint32_t cmd, bool) override {
        testCmds.push_back(std::make_pair(cmd, arg));
        R8AmdSmuReply r; r.transportError = transportError; r.smuStatus = nextSmuStatus; r.data = nextData; return r;
    }
    int setOcMode(bool enable) override {
        if (transportError != 0) return transportError;
        ocEnabled = enable; ++ocModeCalls; return 0;
    }
    int setOcVidMv(int mv) override {
        if (ocVidError != 0) return ocVidError;
        lastOcVidMv = mv; return 0;
    }
    int setAllCoreFreqMhz(int mhz) override {
        if (transportError != 0) return transportError;
        lastAllCoreMhz = mhz; allCoreFreqWrites.push_back(mhz); return 0;
    }
    int setPerCcxFreqMhz(int ccx, int mhz) override {
        if (perCcxErrorAtCall == static_cast<int>(perCcxWrites.size()) + 1) return -EIO;
        perCcxWrites.push_back(std::make_pair(ccx, mhz)); return 0;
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
    assert(evaluateByCoreStep(rows, powerRules, tempRules, tele, smu, log) == 0);
    assert(smu.ocEnabled && smu.lastOcVidMv == 1150 && smu.perCcxWrites.size() == 4u);
    assert(smu.perCcxWrites[0].second == 4900 && smu.perCcxWrites[3].second == 4650);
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
}

} // namespace

int main() {
    testStrixHaloPmAndAm3();
    testPlatformDetectionAndMainWindow();
    testCpuFunctionsAllR8Diffs();
    testSmallClassesAndByCore();
    testXfrSimAndAmdVf();
    testPanelActionRegistryAndDecoders();
    std::cout << "r84_s03_core_test: 6 scenario groups passed (all 17 S03 classes, Strix Halo PM/AM3, 15 legacy quirks, 11 registry actions)\n";
    return 0;
}
