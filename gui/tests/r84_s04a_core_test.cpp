// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s04a_intel_ctl.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;
using namespace octool::core::r84_s04a;

namespace {

// ============================================================================
// Deterministic Mock Backend (Zero Wall-Clock Sleep, Zero OS/Hardware Calls)
// ============================================================================

struct BusOp {
    std::string kind;
    unsigned cpu = 0u;
    std::uint64_t addr = 0u;
    std::uint64_t value = 0u;
    int width = 0;

    BusOp() = default;
    BusOp(const std::string &k, unsigned c, std::uint64_t a, std::uint64_t v, int w)
        : kind(k), cpu(c), addr(a), value(v), width(w) {}
};

class MockClock final : public R8Clock {
public:
    std::uint64_t now = 0u;
    std::vector<std::uint32_t> delays;
    int forceError = 0;

    std::uint64_t nowUs() const override { return now; }
    int delayUs(std::uint32_t us) override {
        delays.push_back(us);
        now += us;
        return forceError;
    }
};

class MockLowLevelBus final : public R8LowLevelBus {
public:
    MockClock clk;
    std::map<std::pair<unsigned, std::uint32_t>, std::uint64_t> msrs;
    std::map<std::uint64_t, std::uint64_t> mmio;
    std::map<std::uint32_t, std::uint32_t> pci;
    std::vector<BusOp> trace;

    // OCMB MSR 0x150 responder state
    std::map<std::uint32_t, std::uint32_t> ocmbReadData;
    std::uint32_t lastOcmbCmd = 0u;
    std::uint32_t lastOcmbData = 0u;
    unsigned ocmbBusyPollsRemaining = 0u;
    unsigned ocmbBusyPollsPerCommand = 0u;
    bool ocmbForeverBusy = false;
    std::uint8_t ocmbStatusByte = 0u;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ocmbWrites;

    // MMIO 0x5da4 mailbox busy simulation
    bool mmioMailboxForeverBusy = false;
    int forceMmioReadError = 0;
    std::uint64_t forceMmioReadErrorAddr = 0u;

    static std::uint32_t pciKey(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off) {
        return ((bus & 0xffu) << 24) | ((dev & 0x1fu) << 19) | ((fn & 0x7u) << 16) | off;
    }

    void setPci(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off, std::uint32_t val) {
        pci[pciKey(bus, dev, fn, off)] = val;
    }

    int checkpoint() const override { return 0; }

    int ioRead(std::uint16_t port, int width, std::uint32_t &out) override {
        (void)port; (void)width; out = 0u; return 0;
    }
    int ioWrite(std::uint16_t port, int width, std::uint32_t value) override {
        (void)port; (void)width; (void)value; return 0;
    }
    int ecRead(std::uint8_t index, std::uint8_t &out) override {
        (void)index; out = 0u; return 0;
    }
    int ecWrite(std::uint8_t index, std::uint8_t value) override {
        (void)index; (void)value; return 0;
    }

    int memRead(std::uint64_t phys, int width, std::uint64_t &out) override {
        trace.push_back({"mem_r", 0u, phys, 0u, width});
        if (forceMmioReadError != 0 && phys == forceMmioReadErrorAddr) {
            out = 0u;
            return forceMmioReadError;
        }
        if (mmioMailboxForeverBusy && ((phys & 0xffffu) == 0x5da4u)) {
            out = 0x80000000ULL;
            return 0;
        }
        const auto it = mmio.find(phys);
        out = (it != mmio.end()) ? it->second : 0u;
        return 0;
    }

    int memWrite(std::uint64_t phys, int width, std::uint64_t value) override {
        trace.push_back({"mem_w", 0u, phys, value, width});
        if ((phys & 0xffffu) == 0x5da4u && !mmioMailboxForeverBusy) {
            // Simulate PCU completing BIOS mailbox command and clearing busy bit 31
            mmio[phys] = value & ~UINT64_C(0x80000000);
        } else {
            mmio[phys] = value;
        }
        return 0;
    }

    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int width, std::uint32_t &out) override {
        trace.push_back({"pci_r", 0u, pciKey(bus, dev, fn, off), 0u, width});
        const auto it = pci.find(pciKey(bus, dev, fn, off));
        out = (it != pci.end()) ? it->second : 0u;
        return 0;
    }

    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int width, std::uint32_t value) override {
        trace.push_back({"pci_w", 0u, pciKey(bus, dev, fn, off), value, width});
        pci[pciKey(bus, dev, fn, off)] = value;
        return 0;
    }

    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        if (reg == 0x150u) {
            std::uint32_t edx = ocmbStatusByte;
            if (ocmbForeverBusy) {
                edx |= 0x80000000u;
            } else if (ocmbBusyPollsRemaining > 0u) {
                --ocmbBusyPollsRemaining;
                edx |= 0x80000000u;
            }
            std::uint32_t eax = lastOcmbData;
            const auto it = ocmbReadData.find(lastOcmbCmd);
            if (it != ocmbReadData.end()) eax = it->second;
            out = (static_cast<std::uint64_t>(edx) << 32) | static_cast<std::uint64_t>(eax);
            trace.push_back({"msr_r", cpu, reg, out, 8});
            return 0;
        }
        const auto it = msrs.find({cpu, reg});
        out = (it != msrs.end()) ? it->second : 0u;
        trace.push_back({"msr_r", cpu, reg, out, 8});
        return 0;
    }

    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        trace.push_back({"msr_w", cpu, reg, value, 8});
        if (reg == 0x150u) {
            lastOcmbData = static_cast<std::uint32_t>(value & 0xffffffffu);
            lastOcmbCmd = static_cast<std::uint32_t>((value >> 32) & 0xffffffffu);
            ocmbBusyPollsRemaining = ocmbBusyPollsPerCommand;
            ocmbWrites.push_back({lastOcmbCmd, lastOcmbData});
            return 0;
        }
        msrs[{cpu, reg}] = value;
        return 0;
    }

    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) override {
        (void)cpu; (void)leaf; (void)subleaf;
        return CpuIdReply{};
    }

    R8Clock &clock() override { return clk; }
};

class MockEc final : public R8EcTransport {
public:
    int i2cReadRc = -ENODEV;
    std::uint8_t i2cReadByte = 0x5au;
    unsigned i2cReadCalls = 0u;

    int readEcRamByte(std::uint8_t, std::uint8_t, std::uint8_t &out) override { out = 0u; return 0; }
    int writeEcRamByte(std::uint8_t, std::uint8_t, std::uint8_t) override { return 0; }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0u; return 0; }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return 0; }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *buf, std::size_t len) override {
        ++i2cReadCalls;
        if (i2cReadRc != 0) return i2cReadRc;
        for (std::size_t i = 0u; i < len; ++i) buf[i] = i2cReadByte;
        return 0;
    }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return 0; }
};

class MockSmbus final : public R8SmbusI2cTransport {
public:
    int readByteRc = 0;
    std::uint8_t byteVal = 0x42u;
    std::vector<std::pair<std::uint8_t, std::uint8_t>> reads;

    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *) override {
        return readByteRc == 0 ? R8BusProbeStatus::Hit : R8BusProbeStatus::Miss;
    }
    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out, R8BusStatus *) override {
        reads.push_back({addr, cmd});
        if (readByteRc != 0) return readByteRc;
        out = byteVal;
        return 0;
    }
    int writeByte(std::uint8_t, std::uint8_t, std::uint8_t, R8BusStatus *) override { return 0; }
    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *) override { out = 0u; return 0; }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *) override { return 0; }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t, std::uint8_t *, std::size_t, R8BusStatus *) override { return 0; }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t, const std::uint8_t *, std::size_t, R8BusStatus *) override { return 0; }
    int resetController() override { return 0; }
};

class MockClkgen final : public R8Clkgen9595 {
public:
    float step = 0.0f;
    double cpuMhz = 100.0;
    double pcieMhz = 100.0;
    std::vector<double> appliedCpu;
    std::vector<double> appliedPcie;

    float getButtonStep() const override { return step; }
    void setButtonStep(float s) override { step = s; }
    int getCpuMhz(double &out) override { out = cpuMhz; return 0; }
    int getPcieMhz(double &out) override { out = pcieMhz; return 0; }
    int applyCpuMhz(double mhz) override { cpuMhz = mhz; appliedCpu.push_back(mhz); return 0; }
    int applyPcieMhz(double mhz) override { pcieMhz = mhz; appliedPcie.push_back(mhz); return 0; }
};

class MockDynFreq final : public R8DynamicFreqControl {
public:
    std::vector<int> calls;
    int forceError = 0;
    int setDynamicFreq(int modeValue) override {
        calls.push_back(modeValue);
        return forceError;
    }
};

class MockPciSysfs final : public R8PciSysfsController {
public:
    struct Call { std::uint16_t vid; std::uint16_t did; bool enable; };
    std::vector<Call> calls;
    int forceError = 0;
    int setDeviceEnabled(std::uint16_t vendorId, std::uint16_t deviceId, bool enable) override {
        calls.push_back({vendorId, deviceId, enable});
        return forceError;
    }
};

class MockProfileStore final : public R8ProfileStore {
public:
    std::map<std::string, std::vector<std::uint8_t>> files;
    int readBytes(const std::string &path, std::vector<std::uint8_t> &out) override {
        const auto it = files.find(path);
        if (it == files.end()) return -ENOENT;
        out = it->second;
        return 0;
    }
    int writeBytes(const std::string &path, const std::vector<std::uint8_t> &data) override {
        files[path] = data;
        return 0;
    }
};

class MockPlatformEnv final : public R8PlatformEnv {
public:
    std::string mobo = "ROG MAXIMUS APEX";
    std::string brand = "Intel Xeon 6980P";
    std::set<std::string> runningProcs;
    std::string motherboardName() const override { return mobo; }
    std::string cpuBrandString() const override { return brand; }
    bool isProcessRunning(const std::string &name) const override {
        return runningProcs.count(name) != 0u;
    }
};

class MockPrimer final : public R8PrimeStressControl {
public:
    unsigned stopCalls = 0u;
    int stressitCmdStop() override { ++stopCalls; return 0; }
};

class MockVrm final : public R8VrmController {
public:
    std::vector<std::pair<std::uint16_t, std::uint16_t>> wordWrites;
    R8VrmFamily family() const override { return R8VrmFamily::Vrm1356; }
    std::uint8_t address() const override { return 0xa0u; }
    int setLoopOrPage(std::uint8_t) override { return 0; }
    R8VrmTransferResult readWord(std::uint16_t) override { return R8VrmTransferResult{}; }
    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override {
        wordWrites.push_back({reg, value});
        R8VrmTransferResult r;
        r.writeAttempted = true;
        r.rawValue = value;
        return r;
    }
    R8VrmTransferResult readDword(std::uint16_t) override { return R8VrmTransferResult{}; }
    R8VrmTransferResult writeDword(std::uint16_t, std::uint32_t) override { return R8VrmTransferResult{}; }
    R8VrmTransferResult disableOcp(unsigned) override { return R8VrmTransferResult{}; }
    R8VrmTransferResult writeSvidCmd(std::uint8_t, std::uint8_t, std::uint32_t) override { return R8VrmTransferResult{}; }
};

R8CoreTopology makeSampleTopology(unsigned ccdCount = 2u) {
    R8CoreTopology t;
    t.logicalCores = 8u;
    t.physicalCores = 6u;
    t.pCoreCount = 4u;
    t.eCoreCount = 2u;
    t.ccdCount = ccdCount;
    t.overallSp = 128;
    t.coreTypes = {1u, 1u, 1u, 1u, 0u, 0u};
    t.physIds = {0x10u, 0x11u, 0x20u, 0x21u, 0x30u, 0x31u};
    t.ccdOfCore = {0u, 0u, 1u, 1u, 0u, 1u};
    t.fusedRatios = {52, 51, 52, 50, 42, 41};
    t.fusedVidsMv = {1180, 1140, 1160, 1200, 1050, 1060};
    t.favoredIndices = {1, 2};
    return t;
}

bool nearDouble(double a, double b, double eps = 1e-4) {
    return std::fabs(a - b) <= eps;
}

// ============================================================================
// Test 1: MainWindow::on_actionControls_triggered Dispatch & Guards
// ============================================================================
void testControlsDispatch() {
    ControlsLaunchContext amdCtx;
    amdCtx.isAmd = true;
    const auto amdRes = resolveControlsLaunch(amdCtx);
    assert(amdRes.error == -ENOTSUP);
    assert(!amdRes.launched);
    assert(amdRes.warningShown);
    assert(amdRes.warningTitle == "Error");
    assert(amdRes.warningBody == "Not Supported!");

    // NVL !oc_ok: all 3 flags concatenated, warning shown, STILL launches intel_ctl6(b=true)!
    ControlsLaunchContext nvlLocked;
    nvlLocked.isNvl = true;
    nvlLocked.nvlOcLock = true;
    nvlLocked.nvlOcEnabled = false;
    nvlLocked.nvlOcOptIn = false;
    const auto nvlRes = resolveControlsLaunch(nvlLocked);
    assert(nvlRes.error == 0);
    assert(nvlRes.launched);
    assert(nvlRes.targetClass == "intel_ctl6");
    assert(nvlRes.restrictedReadOnly);
    assert(nvlRes.warningShown);
    assert(nvlRes.warningTitle == "Error");
    assert(nvlRes.warningBody == "OC Lock! OC Dis! OC OptIn Dis! ");
    assert(nvlRes.quitOnClose && nvlRes.deleteOnClose);

    // NVL ok
    ControlsLaunchContext nvlOk;
    nvlOk.isNvl = true;
    const auto nvlOkRes = resolveControlsLaunch(nvlOk);
    assert(nvlOkRes.launched && !nvlOkRes.restrictedReadOnly && !nvlOkRes.warningShown);
    assert(nvlOkRes.targetClass == "intel_ctl6");

    // GNR-SP -> intel_ctl5, ARL -> intel_ctl3, >24C non-ADL -> intel_ctl2, HEDT -> intel_ctl2, fallback -> intel_ctl
    ControlsLaunchContext gnr; gnr.isGnrSp = true;
    assert(resolveControlsLaunch(gnr).targetClass == "intel_ctl5");

    ControlsLaunchContext arl; arl.isArl = true;
    assert(resolveControlsLaunch(arl).targetClass == "intel_ctl3");

    ControlsLaunchContext bigNonAdl; bigNonAdl.coreCount = 32u; bigNonAdl.isAdl = false;
    assert(resolveControlsLaunch(bigNonAdl).targetClass == "intel_ctl2");

    ControlsLaunchContext hedt; hedt.coreCount = 16u; hedt.isAdl = true; hedt.intelHedtId = 2;
    assert(resolveControlsLaunch(hedt).targetClass == "intel_ctl2");

    ControlsLaunchContext adl; adl.coreCount = 24u; adl.isAdl = true;
    assert(resolveControlsLaunch(adl).targetClass == "intel_ctl");
}

// ============================================================================
// Test 2: Group A Sub-Widgets (intel_ctl_left/2, gnr_vidtable, specific_core_widget)
// ============================================================================
void testGroupASubWidgets() {
    IntelCtlLeftState left1;
    assert(IntelCtlLeftState::kElfSizeof == 0x38u);
    assert(IntelCtlLeftState::kWidgetCount == 91u);
    assert(left1.spLabel == "Overall SP: 90");

    IntelCtlLeft2State left2;
    assert(IntelCtlLeft2State::kElfSizeof == 0x38u);
    assert(IntelCtlLeft2State::kWidgetCount == 157u);
    assert(!left2.dynamicMemOn);

    const auto vt = buildGnrVidTable({1180.0, 1140.0, 1160.0}, {52, 51, 52},
                                     {950.0, 920.0}, {40, 38}, {1});
    assert(vt.error == 0);
    assert(vt.windowTitle == "GNR VID Table");
    assert(vt.tabNames[0] == "Core" && vt.tabNames[1] == "Ring");
    assert(vt.coreRows.size() == 3u && vt.ringRows.size() == 2u);
    assert(vt.coreRows[0].label == "Core0" && !vt.coreRows[0].favored);
    assert(vt.coreRows[1].label == "*Core1" && vt.coreRows[1].favored);
    assert(vt.ringRows[0].label == "Ring0");

    // Mismatched vector lengths rejected
    const auto badVt = buildGnrVidTable({1180.0}, {52, 51}, {}, {}, {});
    assert(badVt.error == -EINVAL);

    // specific_core_widget: VID rank, synch overrides, synch CCD voltages, toggleSortOrder
    const R8CoreTopology topo = makeSampleTopology();
    SpecificCoreWidgetModel scw;
    scw.initialize(topo.physicalCores, 1, &topo);
    assert(scw.rowCount() == 6u);
    assert(nearDouble(SpecificCoreWidgetModel::kLineHeightScale, 1.94));
    assert(scw.sortButtonLabel() == "Sort by Rank");

    scw.rows()[0].overrideChecked = true;
    scw.rows()[3].overrideChecked = false;
    assert(scw.synchAllOverridesFromCore0() == 6u);
    for (const auto &r : scw.rows()) assert(r.overrideChecked);

    scw.rows()[0].voltageMvText = "1210";
    scw.rows()[2].voltageMvText = "1195";
    assert(scw.synchCcdVoltageFromFirst(0u) == 2u); // cores 1 & 4 inherit from core 0
    assert(scw.rows()[1].voltageMvText == "1210" && scw.rows()[4].voltageMvText == "1210");
    assert(scw.synchCcdVoltageFromFirst(1u) == 2u); // cores 3 & 5 inherit from core 2
    assert(scw.rows()[3].voltageMvText == "1195" && scw.rows()[5].voltageMvText == "1195");

    scw.toggleSortOrder();
    assert(scw.sortedByRank() && scw.sortButtonLabel() == "Sort by Index");
    // Lowest fusedVidMv (1050 mV on core 4) comes first
    assert(scw.rows()[0].coreIndex == 4u && scw.rows()[0].vidRank == 1);
    scw.toggleSortOrder();
    assert(!scw.sortedByRank() && scw.rows()[0].coreIndex == 0u);
}

// ============================================================================
// Test 3: All 10 nova_lake_cpu Methods + Q13 GetLvrTarget OOB Rejection
// ============================================================================
void testNovaLakeCpuAll10Methods() {
    MockLowLevelBus bus;
    const std::uint64_t mchbar = 0xfed10000ULL;
    bus.setPci(0u, 0u, 0u, 0x48u, 0xfed10001u); // bit0 enable set
    bus.setPci(0u, 0u, 0u, 0x4cu, 0x00000000u);
    bus.setPci(0u, 4u, 0u, 0x00u, (0x461du << 16) | 0x8086u);
    bus.ocmbReadData[0x80000005u] = 0x12345678u;
    bus.ocmbReadData[0x80000205u] = 0x9abcdef0u;

    NovaLakeCpu cpu(0u);
    const auto initRes = cpu.init(bus, R84S04aMode::SafeHardwareWrite);
    assert(initRes.error == 0);
    assert(initRes.mchbarBase == mchbar);
    assert(initRes.pci461dFound);
    assert(initRes.ocmb0005Data == 0x12345678u);
    assert(initRes.ocmb0205Data == 0x9abcdef0u);

    // 2. getSaPerfStatus + 3. getIpuRatio + 4. getSavVid (step 5, step 10, low==0)
    // low=0x20, bit8=0 (step 5), bits[16:9]=0x10 -> (0x10+0x20)*5 = 48*5 = 240; ipu=(v>>27)&0xff=0x2a
    const std::uint64_t perfStep5 = (UINT64_C(0x2a) << 27) | (UINT64_C(0x10) << 9) | 0x20u;
    bus.mmio[mchbar + 0x5918u] = perfStep5;
    std::uint64_t perfOut = 0u;
    assert(cpu.getSaPerfStatus(bus, perfOut) == 0 && perfOut == perfStep5);

    std::uint32_t ipu = 0u;
    assert(cpu.getIpuRatio(bus, ipu) == 0 && ipu == 0x2au);

    std::uint32_t savMv = 0u;
    assert(cpu.getSavVid(bus, savMv) == 0 && savMv == 240u);

    // step 10 (bit 8 = 1): (0x10 + 0x20) * 10 = 480
    bus.mmio[mchbar + 0x5918u] = perfStep5 | 0x100u;
    assert(cpu.getSavVid(bus, savMv) == 0 && savMv == 480u);

    // low == 0 -> returns 0
    bus.mmio[mchbar + 0x5918u] = (UINT64_C(0x10) << 9) | 0x100u;
    assert(cpu.getSavVid(bus, savMv) == 0 && savMv == 0u);

    // 5. getSaPllStatus (0x5848)
    bus.mmio[mchbar + 0x5848u] = 0x1122334455667724ULL;
    std::uint64_t pll = 0u;
    assert(cpu.getSaPllStatus(bus, pll) == 0 && pll == 0x1122334455667724ULL);

    // 6. bandgapBypass: reads REGBAR + 0x1f64 (0xfe001f64) and ALWAYS restores mchbarBase
    bus.mmio[0xfe000000ULL + 0x1f64u] = 0x2u;
    std::uint32_t bg = 0u;
    assert(cpu.bandgapBypass(bus, bg) == 0 && bg == 1u);
    assert(cpu.mchbarBase() == mchbar);

    // Even when MMIO read errors out, mchbarBase MUST be restored!
    bus.forceMmioReadError = -EIO;
    bus.forceMmioReadErrorAddr = 0xfe000000ULL + 0x1f64u;
    assert(cpu.bandgapBypass(bus, bg) == -EIO);
    assert(cpu.mchbarBase() == mchbar);
    bus.forceMmioReadError = 0;

    // 7. getMemssQclkRatio (0x12908 & 0xff)
    bus.mmio[mchbar + 0x12908u] = 0xdead0048u;
    std::uint32_t qclk = 0u;
    assert(cpu.getMemssQclkRatio(bus, qclk) == 0 && qclk == 0x48u);

    // 8. getGeardown (0xe088 & 1)
    bus.mmio[mchbar + 0xe088u] = 0x5u;
    std::uint32_t gd = 0u;
    assert(cpu.getGeardown(bus, gd) == 0 && gd == 1u);

    // 9. getDllBwCb (0x2804): bw=(v>>23)&0xf, cb1=(v>>27)&3, cb2=(v>>21)&3
    bus.mmio[mchbar + 0x2804u] = (0x2u << 27) | (0xdu << 23) | (0x3u << 21);
    NovaLakeDllBwCb dll;
    assert(cpu.getDllBwCb(bus, dll) == 0);
    assert(dll.bw == 0xdu && dll.cb1 == 0x2u && dll.cb2 == 0x3u);

    // 10. getLvrTarget: idx=0..3 verified math + Q13 OOB rejection idx>=4
    // raw=512 -> v = (800*512 + 256) >> 9 = 800
    std::uint32_t lvrMv = 0u;
    assert(cpu.getLvrTarget(512u, 0u, lvrMv) == 0 && lvrMv == 800u);   // * 1 / 1 = 800
    assert(cpu.getLvrTarget(512u, 1u, lvrMv) == 0 && lvrMv == 1000u);  // * 5 / 4 = 1000
    assert(cpu.getLvrTarget(512u, 2u, lvrMv) == 0 && lvrMv == 1333u);  // (800*5 + 1) / 3 = 1333
    assert(cpu.getLvrTarget(512u, 3u, lvrMv) == 0 && lvrMv == 2000u);  // (800*5 + 1) / 2 = 2000

    bool q13Witness = false;
    assert(cpu.getLvrTarget(512u, 4u, lvrMv, R84S04aMode::SafeHardwareWrite, &q13Witness) == -EINVAL);
    assert(lvrMv == 0u);
    assert(cpu.getLvrTarget(512u, 99u, lvrMv, R84S04aMode::FaithfulElfReplay, &q13Witness) == -EINVAL);
    assert(q13Witness);
}

// ============================================================================
// Test 4: Shared Helpers (MSR 0x196, CSWTCH.7390, set_ngu_ratio Q10, OCTVB_NVL, Q11)
// ============================================================================
void testSharedHelpersAndHazards() {
    MockLowLevelBus bus;
    const R8CoreTopology topo = makeSampleTopology();

    // Rd_Core_Pll_Ratio_Voltage_New (MSR 0x196)
    // lo16=300 -> 300 * 16.67 = 5001.0 MHz; hi16=480 -> 480 * 2.5 = 1200 mV
    bus.msrs[{0u, 0x196u}] = (UINT64_C(480) << 16) | 300u;
    double freq = 0.0;
    int vid = 0;
    assert(rdCorePllRatioVoltageNew(bus, 0u, freq, vid) == 0);
    assert(nearDouble(freq, 5001.0) && vid == 1200);

    // CSWTCH.7390 step table & set_granular_frequency_minus (NVL physId routed)
    assert(nearDouble(granularStepMhzForCode(2u), 50.0));
    assert(nearDouble(granularStepMhzForCode(3u), 33.33));
    assert(nearDouble(granularStepMhzForCode(4u), 25.0));
    assert(nearDouble(granularStepMhzForCode(5u), 100.0));
    assert(nearDouble(granularStepMhzForCode(6u), 16.67));
    assert(nearDouble(granularStepMhzForCode(1u), 100.0));

    // Core 2 has physId = 0x20 -> routed cmd = 0x80000026 | (0x20 << 13) = 0x80040026
    bus.ocmbReadData[0x80040026u] = 0x00000006u; // stepCode=6 -> 16.67 MHz
    // delta=50.0 MHz / 16.67 = 2.9994 -> 100*(0.9994) >= 50 -> rounds up to 3 bins!
    const auto grSafe = setGranularFrequencyMinus(bus, topo, 2u, 50.0, true, R84S04aMode::SafeHardwareWrite);
    assert(grSafe.error == 0 && grSafe.computedBins == 3);
    assert(((grSafe.writtenEax >> 8) & 0xffu) == 3u);
    assert(grSafe.postWritePolled && !grSafe.q12NoPollWitnessed);

    // Q12: Replay mode skips post-write poll
    const auto grReplay = setGranularFrequencyMinus(bus, topo, 2u, 50.0, true, R84S04aMode::FaithfulElfReplay);
    assert(grReplay.error == 0 && !grReplay.postWritePolled && grReplay.q12NoPollWitnessed);

    // Safe rejects negative deltaMhz
    assert(setGranularFrequencyMinus(bus, topo, 2u, -10.0, true, R84S04aMode::SafeHardwareWrite).error == -EINVAL);

    // Q11: Bounded OCMB timeout when bit 31 never clears!
    bus.ocmbForeverBusy = true;
    const auto grTimeout = setGranularFrequencyMinus(bus, topo, 2u, 25.0, true, R84S04aMode::SafeHardwareWrite, 15u);
    assert(grTimeout.error == -ETIMEDOUT);
    bus.ocmbForeverBusy = false;

    // Q10: set_ngu_ratio (<0 clamp + safe base+offset MMIO) on NVL & ARL
    const std::uint64_t mchbar = 0xfed10000ULL;
    bus.mmio[mchbar + 0x5da4u] = 0u;
    const auto nguSafeNeg = setNguRatio(bus, true, mchbar, -12, R84S04aMode::SafeHardwareWrite);
    assert(nguSafeNeg.error == 0 && nguSafeNeg.clampedLow && nguSafeNeg.effectiveRatio == 0);
    assert(!nguSafeNeg.q10BaseOmissionWitnessed);
    assert(nguSafeNeg.mmioWriteAddresses.size() == 2u);
    assert(nguSafeNeg.mmioWriteAddresses[0] == mchbar + 0x5da0u);
    assert(nguSafeNeg.mmioWriteAddresses[1] == mchbar + 0x5da4u);

    // Replay witnesses negative wrap + raw 0x5da0/0x5da4 base omission!
    const auto nguReplayNeg = setNguRatio(bus, true, mchbar, -12, R84S04aMode::FaithfulElfReplay);
    assert(nguReplayNeg.error == 0 && nguReplayNeg.q10NegativeWrapWitnessed);
    assert(nguReplayNeg.q10BaseOmissionWitnessed);
    assert(nguReplayNeg.mmioWriteAddresses[0] == 0x5da0u);
    assert(nguReplayNeg.mmioWriteAddresses[1] == 0x5da4u);

    // High clamp > 255
    const auto nguHi = setNguRatio(bus, false, mchbar, 400, R84S04aMode::SafeHardwareWrite);
    assert(nguHi.error == 0 && nguHi.clampedHigh && nguHi.effectiveRatio == 255);
    // ARL path performs 2 passes x 2 MMIO writes = 4 writes, ALL at mchbar + 0x5da0/0x5da4
    assert(nguHi.mmioWriteAddresses.size() == 4u);
    assert(nguHi.mmioWriteAddresses[0] == mchbar + 0x5da0u && nguHi.mmioWriteAddresses[2] == mchbar + 0x5da0u);

    // NVL mailbox busy timeout (101 polls -> -ETIMEDOUT in Safe)
    bus.mmioMailboxForeverBusy = true;
    const auto nguTimeout = setNguRatio(bus, true, mchbar, 32, R84S04aMode::SafeHardwareWrite);
    assert(nguTimeout.error == -ETIMEDOUT);
    bus.mmioMailboxForeverBusy = false;

    // OCTVB_NVL temp clamps (100 C / 105 C) & OCMB command encoding
    OctvbNvl octvb;
    OctvbNvlData od;
    od.perCore = {{120, 2, 130, 4}}; // exceeds 100 & 105 -> must clamp!
    od.pCoreTrl = {{115, 1, 110, 3}};
    od.eCoreTrl = {{95, 1, 108, 2}};
    bus.ocmbWrites.clear();
    assert(octvb.setPercore(bus, topo, od) == 0);
    assert(od.perCore[0].temp0C == 100 && od.perCore[0].temp1C == 105);
    assert(bus.ocmbWrites.size() == 2u);
    assert(bus.ocmbWrites[0].first == (0x80000025u | (0x10u << 13)));
    assert(bus.ocmbWrites[0].second == (100u | (2u << 8)));
    assert(bus.ocmbWrites[1].first == (0x90000025u | (0x10u << 13)));
    assert(bus.ocmbWrites[1].second == (105u | (4u << 8)));

    bus.ocmbWrites.clear();
    assert(octvb.setTrl(bus, od) == 0);
    assert(od.pCoreTrl[0].temp0C == 100 && od.pCoreTrl[0].temp1C == 105);
    assert(od.eCoreTrl[0].temp0C == 95 && od.eCoreTrl[0].temp1C == 105);
    assert(bus.ocmbWrites.size() == 4u);
    assert(bus.ocmbWrites[0].first == 0x84000025u); // P-core TRL pt0
    assert(bus.ocmbWrites[1].first == 0x94000025u); // P-core TRL pt1
    assert(bus.ocmbWrites[2].first == 0x84200025u); // E-core TRL pt0
    assert(bus.ocmbWrites[3].first == 0x94200025u); // E-core TRL pt1
}

// ============================================================================
// Test 5: intel_ctl6 -- All 10 R8 Diffs + Q03 + Q06 + Q07 + Q17 + Q18
// ============================================================================
void testIntelCtl6AllR8DiffsAndHazards() {
    MockLowLevelBus bus;
    MockEc ec;
    MockSmbus mbSmb;
    MockClkgen clkgen;
    MockDynFreq dynFreq;
    MockPciSysfs pciSysfs;
    MockProfileStore store;
    MockPlatformEnv env;
    MockPrimer primer;

    const std::uint64_t mchbar = 0xfed10000ULL;
    bus.mmio[mchbar + 0x5848u] = 0x26ULL; // SA PLL status -> ratio 38
    bus.msrs[{0u, 0x1adu}] = 0x3434343434343434ULL;
    bus.msrs[{0u, 0x650u}] = 0x2a2a2a2a2a2a2a2aULL;

    IntelCtl6Deps deps;
    deps.bus = &bus;
    deps.ec = &ec;       // EC returns -ENODEV -> forces R8 #1 MB_SMB fallback!
    deps.mbSmb = &mbSmb; // MB_SMB hits 0xd2!
    deps.clkgen = &clkgen;
    deps.dynFreq = &dynFreq;
    deps.pciSysfs = &pciSysfs;
    deps.profileStore = &store;
    deps.env = &env;
    deps.primer = &primer;

    IntelCtl6Controller ctl(makeSampleTopology(), mchbar);

    // R8 #1 & #3: init (MB_SMB 0xd2 fallback, clkgen step 0.1f, 1 XOC connect, refresh uses get_sa_pll_status)
    const auto stInit = ctl.init(deps);
    assert(stInit.error == 0);
    assert(ctl.hasExtClkgen());
    assert(ctl.usedMbSmbFallback());
    assert(mbSmb.reads.size() == 1u && mbSmb.reads[0].first == 0xd2u && mbSmb.reads[0].second == 0u);
    assert(std::fabs(clkgen.step - 0.1f) < 1e-5f);
    assert(ctl.xocConnectCount() == 1u);
    assert(ctl.isMaximusOrVzedc());
    assert(ctl.lastSaPllStatus() == 0x26ULL);
    assert(ctl.leftPanel().safRatio == "38");

    // R8 #2: on_dynamic_clicked (SET_DYNAMIC_FREQ(1) + 100ms + 0x8040001e + bounded polls + trailing read)
    bus.ocmbWrites.clear();
    bus.clk.delays.clear();
    bus.ocmbBusyPollsPerCommand = 3u;
    const auto stDynOn = ctl.onDynamicClicked(deps, R84S04aMode::SafeHardwareWrite);
    assert(stDynOn.error == 0 && ctl.dynamicMemOn());
    assert(dynFreq.calls.size() == 1u && dynFreq.calls[0] == 1);
    assert(bus.clk.delays.size() == 1u && bus.clk.delays[0] == 100000u);
    assert(bus.ocmbWrites.size() == 1u && bus.ocmbWrites[0].first == 0x8040001eu);
    assert(ctl.lastDynamicPolls() == 4u); // 3 busy + 1 clear

    // Toggle off -> SET_DYNAMIC_FREQ(2) + 100ms + 0x8020001e
    const auto stDynOff = ctl.onDynamicClicked(deps, R84S04aMode::SafeHardwareWrite);
    assert(stDynOff.error == 0 && !ctl.dynamicMemOn());
    assert(dynFreq.calls.back() == 2);
    assert(bus.ocmbWrites.back().first == 0x8020001eu);

    // Bounded 101-poll timeout on dynamic toggle leaves dynamicMemOn unchanged in Safe!
    bus.ocmbBusyPollsPerCommand = 0u;
    bus.ocmbForeverBusy = true;
    const auto stDynTo = ctl.onDynamicClicked(deps, R84S04aMode::SafeHardwareWrite);
    assert(stDynTo.error == -ETIMEDOUT);
    assert(ctl.lastDynamicPolls() == 101u);
    assert(!ctl.dynamicMemOn());
    bus.ocmbForeverBusy = false;

    // R8 #4 + Q17: PB8 secret "12345" granular override suffix + CSWTCH.7390
    const auto pOk = parseIntelCtl6RatioInput("55.5123452", R84S04aMode::SafeHardwareWrite);
    assert(pOk.error == 0 && pOk.hasSecretSuffix);
    assert(pOk.targetIntegerRatio == 56 && pOk.extraStep == 2);
    assert(nearDouble(pOk.granularDeltaMhz, 250.0));
    assert(parseIntelCtl6RatioInput("55.512345x", R84S04aMode::SafeHardwareWrite).error == -EINVAL);

    ctl.coreWidget().rows()[0].ratioText = "55.5123452";
    bus.ocmbReadData[0x80000026u | (0x10u << 13)] = 0x4u; // stepCode 4 -> 25 MHz -> 250/25 = 10 bins
    const auto stPb8 = ctl.onApplySpecificCores(deps, true, true, R84S04aMode::SafeHardwareWrite);
    assert(stPb8.error == 0 && stPb8.dialogShown && stPb8.dialogBody == "Applied!");

    // R8 #5: PB5 & synch_alle fractional toDouble support
    assert(ctl.onSynchAllP(deps, "54.5").error == 0);
    assert(ctl.onSynchAllE(deps, "43.25").error == 0);
    assert(ctl.onSynchAllP(deps, "").error == -EINVAL);

    // R8 #6: apply_fabric_clicked (per-CCD MSR 0x620 RMW via NVL_MEM_CFG::set_ufs_min_max_ratio) & PB1 voltage
    bus.trace.clear();
    bus.msrs[{0u, 0x620u}] = 0xaaaa0000ULL;
    bus.msrs[{2u, 0x620u}] = 0xbbbb0000ULL;
    assert(ctl.onApplyFabric(deps, 24u, 36u, 20u, 34u, 3200.0).error == 0);
    assert(bus.msrs[std::make_pair(0u, 0x620u)] == (0xaaaa0000ULL | (24ULL << 8) | 36ULL));
    assert(bus.msrs[std::make_pair(2u, 0x620u)] == (0xbbbb0000ULL | (20ULL << 8) | 34ULL));
    for (const auto &op : bus.trace) {
        assert(!(op.kind == "mem_w" && op.addr == mchbar + 0x5900u)); // zero fabricated 0x5900 MMIO!
    }
    assert(ctl.onApplyVoltage(deps, 0u, IntelVoltageMode::Manual, "1250").error == 0);
    assert(ctl.onApplyVoltage(deps, 0u, IntelVoltageMode::Offset, "-25").error == 0);
    // NaN voltage input in Replay must never trigger float-cast UB
    assert(ctl.onApplyVoltage(deps, 0u, IntelVoltageMode::Manual, "nan", R84S04aMode::FaithfulElfReplay).error == 0);

    // R8 #7 + Q06: npu_clicked PCI 0x8086:0xd71d reset + bounded OCMB 0x80000810/11
    bool q06Hit = false;
    assert(matchPciSysfsIds("0x8086", "0xd71d", 0x8086u, 0xd71du, R84S04aMode::SafeHardwareWrite, &q06Hit));
    assert(!q06Hit);
    assert(!matchPciSysfsIds("0x8086", "0xd71d", 0x8086u, 0xd71du, R84S04aMode::FaithfulElfReplay, &q06Hit));
    assert(q06Hit);

    pciSysfs.calls.clear();
    bus.ocmbWrites.clear();
    const auto stNpuSafe = ctl.onApplyNpu(deps, "24", R84S04aMode::SafeHardwareWrite);
    assert(stNpuSafe.error == 0);
    assert(pciSysfs.calls.size() == 2u);
    assert(pciSysfs.calls[0].vid == 0x8086u && pciSysfs.calls[0].did == 0xd71du && !pciSysfs.calls[0].enable);
    assert(pciSysfs.calls[1].vid == 0x8086u && pciSysfs.calls[1].did == 0xd71du && pciSysfs.calls[1].enable);
    assert(bus.ocmbWrites.size() == 2u && bus.ocmbWrites[0].first == 0x80000810u && bus.ocmbWrites[1].first == 0x80000811u);

    // Replay witnesses Q06 (skips PCI match & no poll on 0x80000811)
    pciSysfs.calls.clear();
    const auto stNpuReplay = ctl.onApplyNpu(deps, "24", R84S04aMode::FaithfulElfReplay);
    assert(stNpuReplay.error == 0 && pciSysfs.calls.empty());
    assert(!stNpuReplay.quirksTriggered.empty() && stNpuReplay.quirksTriggered[0] == "Q06");

    // R8 #8 + Q18: 0x18f2 binary .pro round-trip (wrratio + OCTVB_NVL) & oversized rejection!
    IntelCtl6BinaryProfile prof;
    prof.cpuBclkMhz = 100.5f;
    prof.socBclkMhz = 100.0f;
    prof.pcieBclkMhz = 100.2f;
    prof.perCoreRatios[0] = 56u;
    prof.perCoreRatios[1] = 55u;
    prof.nguRatio = 34u;
    prof.gtRatio = 28u;
    prof.ccd0PTrl = {{56, 56, 55, 55, 54, 54, 53, 53}};
    prof.octvbPTrl[0] = {90, 1, 102, 2};
    prof.octvbPerCore[0] = {85, 1, 104, 3};

    assert(ctl.onSaveProfile(deps, "nvl.pro", prof).error == 0);
    assert(store.files["nvl.pro"].size() == kIntelCtl6ProfileBytes); // exact 0x18f2 (6386B)

    IntelCtl6BinaryProfile loaded;
    bus.ocmbWrites.clear();
    const auto stLoad = ctl.onLoadProfile(deps, "nvl.pro", loaded, R84S04aMode::SafeHardwareWrite);
    assert(stLoad.error == 0);
    assert(loaded.perCoreRatios[0] == 56u && loaded.nguRatio == 34u && loaded.gtRatio == 28u);
    assert(loaded.octvbPerCore[0].temp1C == 104 && loaded.octvbPerCore[0].ratio1 == 3);
    // Verify wrratio & OCTVB_NVL commands were actually issued!
    bool sawOctvbTrl = false, sawOctvbCore = false;
    for (const auto &w : bus.ocmbWrites) {
        if (w.first == 0x84000025u) sawOctvbTrl = true;
        if (w.first == (0x80000025u | (0x10u << 13))) sawOctvbCore = true;
    }
    assert(sawOctvbTrl && sawOctvbCore);

    // Q18 NEGATIVE TESTS: undersized (0x18f1) & oversized (0x18f3 / 0x2000) MUST BE REJECTED with 0 HW writes!
    store.files["small.pro"] = std::vector<std::uint8_t>(kIntelCtl6ProfileBytes - 1u, 0u);
    store.files["oversized.pro"] = std::vector<std::uint8_t>(kIntelCtl6ProfileBytes + 1u, 0x41u);
    store.files["huge.pro"] = std::vector<std::uint8_t>(0x2000u, 0x42u);

    bus.trace.clear();
    const auto stSmall = ctl.onLoadProfile(deps, "small.pro", loaded, R84S04aMode::SafeHardwareWrite);
    assert(stSmall.error == -EINVAL && stSmall.dialogBody == "File wrong size!");
    assert(bus.trace.empty());

    const auto stOver = ctl.onLoadProfile(deps, "oversized.pro", loaded, R84S04aMode::SafeHardwareWrite);
    assert(stOver.error == -EINVAL && stOver.dialogBody == "File wrong size!");
    assert(bus.trace.empty());

    const auto stHugeReplay = ctl.onLoadProfile(deps, "huge.pro", loaded, R84S04aMode::FaithfulElfReplay);
    assert(stHugeReplay.error == -EOVERFLOW);
    assert(bus.trace.empty());

    // Q03 CRITICAL NULL-CLKGEN GUARD (intel_ctl6::on_pushButton_7_clicked)
    IntelCtl6Controller noClkCtl(makeSampleTopology(1u), mchbar); // 1 CCD, no ext clkgen
    IntelCtl6Deps noClkDeps = deps;
    mbSmb.readByteRc = -ENODEV;
    noClkDeps.clkgen = nullptr;
    assert(noClkCtl.init(noClkDeps).error == 0);
    assert(!noClkCtl.hasExtClkgen());

    // Non-zero PCIe BCLK with clkgen == nullptr MUST be rejected with -ENODEV (NO crash!)
    const auto stQ03Safe = noClkCtl.onApplyBclk(noClkDeps, "100.0", "101.5", R84S04aMode::SafeHardwareWrite);
    assert(stQ03Safe.error == -ENODEV);
    assert(!stQ03Safe.quirksTriggered.empty() && stQ03Safe.quirksTriggered[0] == "Q03");

    const auto stQ03Replay = noClkCtl.onApplyBclk(noClkDeps, "100.0", "101.5", R84S04aMode::FaithfulElfReplay);
    assert(stQ03Replay.error == -EFAULT);

    // CPU-only BCLK (PCIe empty) succeeds cleanly via internal OCMB 0x80000006
    const auto stCpuBclk = noClkCtl.onApplyBclk(noClkDeps, "102.0", "", R84S04aMode::SafeHardwareWrite);
    assert(stCpuBclk.error == 0);

    // Q07: onApplyRing zeros eax on GET 0x80000210 & guards CCD1 MSR 0x620 write when ccdCount == 1
    // Also verifies D07-BUG-5 per-CCD tile routing (physId0 = 0x10 -> 0x80000210 | (0x10 << 13)).
    bus.ocmbWrites.clear();
    bus.trace.clear();
    assert(noClkCtl.onApplyRing(noClkDeps, "42", R84S04aMode::SafeHardwareWrite).error == 0);
    assert(bus.ocmbWrites.size() == 2u);
    assert(bus.ocmbWrites[0].first == (0x80000210u | (0x10u << 13)) && bus.ocmbWrites[0].second == 0u);
    assert(bus.ocmbWrites[1].first == (0x80000211u | (0x10u << 13)));
    assert((bus.ocmbWrites[1].second & 0xffu) == 42u);
    unsigned msr620WriteCountSafe = 0u;
    for (const auto &op : bus.trace) {
        if (op.kind == "msr_w" && op.addr == 0x620u) ++msr620WriteCountSafe;
        assert(!(op.kind == "mem_w" && op.addr == mchbar + 0x5900u)); // no fabricated MMIO
    }
    assert(msr620WriteCountSafe == 1u); // CCD0 only (CCD1 guarded!)

    bus.ocmbWrites.clear();
    bus.trace.clear();
    assert(noClkCtl.onApplyRing(noClkDeps, "42", R84S04aMode::FaithfulElfReplay).error == 0);
    assert(bus.ocmbWrites.size() == 4u);
    assert(bus.ocmbWrites[0].first == (0x80000210u | (0x10u << 13)) && bus.ocmbWrites[0].second == 0xdeadbeefu);
    assert(bus.ocmbWrites[2].first == (0x80000210u | (0x20u << 13)));
    assert(bus.ocmbWrites[3].first == (0x80000211u | (0x20u << 13)));
    unsigned msr620WriteCountReplay = 0u;
    for (const auto &op : bus.trace) {
        if (op.kind == "msr_w" && op.addr == 0x620u) ++msr620WriteCountReplay;
    }
    assert(msr620WriteCountReplay == 2u); // Replay writes CCD0 + CCD1 unconditionally (Q07)

    // Water-Cooled Preset: "698" (128), "696"/"674"/"676"/"678" (116)
    env.brand = "Intel Xeon 6980P";
    const auto wp698 = ctl.onWaterPreset(deps);
    assert(wp698.error == 0 && wp698.baseSp == 128 && wp698.pl1Pl2Watts == 600u);
    assert(nearDouble(wp698.target2CoreMhz, 5300.0));

    for (const char *model : {"CPU 696X", "CPU 674X", "CPU 676X", "CPU 678X"}) {
        env.brand = model;
        const auto wp = ctl.onWaterPreset(deps);
        assert(wp.error == 0 && wp.baseSp == 116);
        assert(nearDouble(wp.deltaSpMhz, 120.0)); // (128 - 116) * 10
        assert(nearDouble(wp.target2CoreMhz, 5400.0)); // capped at 5400
    }

    // PB2 Ratio Limits (NVL_MEM_CFG::Set_OcTurboRatioLimits OCMB 0x8000002b, zero fabricated 0x5910/0x5920 MMIO)
    bus.ocmbWrites.clear();
    bus.trace.clear();
    assert(ctl.onApplyRatioLimits(deps,
                                  {{56, 56, 55, 55, 54, 54, 53, 53}},
                                  {{1, 2, 3, 4, 5, 6, 7, 8}},
                                  {{44, 44, 43, 43, 42, 42, 41, 41}},
                                  {{1, 2, 3, 4, 5, 6, 7, 8}},
                                  {{55, 55, 54, 54, 53, 53, 52, 52}},
                                  {{43, 43, 42, 42, 41, 41, 40, 40}}).error == 0);
    // Verify exact Set_OcTurboRatioLimits OCMB 0x8000002b encoding (cu<<21, isEcore<<26, slot<<8, slot7 bit28):
    // 4 tables x 8 slots = 32 OCMB writes
    assert(bus.ocmbWrites.size() == 32u);
    assert(bus.ocmbWrites[0].first == 0x8000002bu && bus.ocmbWrites[0].second == (56u | (1u << 8)));
    assert(bus.ocmbWrites[7].first == (0x8000002bu | (7u << 8) | (1u << 28)));   // CCD0 P slot 7 commit bit 28
    assert(bus.ocmbWrites[8].first == (0x8000002bu | (1u << 26)));               // CCD0 E slot 0
    assert(bus.ocmbWrites[16].first == (0x8000002bu | (1u << 21)));              // CCD1 P slot 0
    assert(bus.ocmbWrites[24].first == (0x8000002bu | (1u << 26) | (1u << 21))); // CCD1 E slot 0
    assert(bus.ocmbWrites[31].first == (0x8000002bu | (1u << 26) | (1u << 21) | (7u << 8) | (1u << 28)));
    for (const auto &op : bus.trace) {
        assert(!(op.kind == "mem_w" && (op.addr == mchbar + 0x5910u || op.addr == mchbar + 0x5920u)));
    }
    assert(ctl.onAddBinModules(deps, false, 1u).error == 0);
    assert(ctl.onAddBinModules(deps, true, 1u).error == 0);
    assert(ctl.onLoopBoostCurve(deps, 2u, R84S04aMode::SafeHardwareWrite).error == -ENOTSUP);
    assert(ctl.onLoopBoostCurve(deps, 2u, R84S04aMode::FaithfulElfReplay).error == 0);

    assert(intelCtl6Domain2Catalog().size() == 45u);
    assert(ctl.onWriteSetting(deps, 34u, "1").error == 0); // POWER_CTL_C1E_ENABLE bit 1
    assert((bus.msrs[{0u, 0x1fcu}] & 0x2ULL) != 0ULL);
    assert(ctl.onWriteSetting(deps, 35u, "120").error == 0); // VR_MISC_CONFIG_MIN_VID
    assert((bus.msrs[{0u, 0x603u}] & 0xffULL) == 120ULL);
    assert(ctl.onMaxoutAllLimits(deps).error == 0);
    assert(ctl.onApplyGt(deps, "30").error == 0);
    assert(ctl.onApplyNgu(deps, "35").error == 0);
    assert(ctl.onXocClicked().spawnedWindow == "nvl_xoc");
    assert(ctl.buildVidTable().coreRows.size() == 6u);
}

// ============================================================================
// Test 6: Group C -- intel_ctl2, intel_ctl3 (Q05 + OCTVB_ARL), intel_ctl5 (180 + Q18) + Workers
// ============================================================================
void testGroupCControlsAndWorkers() {
    MockLowLevelBus bus;
    MockProfileStore store;
    MockVrm vrm;
    MockDynFreq dynFreq;
    MockPlatformEnv env;
    MockPrimer primer;
    const R8CoreTopology topo = makeSampleTopology();

    // --- intel_ctl2 ---
    assert(intelCtl2VoltageDomains(false).size() == 6u);
    assert(intelCtl2VoltageDomains(true).size() == 10u);
    assert(intelCtl2Domain2Names().size() == 29u);

    IntelCtl2Controller ctl2(topo, true, true, true);
    assert(ctl2.onApplyVoltage(bus, 4u, IntelVoltageMode::Manual, "1100").error == 0);
    assert(ctl2.onApplyRing(bus, &vrm, true, 1400u, "45").error == 0);
    assert(vrm.wordWrites.size() == 2u);
    assert(vrm.wordWrites[0].second == 0x6d6u); // 1750 mV temporary bump
    assert(vrm.wordWrites[1].second == 1400u);  // restored

    IntelCtl2CsvProfile p2;
    p2.pCoreRatios = {{56, 56, 55, 55, 54, 54, 53, 53}};
    p2.pCoreCounts = {{1, 2, 3, 4, 5, 6, 7, 8}};
    p2.eCoreRatios = {{44, 44, 43, 43, 42, 42, 41, 41}};
    p2.eCoreCounts = {{1, 2, 3, 4, 5, 6, 7, 8}};
    p2.bclkMhz = 100.25;
    p2.pcieMhz = 100.0;
    p2.perCoreRatios = {56, 55, 54};
    p2.cacheRatio620 = {{45, 38}};
    p2.ringOcmb210 = {{100, 200}};
    p2.tvbOcmb018 = {{1, 2}};
    p2.octvb2Tuples.push_back({{0, 80, 1, 95, 2}});

    assert(ctl2.onSaveProfile(store, "ctl2.pro", p2).error == 0);
    IntelCtl2CsvProfile p2Loaded;
    assert(ctl2.onLoadProfile(bus, store, "ctl2.pro", p2Loaded).error == 0);
    assert(nearDouble(p2Loaded.bclkMhz, 100.25) && p2Loaded.octvb2Tuples.size() == 1u);
    // Truncated CSV rejected
    IntelCtl2CsvProfile badP2;
    assert(parseIntelCtl2CsvProfile("1,2,3\n4,5,6\n", badP2) == -EINVAL);

    // --- intel_ctl3 (Arrow Lake: Q05 RUN_BUSY bit 31 fix + Q14 "7 NUG" + OCTVB_ARL) ---
    assert(std::string(intelCtl3VoltageDomains(R84S04aMode::SafeHardwareWrite)[8]) == "7 NGU");
    assert(std::string(intelCtl3VoltageDomains(R84S04aMode::FaithfulElfReplay)[8]) == "7 NUG");

    IntelCtl3Controller ctl3(topo, 0xfed10000ULL);
    assert(ctl3.onToggleDynamicMem(dynFreq).error == 0 && ctl3.dynamicMemOn());
    assert(ctl3.onXocClicked().spawnedWindow == "arl_xoc");
    assert(ctl3.onPushButton20NoOp().error == 0);

    // Q05 CRITICAL CHECK: PB16 Apply MemSS
    bus.ocmbWrites.clear();
    const auto stMemSafe = ctl3.onApplyMemss(bus, "36", R84S04aMode::SafeHardwareWrite);
    assert(stMemSafe.error == 0);
    assert(bus.ocmbWrites.size() == 2u);
    assert(bus.ocmbWrites[0].first == 0x80000610u); // bit 31 RUN_BUSY SET!
    assert(bus.ocmbWrites[1].first == 0x80000611u); // bit 31 RUN_BUSY SET!
    assert((bus.ocmbWrites[1].second & 0xffu) == 36u);

    bus.ocmbWrites.clear();
    const auto stMemReplay = ctl3.onApplyMemss(bus, "36", R84S04aMode::FaithfulElfReplay);
    assert(stMemReplay.error == 0);
    assert(bus.ocmbWrites[0].first == 0x00000610u); // missing bit 31 in Replay
    assert(bus.ocmbWrites[1].first == 0x00000611u);
    assert(!stMemReplay.quirksTriggered.empty() && stMemReplay.quirksTriggered[0] == "Q05");

    // ARL CSV .pro + OCTVB_ARL + sub-domain Q05 fix
    IntelCtl3CsvProfile p3;
    p3.base = p2;
    p3.perCoreGranularMinusMhz = {25.0, 0.0};
    p3.vLimitsMv = {{1450, 1200, 1300, 1250, 1150, 1100, 1350}};
    p3.subDomainRatios = {{30, 32, 34, 36, 22}};
    p3.octvbArl.perCore = {{90, 1, 102, 2}};
    p3.octvbArl.pCoreTrl = {{85, 1, 100, 2}};
    p3.octvbArl.eCoreTrl = {{80, 1, 98, 2}};

    assert(ctl3.onSaveProfile(store, "ctl3.pro", p3).error == 0);
    bus.ocmbWrites.clear();
    IntelCtl3CsvProfile p3Loaded;
    assert(ctl3.onLoadProfile(bus, store, "ctl3.pro", p3Loaded, R84S04aMode::SafeHardwareWrite).error == 0);
    bool sawSub611Safe = false;
    bool sawArlTrlPt0 = false, sawArlTrlPt1 = false;
    bool sawArlCorePt0 = false, sawArlCorePt1 = false;
    bool sawWrongNvlOpcode = false;
    for (const auto &w : bus.ocmbWrites) {
        if (w.first == 0x80000611u) sawSub611Safe = true;
        if (w.first == 0x80000125u) sawArlTrlPt0 = true;  // ARL TRL idx=0 Pt0
        if (w.first == 0x80001125u) sawArlTrlPt1 = true;  // ARL TRL idx=0 Pt1 (bit 12)
        if (w.first == 0x80000025u) sawArlCorePt0 = true; // ARL Per-Core id=0 Pt0
        if (w.first == 0x80001025u) sawArlCorePt1 = true; // ARL Per-Core id=0 Pt1 (bit 12)
        if (w.first == 0x84000025u || w.first == 0x94000025u || w.first == 0x90000025u) {
            sawWrongNvlOpcode = true;
        }
    }
    assert(sawSub611Safe);
    assert(sawArlTrlPt0 && sawArlTrlPt1 && sawArlCorePt0 && sawArlCorePt1);
    assert(!sawWrongNvlOpcode);

    // Direct OctvbArl GET/SET opcode verification (<< 16 ID/idx shift & bit 12 Pt1!)
    {
        OctvbArl arlOctvb;
        OctvbNvlData ad;
        ad.perCore = {{90, 1, 102, 2}, {92, 3, 110, 4}};
        ad.pCoreTrl = {{85, 1, 100, 2}, {88, 2, 108, 3}};
        ad.eCoreTrl = {{80, 1, 98, 2}};
        bus.ocmbWrites.clear();
        assert(arlOctvb.setPercore2(bus, ad) == 0);
        assert(ad.perCore[1].temp1C == 105);
        assert(bus.ocmbWrites.size() == 4u);
        assert(bus.ocmbWrites[0].first == 0x80000025u);
        assert(bus.ocmbWrites[1].first == 0x80001025u);
        assert(bus.ocmbWrites[2].first == (0x80000025u | (1u << 16)));
        assert(bus.ocmbWrites[3].first == (0x80001025u | (1u << 16)));

        bus.ocmbWrites.clear();
        assert(arlOctvb.setTrl2(bus, ad) == 0);
        assert(ad.pCoreTrl[1].temp1C == 105);
        assert(bus.ocmbWrites.size() == 6u);
        assert(bus.ocmbWrites[0].first == 0x80000125u);
        assert(bus.ocmbWrites[1].first == 0x80001125u);
        assert(bus.ocmbWrites[2].first == (0x80000125u | (1u << 16)));
        assert(bus.ocmbWrites[3].first == (0x80001125u | (1u << 16)));
        assert(bus.ocmbWrites[4].first == (0x80000125u | (2u << 16)));
        assert(bus.ocmbWrites[5].first == (0x80001125u | (2u << 16)));

        bus.ocmbWrites.clear();
        OctvbNvlData rdOut;
        assert(arlOctvb.getPercore2(bus, 2u, rdOut) == 0);
        assert(bus.ocmbWrites.size() == 4u);
        assert(bus.ocmbWrites[0].first == 0x80000024u);
        assert(bus.ocmbWrites[1].first == 0x80001024u);
        assert(bus.ocmbWrites[2].first == (0x80000024u | (1u << 16)));
        assert(bus.ocmbWrites[3].first == (0x80001024u | (1u << 16)));

        bus.ocmbWrites.clear();
        assert(arlOctvb.getTrl2(bus, 2u, 1u, rdOut) == 0);
        assert(bus.ocmbWrites.size() == 6u);
        assert(bus.ocmbWrites[0].first == 0x80000124u);
        assert(bus.ocmbWrites[1].first == 0x80001124u);
        assert(bus.ocmbWrites[2].first == (0x80000124u | (1u << 16)));
        assert(bus.ocmbWrites[3].first == (0x80001124u | (1u << 16)));
        assert(bus.ocmbWrites[4].first == (0x80000124u | (2u << 16)));
        assert(bus.ocmbWrites[5].first == (0x80001124u | (2u << 16)));
    }

    // --- intel_ctl5 (Granite Rapids-SP: 180 settings + exact 0x7aa binary .pro Q18) ---
    const auto &gnrCat = intelCtl5Domain2Catalog();
    assert(gnrCat.size() == 180u);
    assert(std::string(gnrCat.front().name) == "PL1");
    assert(std::string(gnrCat.back().name) == "SST_CLOS_CONFIG_3 MAX");
    assert(intelCtl5VoltageDomains().size() == 10u);

    IntelCtl5Controller ctl5(topo, 0xfed20000ULL);
    assert(ctl5.onWriteSetting(bus, 0u, "500").error == 0);   // MSR 0x610 PL1
    assert(ctl5.onWriteSetting(bus, 3u, "300").error == 0);   // OCMB ICCMAX
    assert(ctl5.onWriteSetting(bus, 24u, "450").error == 0);  // PCI32 PKG_PWR_LIM_1
    assert(ctl5.onWriteSetting(bus, 179u, "48").error == 0);  // MMIO64 SST_CLOS_CONFIG_3 MAX
    assert(ctl5.onWriteSetting(bus, 180u, "1").error == -EINVAL); // OOB setting index

    // GNR-SP Water Preset: "698"/"696" only, NOT "674"
    env.brand = "Xeon 696X";
    assert(ctl5.onWaterPreset(bus, env).error == 0);
    env.brand = "CPU 674X";
    assert(ctl5.onWaterPreset(bus, env).error == -ENOTSUP);

    // Q18 EXACT 0x7aa (1962B) binary .pro round-trip + undersized/oversized rejection!
    IntelCtl5BinaryProfile p5;
    p5.cpuBclkMhz = 100.0f;
    p5.socBclkMhz = 100.0f;
    p5.perCoreRatios[0] = 48u;
    p5.perCoreVoltagesMv[0] = 1150u;
    p5.ocmbDomain210 = 0x1234u;
    p5.ufsCu0Min = 12u;
    p5.ufsCu0Max = 30u;
    assert(ctl5.onSaveProfile(store, "gnr.pro", p5).error == 0);
    assert(store.files["gnr.pro"].size() == kIntelCtl5ProfileBytes); // exact 0x7aa (1962B)

    IntelCtl5BinaryProfile p5Loaded;
    assert(ctl5.onLoadProfile(bus, store, "gnr.pro", p5Loaded, R84S04aMode::SafeHardwareWrite).error == 0);
    assert(p5Loaded.perCoreRatios[0] == 48u && p5Loaded.ufsCu0Max == 30u);

    store.files["gnr_small.pro"] = std::vector<std::uint8_t>(kIntelCtl5ProfileBytes - 1u, 0u);
    store.files["gnr_over.pro"] = std::vector<std::uint8_t>(kIntelCtl5ProfileBytes + 8u, 0x55u);
    bus.trace.clear();
    assert(ctl5.onLoadProfile(bus, store, "gnr_small.pro", p5Loaded).error == -EINVAL);
    assert(ctl5.onLoadProfile(bus, store, "gnr_over.pro", p5Loaded, R84S04aMode::SafeHardwareWrite).error == -EINVAL);
    assert(ctl5.onLoadProfile(bus, store, "gnr_over.pro", p5Loaded, R84S04aMode::FaithfulElfReplay).error == -EOVERFLOW);
    assert(bus.trace.empty()); // ZERO hardware writes on rejected profiles!

    assert(ctl5.onXocClicked().spawnedWindow == "gnr_xoc");
    assert(ctl5.onPushButton14NoOp().error == 0);

    // Workers (Working_Thread + Working_Thread2 Q16)
    assert(runIntelCtlWorkingThread1(IntelCtlWorkerFamily::IntelCtl6, primer).stressStopInvoked);
    assert(primer.stopCalls == 1u);
    const auto w2Safe = runIntelCtlWorkingThread2(IntelCtlWorkerFamily::IntelCtl6, "0,1", "2", &env, R84S04aMode::SafeHardwareWrite);
    assert(w2Safe.error == -ENOTSUP && w2Safe.notSupportedOnLinux && w2Safe.formattedCommand == "0,1 2");
    const auto w2Replay = runIntelCtlWorkingThread2(IntelCtlWorkerFamily::IntelCtl3, "0", "1", &env, R84S04aMode::FaithfulElfReplay);
    assert(w2Replay.error == 0 && w2Replay.linuxNoOpStub && w2Replay.formattedCommand.empty());
}

// ============================================================================
// Test 7: Registry Export Signature (BY VALUE) & Fail-Closed Capture Decoders
// ============================================================================
void testRegistryAndCaptures() {
    // Compile-time signature parity check with board_panel.cpp::findR8PanelAction!
    using RegistryFn = PanelActionTable (*)();
    const RegistryFn fn = &r84S04aActions;
    const PanelActionTable table = fn();
    assert(table.entries != nullptr);
    assert(table.count == 8u);

    const std::array<std::pair<const char *, const char *>, 8> expectedActions{{
        {"global", "intel_ctl2"},
        {"arl",    "intel_ctl3"},
        {"global", "intel_ctl5"},
        {"nvl",    "intel_ctl6"},
        {"global", "intel_ctl_left"},
        {"global", "intel_ctl_left2"},
        {"global", "gnr_vidtable"},
        {"global", "specific_core_widget"}
    }};
    for (const auto &entry : expectedActions) {
        const PanelAction *act = findPanelActionInTable(table, entry.first, entry.second);
        assert(act != nullptr && act->decode != nullptr);
    }

    // Exercise decode callbacks with valid captures on board_panel.cpp-reachable boards
    auto decodeCheck = [&](const char *board, const char *name, const std::string &jsonStr) {
        const PanelAction *act = findPanelActionInTable(table, board, name);
        assert(act != nullptr);
        capture_json::Parser p(jsonStr);
        const auto root = p.parse();
        BoardPanelResult res;
        res.board = board;
        res.action = name;
        res.pciVendor = 0x8086u;
        act->decode(root, res, nullptr);
        assert(res.panel == name);
        assert(!res.fields.empty());
    };
    decodeCheck("global", "intel_ctl2", "{\"additional_fivr\":true,\"ring_ratio\":\"42\"}");
    decodeCheck("arl",    "intel_ctl3", "{\"mode\":\"safe\",\"d1_68\":\"36\"}");
    decodeCheck("global", "intel_ctl5", "{\"mode\":\"safe\",\"value_to_write\":\"500\"}");
    decodeCheck("nvl",    "intel_ctl6", "{\"mode\":\"safe\",\"core0_ratio\":\"55.5123452\"}");
    decodeCheck("global", "intel_ctl_left", "{}");
    decodeCheck("global", "intel_ctl_left2", "{}");
    decodeCheck("global", "gnr_vidtable", "{}");
    decodeCheck("global", "specific_core_widget", "{\"core_count\":6,\"sort\":\"rank\"}");

    // Fail-closed helper: every invalid capture/override/vendor must throw std::invalid_argument
    auto expectDecodeThrow = [&](const char *board, const char *name,
                                 std::uint16_t vendor, const std::string &jsonStr,
                                 const std::map<std::string, std::string> *edits) {
        const PanelAction *act = findPanelActionInTable(table, board, name);
        assert(act != nullptr);
        capture_json::Parser p(jsonStr);
        BoardPanelResult res;
        res.board = board;
        res.action = name;
        res.pciVendor = vendor;
        bool threw = false;
        try {
            act->decode(p.parse(), res, edits);
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        assert(threw);
    };

    // 1. Bad mode / bad JSON type / non-empty read-only edits
    expectDecodeThrow("nvl", "intel_ctl6", 0x8086u, "{\"mode\":\"invalid_mode\"}", nullptr);
    expectDecodeThrow("arl", "intel_ctl3", 0x8086u, "{\"d1_68\":123}", nullptr);
    const std::map<std::string, std::string> badRoEdits = {{"foo", "bar"}};
    expectDecodeThrow("global", "gnr_vidtable", 0x8086u, "{}", &badRoEdits);
    expectDecodeThrow("global", "intel_ctl_left", 0x8086u, "{}", &badRoEdits);

    // 2. Unknown override key rejected on editable actions
    const std::map<std::string, std::string> unknownOverride = {{"bogus_key", "1"}};
    expectDecodeThrow("global", "intel_ctl2", 0x8086u, "{}", &unknownOverride);
    expectDecodeThrow("arl",    "intel_ctl3", 0x8086u, "{}", &unknownOverride);
    expectDecodeThrow("global", "intel_ctl5", 0x8086u, "{}", &unknownOverride);
    expectDecodeThrow("nvl",    "intel_ctl6", 0x8086u, "{}", &unknownOverride);
    expectDecodeThrow("global", "specific_core_widget", 0x8086u, "{}", &unknownOverride);

    // 3. Invalid numeric / ratio edit strings rejected (fail-closed)
    expectDecodeThrow("global", "intel_ctl2", 0x8086u, "{\"ring_ratio\":\"999\"}", nullptr);
    expectDecodeThrow("arl",    "intel_ctl3", 0x8086u, "{\"d1_68\":\"abc\"}", nullptr);
    expectDecodeThrow("global", "intel_ctl5", 0x8086u, "{\"value_to_write\":\"-5\"}", nullptr);
    expectDecodeThrow("nvl",    "intel_ctl6", 0x8086u, "{\"core0_ratio\":\"55.512345x\"}", nullptr);
    expectDecodeThrow("nvl",    "intel_ctl6", 0x8086u, "{\"core0_ratio\":\"1e30\"}", nullptr);

    // 4. Non-Intel PCI vendor rejected on all "global" Intel decoders
    expectDecodeThrow("global", "intel_ctl2", 0x1022u, "{}", nullptr);
    expectDecodeThrow("global", "intel_ctl5", 0x1022u, "{}", nullptr);
    expectDecodeThrow("global", "intel_ctl_left", 0x1022u, "{}", nullptr);
    expectDecodeThrow("global", "intel_ctl_left2", 0x1022u, "{}", nullptr);
    expectDecodeThrow("global", "gnr_vidtable", 0x1022u, "{}", nullptr);
    expectDecodeThrow("global", "specific_core_widget", 0x1022u, "{}", nullptr);
}

// ============================================================================
// Test 8: Explicit Security/Safety Invariant Matrix (Mutation Guard Anchors)
// ============================================================================
void testCriticalGuardInvariants() {
    // 1. Q18 oversized binary .pro must ALWAYS be rejected on both 0x7aa and 0x18f2
    {
        IntelCtl5BinaryProfile p5;
        const auto dec5 = deserializeIntelCtl5Profile(std::vector<std::uint8_t>(0x7abu, 0u), p5);
        assert(dec5.error == -EINVAL && dec5.oversizedRejected);

        IntelCtl6BinaryProfile p6;
        const auto dec6 = deserializeIntelCtl6Profile(std::vector<std::uint8_t>(0x18f3u, 0u), p6);
        assert(dec6.error == -EINVAL && dec6.oversizedRejected);
    }
    // 2. Q03 clkgen == nullptr must ALWAYS reject PCIe BCLK without crashing
    {
        MockLowLevelBus bus;
        IntelCtl6Controller ctl(makeSampleTopology(1u));
        IntelCtl6Deps deps;
        deps.bus = &bus;
        deps.clkgen = nullptr;
        assert(ctl.onApplyBclk(deps, "100", "102", R84S04aMode::SafeHardwareWrite).error == -ENODEV);
    }
    // 3. Q05 intel_ctl3 MemSS OCMB must ALWAYS set bit 31 RUN_BUSY in Safe mode
    {
        MockLowLevelBus bus;
        IntelCtl3Controller ctl3(makeSampleTopology());
        assert(ctl3.onApplyMemss(bus, "32", R84S04aMode::SafeHardwareWrite).error == 0);
        assert((bus.ocmbWrites[0].first & 0x80000000u) != 0u);
        assert((bus.ocmbWrites[1].first & 0x80000000u) != 0u);
    }
    // 4. Q13 GetLvrTarget idx >= 4 must ALWAYS return -EINVAL
    {
        NovaLakeCpu cpu;
        std::uint32_t out = 999u;
        assert(cpu.getLvrTarget(256u, 4u, out) == -EINVAL && out == 0u);
    }
    // 5. Q10 set_ngu_ratio <0 clamp & full base+offset MMIO write
    {
        MockLowLevelBus bus;
        const auto r = setNguRatio(bus, false, 0xfed10000ULL, -1, R84S04aMode::SafeHardwareWrite);
        assert(r.error == 0 && r.effectiveRatio == 0 && r.clampedLow);
        assert(!r.mmioWriteAddresses.empty() && r.mmioWriteAddresses[0] == 0xfed15da0ULL);
    }
    // 6. Q11 bounded OCMB spin never hangs
    {
        MockLowLevelBus bus;
        bus.ocmbForeverBusy = true;
        R8OcmbMailbox mb(bus, 25u);
        const OcmbResult r = mb.transact(0u, 0x80000010u, 0u, true, false);
        assert(r.error == -ETIMEDOUT && r.polls == 25u);
    }
    // 7. UBSan float-cast-overflow guards: huge finite doubles ("1e30") rejected with 0 HW writes
    {
        MockLowLevelBus bus;
        IntelCtl6Controller ctl(makeSampleTopology());
        IntelCtl6Deps deps;
        deps.bus = &bus;
        assert(parseIntelCtl6RatioInput("1e30", R84S04aMode::SafeHardwareWrite).error == -EINVAL);
        assert(parseIntelCtl6RatioInput("1e30123452", R84S04aMode::SafeHardwareWrite).error == -EINVAL);
        assert(ctl.onApplyVoltage(deps, 0u, IntelVoltageMode::Offset, "1e30", R84S04aMode::SafeHardwareWrite).error == -EINVAL);
        assert(ctl.onApplyVoltage(deps, 0u, IntelVoltageMode::Manual, "1e30", R84S04aMode::SafeHardwareWrite).error == -EINVAL);
        assert(ctl.onApplyBclk(deps, "1e30", "", R84S04aMode::SafeHardwareWrite).error == -EINVAL);
        assert(bus.trace.empty());

        IntelCtl2Controller ctl2(makeSampleTopology());
        assert(ctl2.onApplyVoltage(bus, 0u, IntelVoltageMode::Offset, "1e30").error == -EINVAL);
        assert(bus.trace.empty());

        assert(setGranularFrequencyMinus(bus, makeSampleTopology(), 0u, 1e30, true, R84S04aMode::SafeHardwareWrite).error == -EINVAL);
    }
}

// ============================================================================
// Test 9: Wave 2.5 Deep REA ELF-Parity Regressions (D07-BUG-1..5 & Delta-46 #42)
// ============================================================================
void testDeepReaD07AndDelta46Regressions() {
    const R8CoreTopology topo = makeSampleTopology(2u);

    // 1. D07-BUG-1: wrRatio & rdFusedPcRatio use OCMB 0x8000001c (GET) / 0x8000001d (SET)
    //    and extract byte 1 (data >> 8) & 0xff (NOT 0x80000010/11 or 0x80000001 byte 0!).
    {
        MockLowLevelBus bus;
        // NVL core 2 -> physId = 0x20 -> routed cmd 0x8000001c | (0x20 << 13)
        const std::uint32_t nvlGet1c = 0x8000001cu | (0x20u << 13);
        const std::uint32_t nvlSet1d = 0x8000001du | (0x20u << 13);
        bus.ocmbReadData[nvlGet1c] = 0x00003a28u; // byte0=0x28(40), byte1=0x3a(58)

        std::uint8_t fused = 0u;
        assert(rdFusedPcRatio(bus, topo, 2u, true, fused) == 0);
        assert(fused == 0x3au); // byte 1 (NOT byte 0 = 0x28!)
        assert(bus.ocmbWrites.size() == 1u && bus.ocmbWrites[0].first == nvlGet1c);

        bus.ocmbWrites.clear();
        assert(wrRatio(bus, topo, 2u, 55u, true) == 0);
        assert(bus.ocmbWrites.size() == 2u);
        assert(bus.ocmbWrites[0].first == nvlGet1c);
        assert(bus.ocmbWrites[1].first == nvlSet1d);
        assert(bus.ocmbWrites[1].second == 0x00003a37u); // preserves byte 1, sets byte 0 = 55

        // ARL / non-NVL core 3 -> WrmsrTx/RdmsrTx on cpu == 3 (NOT cpu == 0!)
        bus.ocmbWrites.clear();
        bus.trace.clear();
        bus.ocmbReadData[0x8000001cu] = 0x00003c30u; // byte0=0x30(48), byte1=0x3c(60)
        assert(rdFusedPcRatio(bus, topo, 3u, false, fused) == 0);
        assert(fused == 0x3cu);
        assert(!bus.trace.empty());
        for (const auto &op : bus.trace) {
            if (op.addr == 0x150u) assert(op.cpu == 3u);
        }

        bus.ocmbWrites.clear();
        bus.trace.clear();
        assert(wrRatio(bus, topo, 3u, 52u, false) == 0);
        assert(bus.ocmbWrites.size() == 2u);
        assert(bus.ocmbWrites[0].first == 0x8000001cu);
        assert(bus.ocmbWrites[1].first == 0x8000001du);
        assert(bus.ocmbWrites[1].second == 0x00003c34u);
        for (const auto &op : bus.trace) {
            if (op.addr == 0x150u) assert(op.cpu == 3u);
        }
    }

    // 2. D07-BUG-2: setGranularFrequencyMinus targets coreIdx (NOT hardcoded cpu = 0u) on ARL/non-NVL!
    {
        MockLowLevelBus bus;
        bus.ocmbReadData[0x80000026u] = 0x00000003u; // stepCode=3 -> 33.33 MHz
        const auto gr = setGranularFrequencyMinus(bus, topo, 3u, 33.33, false, R84S04aMode::SafeHardwareWrite);
        assert(gr.error == 0 && gr.computedBins == 1);
        assert(!bus.trace.empty());
        unsigned ocmbOpCount = 0u;
        for (const auto &op : bus.trace) {
            if (op.addr == 0x150u) {
                assert(op.cpu == 3u); // MUST target cpu 3, NEVER hardcoded cpu 0!
                ++ocmbOpCount;
            }
        }
        assert(ocmbOpCount >= 4u); // GET write/read + SET write/read
    }

    // 3. D07-BUG-3: IntelCtl3Controller::onApplyVLimits uses OCMB 0x80000028 (GET) / 0x80000029 (SET)
    //    preserving upper byte [31:24] (old & 0xff000000u) with exact cvttsd2si truncation (1620mV -> 0x67a)!
    {
        MockLowLevelBus bus;
        for (unsigned dom = 0u; dom < 7u; ++dom) {
            bus.ocmbReadData[0x80000028u | (dom << 8)] = 0xaa000123u;
        }
        IntelCtl3Controller ctl3(topo, 0xfed10000ULL);
        const std::array<std::uint32_t, 7> vlims{{1620u, 1620u, 1300u, 1200u, 1150u, 1100u, 1400u}};
        const auto st = ctl3.onApplyVLimits(bus, vlims);
        assert(st.error == 0);
        assert(bus.ocmbWrites.size() == 14u); // 7 x (GET + SET)
        for (unsigned dom = 0u; dom < 7u; ++dom) {
            assert(bus.ocmbWrites[dom * 2u].first == (0x80000028u | (dom << 8)));
            assert(bus.ocmbWrites[dom * 2u + 1u].first == (0x80000029u | (dom << 8)));
            assert((bus.ocmbWrites[dom * 2u + 1u].second & 0xff000000u) == 0xaa000000u);
        }
        // 1620 mV -> int(1620.0 / 0.9766129) = 1658 = 0x67a (exact ELF cvttsd2si!)
        assert(bus.ocmbWrites[1].second == 0xaa00067au);
        assert(bus.ocmbWrites[3].second == 0xaa00067au);
        // 1200 mV -> int(1200.0 / 0.9766129) = 1228 = 0x4cc
        assert(bus.ocmbWrites[7].second == 0xaa0004ccu);
    }

    // 4. D07-BUG-4: setNguRatio ARL path sends PCode READ 0x80000022 (NOT WRITE 0x80000122) + delayUs(1000)!
    {
        MockLowLevelBus bus;
        bus.msrs[{0u, 0x608u}] = 0x00001234ULL;
        const auto r = setNguRatio(bus, false, 0xfed10000ULL, 26, R84S04aMode::SafeHardwareWrite);
        assert(r.error == 0 && r.effectiveRatio == 26);
        bool saw607Read22 = false;
        bool saw607Write122 = false;
        for (const auto &op : bus.trace) {
            if (op.kind == "msr_w" && op.addr == 0x607u) {
                if (op.value == 0x80000022ULL) saw607Read22 = true;
                if (op.value == 0x80000122ULL) saw607Write122 = true;
            }
        }
        assert(saw607Read22 && !saw607Write122);
        assert(bus.clk.delays.size() == 1u && bus.clk.delays[0] == 1000u);
        // Double MMIO write to MCHBAR+0x5da0/0x5da4 preserves byte 0 (0x34), patches byte 1 (26=0x1a) and bit 16
        assert(bus.mmio[0xfed15da0ULL] == 0x00011a34ULL);
    }

    // 5. D07-BUG-5: IntelCtl6Controller::onApplyRing dual-CCD tile-routed 0x80000210/11 interleaved with MSR 0x620!
    {
        MockLowLevelBus bus;
        IntelCtl6Deps deps;
        deps.bus = &bus;
        IntelCtl6Controller ctl6(topo, 0xfed10000ULL);
        assert(ctl6.onApplyRing(deps, "44", R84S04aMode::SafeHardwareWrite).error == 0);
        // CCD0 rep core = 0 (physId 0x10), CCD1 rep core = 2 (physId 0x20)
        assert(bus.ocmbWrites.size() == 4u);
        assert(bus.ocmbWrites[0].first == (0x80000210u | (0x10u << 13)));
        assert(bus.ocmbWrites[1].first == (0x80000211u | (0x10u << 13)));
        assert(bus.ocmbWrites[1].second == (0x00028a00u | 44u)); // 0x28a00 VID fallback when bits[19:8]==0
        assert(bus.ocmbWrites[2].first == (0x80000210u | (0x20u << 13)));
        assert(bus.ocmbWrites[3].first == (0x80000211u | (0x20u << 13)));
        assert(bus.ocmbWrites[3].second == (0x00028a00u | 44u));

        // Verify strict interleaving: CCD0 0x211 -> MSR 0x620 (cpu 0) -> CCD1 0x210 -> CCD1 0x211 -> MSR 0x620 (cpu 2)
        std::size_t idxSet0 = 0u, idxMsr0 = 0u, idxGet1 = 0u, idxMsr1 = 0u;
        for (std::size_t k = 0u; k < bus.trace.size(); ++k) {
            const auto &op = bus.trace[k];
            if (op.kind == "msr_w" && op.addr == 0x150u) {
                const std::uint32_t hi = static_cast<std::uint32_t>(op.value >> 32);
                if (hi == (0x80000211u | (0x10u << 13))) idxSet0 = k;
                if (hi == (0x80000210u | (0x20u << 13))) idxGet1 = k;
            }
            if (op.kind == "msr_w" && op.addr == 0x620u) {
                if (op.cpu == 0u) idxMsr0 = k;
                if (op.cpu == 2u) idxMsr1 = k;
            }
        }
        assert(idxSet0 > 0u && idxSet0 < idxMsr0 && idxMsr0 < idxGet1 && idxGet1 < idxMsr1);
    }

    // 6. Delta-46 #42: IntelCtl6Controller::onApplyVoltage per-core loop, R8 P-core/E-core filter,
    //    and set_percore_nvl_global_offset (OCMB 0x80000033) path!
    {
        MockLowLevelBus bus;
        IntelCtl6Deps deps;
        deps.bus = &bus;
        IntelCtl6Controller ctl6(topo, 0xfed10000ULL);
        // topo: cores 0..3 P-cores (physIds 0x10, 0x11, 0x20, 0x21); cores 4..5 E-cores (physIds 0x30, 0x31)

        // 6a. Domain 0 (P-cores), Manual 1250 mV -> ONLY P-cores written (4 cores), ZERO E-cores!
        bus.ocmbWrites.clear();
        assert(ctl6.onApplyVoltage(deps, 0u, IntelVoltageMode::Manual, "1250").error == 0);
        std::set<std::uint32_t> pManualSetCmds;
        for (const auto &w : bus.ocmbWrites) {
            if ((w.first & 0xffu) == 0x11u) pManualSetCmds.insert(w.first);
        }
        assert(pManualSetCmds.size() == 4u);
        assert(pManualSetCmds.count(0x80000011u | (0x10u << 13)) == 1u);
        assert(pManualSetCmds.count(0x80000011u | (0x11u << 13)) == 1u);
        assert(pManualSetCmds.count(0x80000011u | (0x20u << 13)) == 1u);
        assert(pManualSetCmds.count(0x80000011u | (0x21u << 13)) == 1u);
        assert(pManualSetCmds.count(0x80000011u | (0x30u << 13)) == 0u);
        assert(pManualSetCmds.count(0x80000011u | (0x31u << 13)) == 0u);

        // 6b. Domain 1 (E-cores), Manual 1100 mV -> ONLY E-cores written (2 cores), ZERO P-cores!
        bus.ocmbWrites.clear();
        assert(ctl6.onApplyVoltage(deps, 1u, IntelVoltageMode::Manual, "1100").error == 0);
        std::set<std::uint32_t> eManualSetCmds;
        for (const auto &w : bus.ocmbWrites) {
            if ((w.first & 0xffu) == 0x11u) eManualSetCmds.insert(w.first);
        }
        assert(eManualSetCmds.size() == 2u);
        assert(eManualSetCmds.count(0x80000011u | (0x30u << 13)) == 1u);
        assert(eManualSetCmds.count(0x80000011u | (0x31u << 13)) == 1u);
        assert(eManualSetCmds.count(0x80000011u | (0x10u << 13)) == 0u);

        // 6c. Domain 1 (E-cores), Offset -25 mV -> set_percore_nvl_global_offset OCMB 0x80000033 on ONLY E-cores!
        bus.ocmbWrites.clear();
        assert(ctl6.onApplyVoltage(deps, 1u, IntelVoltageMode::Offset, "-25").error == 0);
        std::vector<std::pair<std::uint32_t, std::uint32_t>> eOffsetWrites;
        for (const auto &w : bus.ocmbWrites) {
            if ((w.first & 0xffu) == 0x33u) eOffsetWrites.push_back(w);
        }
        assert(eOffsetWrites.size() == 2u);
        assert(eOffsetWrites[0].first == (0x80000033u | (0x30u << 13)));
        assert(eOffsetWrites[1].first == (0x80000033u | (0x31u << 13)));
        // (-25 * 1024000) / 1000000 = -25 -> ((-25 & 0x3ff) << 21) | 0x80000000u
        const std::uint32_t wantNeg25 = (static_cast<std::uint32_t>(-25 & 0x3ff) << 21) | 0x80000000u;
        assert(eOffsetWrites[0].second == wantNeg25);
        assert(eOffsetWrites[1].second == wantNeg25);

        // 6d. Domain 3 (Ring [CU0/CU1]), Offset +20 mV -> 0x80000233 on CCD0 (0x10) and CCD1 (0x20)!
        bus.ocmbWrites.clear();
        assert(ctl6.onApplyVoltage(deps, 3u, IntelVoltageMode::Offset, "20").error == 0);
        std::vector<std::pair<std::uint32_t, std::uint32_t>> ringOffsetWrites;
        for (const auto &w : bus.ocmbWrites) {
            if ((w.first & 0xffu) == 0x33u) ringOffsetWrites.push_back(w);
        }
        assert(ringOffsetWrites.size() == 2u);
        assert(ringOffsetWrites[0].first == (0x80000233u | (0x10u << 13)));
        assert(ringOffsetWrites[1].first == (0x80000233u | (0x20u << 13)));
        // (20 * 1024000) / 1000000 = 20 -> (20 << 21)
        assert(ringOffsetWrites[0].second == (20u << 21));
    }
}

} // namespace

int main() {
    testControlsDispatch();
    testGroupASubWidgets();
    testNovaLakeCpuAll10Methods();
    testSharedHelpersAndHazards();
    testIntelCtl6AllR8DiffsAndHazards();
    testGroupCControlsAndWorkers();
    testRegistryAndCaptures();
    testCriticalGuardInvariants();
    testDeepReaD07AndDelta46Regressions();
    std::cout << "r84 s04a intel ctl core: 9 scenario groups passed\n";
    return 0;
}
