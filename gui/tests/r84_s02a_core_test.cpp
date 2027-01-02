// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s02a_board_vrm.h"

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
#include <iostream>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;
using namespace octool::core::s02a;

namespace {

int gTestsPassed = 0;

bool hasQuirk(const S02aStatus &st, const char *tag) {
    for (const auto &q : st.quirksTriggered) {
        if (q == tag) return true;
    }
    return false;
}

bool near(double a, double b, double eps = 1e-4) {
    return std::fabs(a - b) <= eps;
}

// ---------------------------------------------------------------------------
// Deterministic Mock Transports (Zero Hardware Touch, Zero Wall-Clock Sleep)
// ---------------------------------------------------------------------------

class MockClock final : public R8Clock {
public:
    std::uint64_t now = 0;
    unsigned delayCalls = 0;
    std::uint64_t totalDelayedUs = 0;
    int failDelayErr = 0;
    int failDelayAtCall = -1;

    std::uint64_t nowUs() const override { return now; }
    int delayUs(std::uint32_t us) override {
        ++delayCalls;
        if (failDelayErr != 0 && (failDelayAtCall < 0 || static_cast<int>(delayCalls) == failDelayAtCall)) {
            return failDelayErr;
        }
        now += us;
        totalDelayedUs += us;
        return 0;
    }
};

struct EcWriteRecord {
    std::uint8_t bank;
    std::uint8_t offset;
    std::uint8_t value;
};

class MockEc final : public R8EcTransport {
public:
    std::map<std::uint16_t, std::uint8_t> ram;
    std::vector<EcWriteRecord> writeLog;
    int stopCount = 0;
    int startCount = 0;
    int failReadErr = 0;
    int failWriteErr = 0;
    int resumeErrOnWriteWord = 0;
    int failStopErr = 0;
    int failStartErr = 0;

    static std::uint16_t k(std::uint8_t b, std::uint8_t o) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(b) << 8) | o);
    }
    void setByte(std::uint8_t b, std::uint8_t o, std::uint8_t v) { ram[k(b, o)] = v; }
    void setBe16(std::uint8_t b, std::uint8_t o, std::uint16_t v) {
        ram[k(b, o)] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
        ram[k(b, static_cast<std::uint8_t>(o + 1u))] = static_cast<std::uint8_t>(v & 0xffu);
    }
    std::uint8_t getByte(std::uint8_t b, std::uint8_t o) const {
        const auto it = ram.find(k(b, o));
        return (it != ram.end()) ? it->second : 0u;
    }
    std::uint16_t getBe16(std::uint8_t b, std::uint8_t o) const {
        return static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(getByte(b, o)) << 8) |
            getByte(b, static_cast<std::uint8_t>(o + 1u)));
    }

    int readEcRamByte(std::uint8_t b, std::uint8_t o, std::uint8_t &out) override {
        out = 0;
        if (failReadErr != 0) return failReadErr;
        out = getByte(b, o);
        return 0;
    }
    int writeEcRamByte(std::uint8_t b, std::uint8_t o, std::uint8_t v) override {
        if (failWriteErr != 0) return failWriteErr;
        ram[k(b, o)] = v;
        writeLog.push_back(EcWriteRecord{b, o, v});
        return 0;
    }
    int readEcRamWord(std::uint8_t b, std::uint8_t o, std::uint16_t &out) override {
        std::uint8_t hi = 0, lo = 0;
        int rc = readEcRamByte(b, o, hi);
        if (rc == 0) rc = readEcRamByte(b, static_cast<std::uint8_t>(o + 1u), lo);
        out = static_cast<std::uint16_t>((static_cast<std::uint16_t>(hi) << 8) | lo);
        return rc;
    }
    int writeEcRamWord(std::uint8_t b, std::uint8_t o, std::uint16_t v) override {
        int rc = writeEcRamByte(b, o, static_cast<std::uint8_t>((v >> 8) & 0xffu));
        if (rc == 0) rc = writeEcRamByte(b, static_cast<std::uint8_t>(o + 1u), static_cast<std::uint8_t>(v & 0xffu));
        return rc;
    }
    int stopEc() override {
        if (failStopErr != 0) return failStopErr;
        ++stopCount;
        return 0;
    }
    int startEc() override {
        ++startCount;
        return failStartErr;
    }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }
};

struct SmbusEvent {
    bool write;
    int width;
    std::uint8_t addr;
    std::uint8_t cmd;
    std::uint16_t value;
};

class MockSmbus final : public R8SmbusI2cTransport {
public:
    std::map<std::uint8_t, R8BusProbeStatus> probes;
    std::map<std::uint16_t, std::uint8_t> bytes;
    std::map<std::uint16_t, std::uint16_t> words;
    // Optional clkgen_9595 16-bit internal register map (addr 0xd2, cmd 0xd0/0xd2).
    bool clkgen9595Mode = false;
    std::uint16_t clkgenLastReg = 0;
    std::map<std::uint16_t, std::uint8_t> clkgenRegs;
    std::vector<SmbusEvent> log;
    int failReadErr = 0;
    int failWriteErr = 0;
    int resumeErrOnWriteWord = 0;

    static std::uint16_t k(std::uint8_t a, std::uint8_t c) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(a) << 8) | c);
    }

    R8BusProbeStatus probeAddress(std::uint8_t addr, R8BusStatus *) override {
        const auto it = probes.find(addr);
        return (it != probes.end()) ? it->second : R8BusProbeStatus::Miss;
    }
    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out, R8BusStatus *) override {
        out = 0;
        if (failReadErr != 0) return failReadErr;
        if (clkgen9595Mode && addr == 0xd2u && cmd == 0xd2u) {
            const auto it = clkgenRegs.find(clkgenLastReg);
            out = (it != clkgenRegs.end()) ? it->second : 0u;
        } else {
            const auto it = bytes.find(k(addr, cmd));
            out = (it != bytes.end()) ? it->second : 0u;
        }
        log.push_back(SmbusEvent{false, 1, addr, cmd, out});
        return 0;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val, R8BusStatus *) override {
        if (failWriteErr != 0) return failWriteErr;
        if (clkgen9595Mode && addr == 0xd2u && cmd == 0xd2u) {
            clkgenRegs[clkgenLastReg] = val;
        } else {
            bytes[k(addr, cmd)] = val;
        }
        log.push_back(SmbusEvent{true, 1, addr, cmd, val});
        return 0;
    }
    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out, R8BusStatus *) override {
        out = 0;
        if (failReadErr != 0) return failReadErr;
        const auto it = words.find(k(addr, cmd));
        out = (it != words.end()) ? it->second : 0u;
        log.push_back(SmbusEvent{false, 2, addr, cmd, out});
        return 0;
    }
    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val, R8BusStatus *) override {
        if (failWriteErr != 0) return failWriteErr;
        if (clkgen9595Mode && addr == 0xd2u && cmd == 0xd0u) {
            // Undo BE16 byte swap from rol si,8 to recover 16-bit register address.
            clkgenLastReg = static_cast<std::uint16_t>(((val & 0x00ffu) << 8) | ((val & 0xff00u) >> 8));
        }
        words[k(addr, cmd)] = val;
        log.push_back(SmbusEvent{true, 2, addr, cmd, val});
        return 0;
    }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t, std::uint8_t *, std::size_t, R8BusStatus *) override { return -ENOTSUP; }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t, const std::uint8_t *, std::size_t, R8BusStatus *) override { return -ENOTSUP; }
    int resetController() override { return 0; }
};

struct SvidCall {
    std::uint8_t page;
    std::uint8_t cmd;
    std::uint32_t data;
};

class MockVrm final : public R8VrmController {
public:
    explicit MockVrm(R8VrmFamily fam = R8VrmFamily::Vrm1356, std::uint8_t addr = 0x40u)
        : fam_(fam), addr_(addr), loop_(0u) {}

    std::map<std::uint32_t, std::uint32_t> regs;
    std::map<std::uint32_t, double> scaled;
    std::vector<SvidCall> svidLog;
    std::vector<std::pair<std::uint8_t, std::uint16_t> > writeLog;
    unsigned disableOcpCalls = 0;
    int failSetLoopErr = 0;
    int failReadErr = 0;
    int failReadOnLoop = -1;
    int failWriteErr = 0;
    int resumeErrOnReadWord = 0;
    int resumeErrOnWriteWord = 0;

    static std::uint32_t k(std::uint8_t loop, std::uint16_t reg) {
        return (static_cast<std::uint32_t>(loop) << 16) | reg;
    }

    void setTelemetry(std::uint8_t loop, double vout, double iout, double pout,
                      double temp, double vin, double iin, double pin) {
        scaled[k(loop, VrmReg::kTelemetryVout)] = vout;
        scaled[k(loop, VrmReg::kTelemetryIout)] = iout;
        scaled[k(loop, VrmReg::kTelemetryPout)] = pout;
        scaled[k(loop, VrmReg::kTelemetryTemp)] = temp;
        scaled[k(loop, VrmReg::kTelemetryVin)]  = vin;
        scaled[k(loop, VrmReg::kTelemetryIin)]  = iin;
        scaled[k(loop, VrmReg::kTelemetryPin)]  = pin;
    }

    R8VrmFamily family() const override { return fam_; }
    std::uint8_t address() const override { return addr_; }
    int setLoopOrPage(std::uint8_t p) override {
        if (failSetLoopErr != 0) return failSetLoopErr;
        loop_ = p;
        return 0;
    }
    R8VrmTransferResult readWord(std::uint16_t r) override {
        R8VrmTransferResult tr;
        if (failReadErr != 0 && (failReadOnLoop < 0 || static_cast<int>(loop_) == failReadOnLoop)) {
            tr.error = failReadErr;
            return tr;
        }
        const auto rk = k(loop_, r);
        const auto it = regs.find(rk);
        tr.rawValue = (it != regs.end()) ? it->second : 0u;
        const auto sit = scaled.find(rk);
        tr.scaledValue = (sit != scaled.end()) ? sit->second : static_cast<double>(tr.rawValue);
        tr.resumeError = resumeErrOnReadWord;
        return tr;
    }
    R8VrmTransferResult writeWord(std::uint16_t r, std::uint16_t v) override {
        R8VrmTransferResult tr;
        if (failWriteErr != 0) { tr.error = failWriteErr; return tr; }
        regs[k(loop_, r)] = v;
        scaled[k(loop_, r)] = static_cast<double>(v);
        writeLog.push_back(std::make_pair(loop_, r));
        tr.writeAttempted = true;
        tr.rawValue = v;
        tr.resumeError = resumeErrOnWriteWord;
        return tr;
    }
    R8VrmTransferResult readDword(std::uint16_t r) override { return readWord(r); }
    R8VrmTransferResult writeDword(std::uint16_t r, std::uint32_t v) override {
        R8VrmTransferResult tr;
        if (failWriteErr != 0) { tr.error = failWriteErr; return tr; }
        regs[k(loop_, r)] = v;
        writeLog.push_back(std::make_pair(loop_, r));
        tr.writeAttempted = true;
        tr.rawValue = v;
        tr.resumeError = resumeErrOnWriteWord;
        return tr;
    }
    R8VrmTransferResult disableOcp(unsigned) override {
        R8VrmTransferResult tr;
        if (failWriteErr != 0) { tr.error = failWriteErr; return tr; }
        ++disableOcpCalls;
        tr.writeAttempted = true;
        return tr;
    }
    R8VrmTransferResult writeSvidCmd(std::uint8_t page, std::uint8_t cmd, std::uint32_t data) override {
        R8VrmTransferResult tr;
        if (failWriteErr != 0) { tr.error = failWriteErr; return tr; }
        svidLog.push_back(SvidCall{page, cmd, data});
        tr.writeAttempted = true;
        return tr;
    }

private:
    R8VrmFamily fam_;
    std::uint8_t addr_;
    std::uint8_t loop_;
};

// Mock low-level I/O + PCI + MSR bus modeling Nuvoton Super-I/O (0x2e/0x2f + banked HWM).
class MockSioBus final : public R8LowLevelBus {
public:
    MockClock clk;
    bool efUnlocked = false;
    int efKeyCount = 0;
    int efEnterCount = 0;
    int efExitCount = 0;
    std::uint8_t sioIndex = 0;
    std::map<std::uint8_t, std::uint8_t> sioCr; // Super-I/O config registers (e.g. 0x28, 0x60, 0x61)

    std::uint16_t hwmIndexPort = 0x0295u;
    std::uint8_t hwmIndex = 0;
    std::uint8_t hwmBank = 0;
    std::map<std::uint16_t, std::uint8_t> hwmRegs; // (bank << 8) | reg
    std::vector<std::pair<std::uint8_t, std::uint8_t> > hwmWriteLog;
    std::vector<std::pair<std::uint8_t, std::uint8_t> > hwmReadLog;
    std::vector<std::pair<std::uint16_t, std::uint8_t> > ioWriteLog;

    std::uint32_t fchPciId = 0x14d81022u; // AMD 1022:14d8
    std::map<std::uint32_t, std::uint64_t> msrs;
    int failIoErr = 0;
    int failExitEfErr = 0;

    MockSioBus() {
        sioCr[0x28u] = 0x10u; // bit 4 set initially
        sioCr[0x60u] = 0x02u; // base hi = 0x02
        sioCr[0x61u] = 0x90u; // base lo = 0x90 -> index = 0x0295
        hwmRegs[hk(0u, 0x4fu)] = 0xa3u; // Nuvoton Vendor ID low byte
    }

    static std::uint16_t hk(std::uint8_t b, std::uint8_t r) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(b) << 8) | r);
    }

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t port, int, std::uint32_t &out) override {
        out = 0;
        if (failIoErr != 0) return failIoErr;
        if (port == 0x2fu) {
            const auto it = sioCr.find(sioIndex);
            out = (it != sioCr.end()) ? it->second : 0u;
            return 0;
        }
        if (port == static_cast<std::uint16_t>(hwmIndexPort + 1u)) {
            if (hwmIndex == 0x4eu) {
                out = hwmBank;
            } else {
                hwmReadLog.push_back(std::make_pair(hwmBank, hwmIndex));
                const auto it = hwmRegs.find(hk(hwmBank, hwmIndex));
                out = (it != hwmRegs.end()) ? it->second : 0u;
            }
            return 0;
        }
        return 0;
    }
    int ioWrite(std::uint16_t port, int, std::uint32_t value) override {
        if (failIoErr != 0) return failIoErr;
        const std::uint8_t v = static_cast<std::uint8_t>(value & 0xffu);
        ioWriteLog.push_back(std::make_pair(port, v));
        if (port == 0x2eu) {
            if (v == 0x87u) {
                ++efKeyCount;
                if (efKeyCount >= 2) {
                    efUnlocked = true;
                    efKeyCount = 0;
                    ++efEnterCount;
                }
                return 0;
            }
            efKeyCount = 0;
            if (v == 0xaau) {
                if (failExitEfErr != 0) return failExitEfErr;
                efUnlocked = false;
                ++efExitCount;
                return 0;
            }
            sioIndex = v;
            return 0;
        }
        if (port == 0x2fu) {
            sioCr[sioIndex] = v;
            return 0;
        }
        if (port == hwmIndexPort) {
            hwmIndex = v;
            return 0;
        }
        if (port == static_cast<std::uint16_t>(hwmIndexPort + 1u)) {
            if (hwmIndex == 0x4eu) {
                hwmBank = v;
            } else {
                hwmRegs[hk(hwmBank, hwmIndex)] = v;
                hwmWriteLog.push_back(std::make_pair(hwmBank, hwmIndex));
            }
            return 0;
        }
        return 0;
    }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0; return 0; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return 0; }
    int pciRead(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off, int, std::uint32_t &out) override {
        out = 0;
        if (bus == 0u && dev == 0x14u && fn == 3u && off == 0x00u) {
            out = fchPciId;
        }
        return 0;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { return 0; }
    int msrRead(unsigned, std::uint32_t reg, std::uint64_t &out) override {
        const auto it = msrs.find(reg);
        out = (it != msrs.end()) ? it->second : 0u;
        return 0;
    }
    int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { return 0; }
    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { return CpuIdReply(); }
    R8Clock &clock() override { return clk; }
};

// ---------------------------------------------------------------------------
// Test 1: Catalog (28 Classes), Registry (23 Actions), -EPERM & Launch Gates
// ---------------------------------------------------------------------------
void testCatalogRegistryAndLaunchGates() {
    const auto &catalog = s02aClassCatalog();
    assert(catalog.size() == 28u);
    unsigned modifiedCount = 0;
    unsigned readOnlyCount = 0;
    for (const auto &c : catalog) {
        if (c.modifiedInNewElf) {
            ++modifiedCount;
            assert(std::string(c.name) == "nvl_mb");
        }
        if (c.readOnly) ++readOnlyCount;
    }
    assert(modifiedCount == 1u);
    assert(readOnlyCount == 10u);

    // Registry table contract (23 actions matching board_panel_registry.h & findR8PanelAction by-value ABI)
    PanelActionTable (*registryFn)() = &r84S02aActions;
    const PanelActionTable tbl = registryFn();
    assert(tbl.entries != nullptr);
    assert(tbl.count == 23u);

    const char *const roNames[6] = {
        "vrmread", "vrmread-am5", "vrmread-free", "vrmread-free-ecram", "vrmzenith", "vlatch-read"
    };
    const std::map<std::string, std::string> illegalEdit{{"lineEdit", "1200"}};
    const capture_json::Json emptyObj = capture_json::Parser("{}").parse();
    for (const char *name : roNames) {
        const PanelAction *a = findPanelActionInTable(tbl, "global", name);
        assert(a != nullptr);
        assert(!a->editable);
        assert(a->decode != nullptr);
        // Direct write-edit attempt MUST be rejected with -EPERM.
        BoardPanelResult res;
        res.board = "global";
        res.action = name;
        a->decode(emptyObj, res, &illegalEdit);
        assert(res.error == -EPERM);
    }

    // Verify editable flags for representative non-read-only actions across boards
    assert(findPanelActionInTable(tbl, "global", "asusvrm")->editable);
    assert(findPanelActionInTable(tbl, "arl", "v-clamp3")->editable);
    assert(findPanelActionInTable(tbl, "global", "fan-control")->editable);
    assert(findPanelActionInTable(tbl, "z790", "adl-mb")->editable);
    assert(findPanelActionInTable(tbl, "arl", "arl-mb")->editable);
    assert(findPanelActionInTable(tbl, "nvl", "nvl-mb")->editable);
    assert(findPanelActionInTable(tbl, "nvl", "nvl-mb2")->editable);
    assert(findPanelActionInTable(tbl, "nvl", "nvl-tuners")->editable);
    assert(findPanelActionInTable(tbl, "nvl", "nvl-vrm-module")->editable);
    assert(findPanelActionInTable(tbl, "x870e", "am5-mb3")->editable);
    assert(findPanelActionInTable(tbl, "x870e", "am5-mb4")->editable);

    // Capture decoding round-trip for nvl-mb (verifying balanced EC arbitration)
    {
        const auto j = capture_json::Parser("{\"checkvrm\":22,\"word_0x39\":33897}").parse();
        BoardPanelResult res;
        res.board = "nvl";
        res.action = "nvl-mb";
        findPanelActionInTable(tbl, "nvl", "nvl-mb")->decode(j, res, nullptr);
        assert(res.error == 0);
        assert(res.fields.size() == 2u);
        assert(res.fields[0].raw == "1"); // 0x8469 == 33897 -> hidden
        assert(res.fields[1].raw == "1"); // balanced
    }

    // MainWindow 11 launch gates (exhaustive coverage of all 11 slots + VRM dispatch map)
    S02aLaunchContext ctx;
    assert(resolveS02aLaunch(S02aMainWindowSlot::Asp1405_1400, ctx).spawnedClasses[0] == "asusvrm");
    assert(resolveS02aLaunch(S02aMainWindowSlot::DosItems, ctx).spawnedClasses[0] == "dos");
    assert(resolveS02aLaunch(S02aMainWindowSlot::VLatch, ctx).spawnedClasses[0] == "vlatch");
    assert(resolveS02aLaunch(S02aMainWindowSlot::HeavyDos, ctx).spawnedClasses[0] == "heavy_dos");

    ctx.sioVendorA3 = false;
    assert(!resolveS02aLaunch(S02aMainWindowSlot::FanControl, ctx).allowed);
    ctx.sioVendorA3 = true;
    assert(resolveS02aLaunch(S02aMainWindowSlot::FanControl, ctx).allowed);

    ctx.isAmd = false;
    assert(!resolveS02aLaunch(S02aMainWindowSlot::VarEdc, ctx).allowed);
    assert(resolveS02aLaunch(S02aMainWindowSlot::RingDos, ctx).allowed);
    ctx.isAmd = true;
    assert(resolveS02aLaunch(S02aMainWindowSlot::VarEdc, ctx).allowed);
    assert(!resolveS02aLaunch(S02aMainWindowSlot::RingDos, ctx).allowed);

    // NVL launch routing: VZEDC -> nvl_mb2; default NVL -> nvl_mb + nvl_tuners
    S02aLaunchContext nvlCtx;
    nvlCtx.isNvl = true;
    nvlCtx.mobo = "ROG VZEDC APEX";
    auto d1 = resolveS02aLaunch(S02aMainWindowSlot::AdlMb, nvlCtx);
    assert(d1.allowed && d1.spawnedClasses.size() == 1u && d1.spawnedClasses[0] == "nvl_mb2");

    nvlCtx.mobo = "ROG MAXIMUS Z990";
    auto d2 = resolveS02aLaunch(S02aMainWindowSlot::AdlMb, nvlCtx);
    assert(d2.allowed && d2.spawnedClasses.size() == 2u &&
           d2.spawnedClasses[0] == "nvl_mb" && d2.spawnedClasses[1] == "nvl_tuners");

    // VRM launch dispatcher (all Cluster 1 view targets; D01-01 NVL default & ecSmb4c -> vrmread_free)
    S02aLaunchContext vrmCtx;
    vrmCtx.isNvl = true;
    auto dvDef = resolveS02aLaunch(S02aMainWindowSlot::Vrm, vrmCtx);
    assert(dvDef.allowed && dvDef.readOnly && dvDef.spawnedClasses[0] == "vrmread_free");
    vrmCtx.ecSmb4cPresent = true;
    auto dv4c = resolveS02aLaunch(S02aMainWindowSlot::Vrm, vrmCtx);
    assert(dv4c.allowed && dv4c.readOnly && dv4c.spawnedClasses[0] == "vrmread_free");
    vrmCtx.checkVrmCode = 0x16;
    auto dv1 = resolveS02aLaunch(S02aMainWindowSlot::Vrm, vrmCtx);
    assert(dv1.allowed && dv1.readOnly && dv1.spawnedClasses[0] == "vrmread_free");

    S02aLaunchContext amdVrm;
    amdVrm.isAmd = true;
    amdVrm.mobo = "Pro WS TRX50-SAGE WIFI";
    assert(resolveS02aLaunch(S02aMainWindowSlot::Vrm, amdVrm).spawnedClasses[0] == "vrmread_free_ecram");
    amdVrm.mobo = "ROG ZENITH II EXTREME";
    assert(resolveS02aLaunch(S02aMainWindowSlot::Vrm, amdVrm).spawnedClasses[0] == "vrmzenith");
    amdVrm.mobo = "ROG CROSSHAIR X870E";
    amdVrm.ecSmbAm5Present = true;
    assert(resolveS02aLaunch(S02aMainWindowSlot::Vrm, amdVrm).spawnedClasses[0] == "vrmread_am5");
    S02aLaunchContext intelDefVrm;
    assert(resolveS02aLaunch(S02aMainWindowSlot::Vrm, intelDefVrm).spawnedClasses[0] == "vrmread");
    intelDefVrm.mobo = "PRO WS W790E-SAGE";
    assert(resolveS02aLaunch(S02aMainWindowSlot::Vrm, intelDefVrm).spawnedClasses[0] == "vrmread_free");

    // V-Clamp routing
    S02aLaunchContext arlCtx;
    arlCtx.isArl = true;
    assert(resolveS02aLaunch(S02aMainWindowSlot::VClamp, arlCtx).spawnedClasses[0] == "v_clamp3");
    S02aLaunchContext crossCtx;
    crossCtx.mobo = "ROG CROSSHAIR X670E";
    assert(resolveS02aLaunch(S02aMainWindowSlot::VClamp, crossCtx).spawnedClasses[0] == "v_clamp2");

    // AM5 MB routing (D01-01: case-insensitive TRX50/WRX90E + isTr5Es/isShimada -> tr5_mb + 2x am5_vrm_module)
    S02aLaunchContext am5Ctx;
    am5Ctx.isAmd = true;
    am5Ctx.mobo = "Pro WS TRX50-SAGE WIFI";
    assert(resolveS02aLaunch(S02aMainWindowSlot::Am5Mb2, am5Ctx).spawnedClasses[0] == "tr5_mb2");
    am5Ctx.mobo = "Pro WS WRX90E-SAGE SE";
    assert(resolveS02aLaunch(S02aMainWindowSlot::Am5Mb2, am5Ctx).spawnedClasses[0] == "tr5_mb2");
    am5Ctx.mobo = "TR5 Engineering";
    am5Ctx.isTr5Es = true;
    auto tr5Dec = resolveS02aLaunch(S02aMainWindowSlot::Am5Mb2, am5Ctx);
    assert(tr5Dec.allowed && tr5Dec.spawnedClasses.size() == 3u &&
           tr5Dec.spawnedClasses[0] == "tr5_mb" &&
           tr5Dec.spawnedClasses[1] == "am5_vrm_module" &&
           tr5Dec.spawnedClasses[2] == "am5_vrm_module");
    am5Ctx.isTr5Es = false;
    am5Ctx.isShimada = true;
    auto shimDec = resolveS02aLaunch(S02aMainWindowSlot::Am5Mb2, am5Ctx);
    assert(shimDec.allowed && shimDec.spawnedClasses.size() == 3u &&
           shimDec.spawnedClasses[0] == "tr5_mb" &&
           shimDec.spawnedClasses[1] == "am5_vrm_module" &&
           shimDec.spawnedClasses[2] == "am5_vrm_module");
    am5Ctx.isShimada = false;
    am5Ctx.mobo.clear();
    am5Ctx.isAywOc = true;
    assert(resolveS02aLaunch(S02aMainWindowSlot::Am5Mb2, am5Ctx).spawnedClasses[0] == "am5_mb4");
    am5Ctx.isAywOc = false;
    assert(resolveS02aLaunch(S02aMainWindowSlot::Am5Mb2, am5Ctx).spawnedClasses[0] == "am5_mb3");

    // Capture decoder smoke checks for additional read-only and editable actions
    {
        BoardPanelResult rEcram;
        rEcram.board = "global"; rEcram.action = "vrmread-free-ecram";
        const auto jE = capture_json::Parser("{\"vout_mv\":1150,\"iout_a\":40,\"pout_w\":46,\"temp_c\":300}").parse();
        findPanelActionInTable(tbl, "global", "vrmread-free-ecram")->decode(jE, rEcram, nullptr);
        assert(rEcram.error == 0 && rEcram.fields.size() == 4u && rEcram.fields[3].display == "300C");

        BoardPanelResult rVl;
        rVl.board = "global"; rVl.action = "vlatch-read";
        const auto jV = capture_json::Parser("{\"vmax_raw\":100,\"vmin_raw\":200}").parse();
        findPanelActionInTable(tbl, "global", "vlatch-read")->decode(jV, rVl, nullptr);
        assert(rVl.error == 0 && rVl.fields.size() == 3u && rVl.fields[2].raw == "0"); // clamped!

        BoardPanelResult rDos;
        rDos.board = "global"; rDos.action = "dos";
        const std::map<std::string, std::string> dosEd{{"lineEdit", "80"}};
        findPanelActionInTable(tbl, "global", "dos")->decode(emptyObj, rDos, &dosEd);
        assert(rDos.error == 0 && rDos.panelTextEdits.size() == 1u);
    }

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 2: Cluster 1 -- Raw VRM Views (All 10 Classes + LQ-C1-01..07)
// ---------------------------------------------------------------------------
void testCluster1RawVrm() {
    // 1. ADL_VRM_ECRAM synthetic Vin=12000, Pin=Pout/0.9, Iin=Pin/12
    MockEc ec;
    ec.setByte(4, 0x00u, 0x10u);
    ec.setBe16(4, 0x1bu, 1325u); // Vout mV
    ec.setBe16(4, 0x19u, 120u);  // Iout A
    ec.setBe16(4, 0x1du, 180u);  // Pout W
    ec.setByte(4, 0x18u, 54u);   // Temp C (8-bit!)

    VrmTelemetrySample adlSample;
    S02aStatus st = pollAdlVrmEcram(ec, adlSample);
    assert(st.error == 0);
    assert(ec.getByte(4, 0x00u) == 0x12u); // (0x10 & 0xfc) | 0x02
    assert(ec.getByte(4, 0x02u) == 0x00u);
    assert(near(adlSample.voutMv, 1325.0));
    assert(near(adlSample.ioutA, 120.0));
    assert(near(adlSample.poutW, 180.0));
    assert(near(adlSample.tempC, 54.0));
    assert(adlSample.syntheticInput && adlSample.hasInputMetrics);
    assert(near(adlSample.vinMv, 12000.0));
    assert(near(adlSample.pinW, 200.0));          // 180 / 0.9
    assert(near(adlSample.iinA, 200.0 / 12.0));
    auto disp7 = formatVrmTelemetryDisplay(adlSample);
    assert(disp7.size() == 7u);
    assert(disp7[0] == "1325mv" && disp7[1] == "120A" && disp7[2] == "180w" && disp7[3] == "54C");
    assert(disp7[4] == "12000mv" && disp7[6] == "200w");
    // D04-05: FaithfulElfReplay showpoint 5-sig-fig (metrics 0..5) / 6-sig-fig (pinW)
    auto disp7Rep = formatVrmTelemetryDisplay(adlSample, S02aExecMode::FaithfulElfReplay);
    assert(disp7Rep.size() == 7u);
    assert(disp7Rep[0] == "1325.0mv" && disp7Rep[3] == "54.000C" && disp7Rep[6] == "200.000w");

    // 2. VRM_ECRAM 16-bit BE Temp (0x17..0x18) vs 8-bit in ADL_VRM_ECRAM!
    ec.setBe16(4, 0x17u, 0x0105u); // 261 -> proves 16-bit BE read
    VrmTelemetrySample ecramSample;
    st = pollVrmEcramRail(ec, 3u, "VSOC", ecramSample);
    assert(st.error == 0);
    assert(ec.getByte(4, 0x02u) == 3u);
    assert(!ecramSample.hasInputMetrics);
    assert(near(ecramSample.tempC, 261.0));
    auto disp4 = formatVrmTelemetryDisplay(ecramSample);
    assert(disp4.size() == 4u);

    // 3. VrmReadView: LQ-C1-01 (no exit(0)), LQ-C1-02 (cooperative cancel), LQ-C1-03 (single timer)
    VrmReadView vread;
    assert(vread.attemptWrite().error == -EPERM);
    S02aStatus missSafe = vread.init(0, true, S02aExecMode::SafeHardwareWrite);
    assert(missSafe.error == -ENODEV && !missSafe.wouldExitProcess);
    S02aStatus missReplay = vread.init(0, true, S02aExecMode::FaithfulElfReplay);
    assert(missReplay.error == -ENODEV && missReplay.wouldExitProcess && hasQuirk(missReplay, "LQ-C1-01"));

    S02aStatus okSafe = vread.init(3, true, S02aExecMode::SafeHardwareWrite);
    assert(okSafe.error == 0 && vread.usesAdlEcram() && vread.timerCount() == 1u);
    S02aStatus okReplay = vread.init(3, true, S02aExecMode::FaithfulElfReplay);
    assert(okReplay.error == 0 && vread.timerCount() == 2u && hasQuirk(okReplay, "LQ-C1-03"));

    MockClock clk;
    std::atomic<bool> finished(false);
    S02aStatus cTo = vread.close(finished, clk, 5000u, S02aExecMode::SafeHardwareWrite);
    assert(cTo.error == -ETIMEDOUT && clk.totalDelayedUs == 5000u);
    finished.store(true);
    S02aStatus cOk = vread.close(finished, clk, 5000u, S02aExecMode::FaithfulElfReplay);
    assert(cOk.error == 0 && hasQuirk(cOk, "LQ-C1-02"));

    // 4. VrmReadAm5View: probe fallback + LQ-C1-04 disconnect fix
    MockSmbus ecsmb, fchsmb, ecsmb2;
    ecsmb.probes[0x1cu] = R8BusProbeStatus::Hit;   // fallback VMisc 0x1db0
    ecsmb2.probes[0xc0u] = R8BusProbeStatus::Hit;  // fallback VDDIO 0x783
    VrmReadAm5View am5;
    assert(am5.attemptWrite().error == -EPERM);
    assert(am5.init(0, &ecsmb, &fchsmb, &ecsmb2).error == -ENODEV);
    assert(am5.init(9, &ecsmb, &fchsmb, &ecsmb2).error == 0);
    assert(am5.vmiscModel() == 0x1db0u && am5.vddioModel() == 0x0783u && am5.timerConnected());

    MockVrm vPrim, vMisc, vVddio;
    vPrim.setTelemetry(0, 1250, 90, 112.5, 48, 12000, 10, 120);
    vPrim.setTelemetry(1, 1150, 20, 23.0, 42, 12000, 2, 24);
    vMisc.setTelemetry(0, 1050, 5, 5.25, 39, 12000, 0.5, 6);
    vVddio.setTelemetry(0, 1100, 4, 4.4, 38, 12000, 0.4, 4.8);
    std::array<VrmTelemetrySample, 4> am5Out;
    assert(am5.poll(&vPrim, &vMisc, &vVddio, am5Out).error == 0);
    assert(near(am5Out[0].voutMv, 1250.0) && near(am5Out[1].voutMv, 1150.0) &&
           near(am5Out[2].voutMv, 1050.0) && near(am5Out[3].voutMv, 1100.0));

    // Replay leaves timerConnected == true (LQ-C1-04); Safe clears it cleanly!
    S02aStatus am5RepClose = am5.close(S02aExecMode::FaithfulElfReplay);
    assert(hasQuirk(am5RepClose, "LQ-C1-04") && am5.timerConnected());
    assert(am5.close(S02aExecMode::SafeHardwareWrite).error == 0 && !am5.timerConnected());

    // 4b. ASP2206 (vrmCode == 0x0e @ 0x86) on VrmReadView & VrmReadAm5View with fchsmb == nullptr
    {
        MockVrm v2206(R8VrmFamily::Unknown, 0x86u);
        v2206.setTelemetry(0, 1215.0, 68.0, 82.62, 44.0, 12000.0, 7.2, 86.4);
        v2206.setTelemetry(1, 1185.0, 16.0, 18.96, 39.0, 12000.0, 1.7, 20.4);

        // VrmReadView accepts 0x0e (never misrouted to ADL EC-RAM even if isAdl==true)
        VrmReadView vread0e;
        assert(vread0e.init(0x0e, false).error == 0);
        assert(vread0e.initialized() && vread0e.vrmCode() == 0x0e &&
               !vread0e.usesAdlEcram() && vread0e.timerCount() == 1u);
        assert(vread0e.init(0x0e, true).error == 0 && !vread0e.usesAdlEcram());
        VrmTelemetrySample s0e;
        assert(vread0e.poll(nullptr, &v2206, s0e).error == 0);
        assert(s0e.name == "VCore" && s0e.hasInputMetrics && !s0e.syntheticInput);
        assert(near(s0e.voutMv, 1215.0) && near(s0e.ioutA, 68.0) && near(s0e.poutW, 82.62) &&
               near(s0e.tempC, 44.0) && near(s0e.vinMv, 12000.0) &&
               near(s0e.iinA, 7.2) && near(s0e.pinW, 86.4));

        // setLoopOrPage error and readWord resumeError must fail cleanly and zero output
        v2206.failSetLoopErr = -EIO;
        assert(vread0e.poll(nullptr, &v2206, s0e).error == -EIO && s0e.name.empty() && near(s0e.voutMv, 0.0));
        v2206.failSetLoopErr = 0;
        v2206.resumeErrOnReadWord = -ETIMEDOUT;
        assert(vread0e.poll(nullptr, &v2206, s0e).error == -ETIMEDOUT && s0e.name.empty() && near(s0e.voutMv, 0.0));
        v2206.resumeErrOnReadWord = 0;

        // VrmReadAm5View accepts 0x0e with fchsmb == nullptr (optional VDDIO 0x60 probe skipped)
        MockSmbus emptyEcSmb;
        VrmReadAm5View am5_0e;
        assert(am5_0e.init(0x0e, &emptyEcSmb, nullptr, nullptr).error == 0);
        assert(am5_0e.vmiscModel() == 0u && am5_0e.vddioModel() == 0u && am5_0e.timerConnected());

        // Dual-rail poll: loop 0 = VCore, loop 1 = VSOC, optional vmiscVrm/vddioVrm null
        std::array<VrmTelemetrySample, 4> out0e;
        assert(am5_0e.poll(&v2206, nullptr, nullptr, out0e).error == 0);
        assert(out0e[0].name == "VCore" && near(out0e[0].voutMv, 1215.0) &&
               near(out0e[0].ioutA, 68.0) && near(out0e[0].poutW, 82.62) &&
               near(out0e[0].tempC, 44.0) && near(out0e[0].vinMv, 12000.0) &&
               near(out0e[0].iinA, 7.2) && near(out0e[0].pinW, 86.4));
        assert(out0e[1].name == "VSOC" && near(out0e[1].voutMv, 1185.0) &&
               near(out0e[1].ioutA, 16.0) && near(out0e[1].poutW, 18.96) &&
               near(out0e[1].tempC, 39.0) && near(out0e[1].vinMv, 12000.0) &&
               near(out0e[1].iinA, 1.7) && near(out0e[1].pinW, 20.4));
        assert(out0e[2].name == "VMisc" && near(out0e[2].voutMv, 0.0) &&
               near(out0e[2].ioutA, 0.0) && near(out0e[2].poutW, 0.0) && near(out0e[2].tempC, 0.0));
        assert(out0e[3].name == "VDDIO" && near(out0e[3].voutMv, 0.0) &&
               near(out0e[3].ioutA, 0.0) && near(out0e[3].poutW, 0.0) && near(out0e[3].tempC, 0.0));

        // Loop 1 failure clears all 4 output slots cleanly
        v2206.failReadErr = -EIO;
        v2206.failReadOnLoop = 1;
        assert(am5_0e.poll(&v2206, nullptr, nullptr, out0e).error == -EIO);
        for (std::size_t i = 0; i < 4u; ++i) {
            assert(out0e[i].name.empty() && near(out0e[i].voutMv, 0.0));
        }
        v2206.failReadErr = 0;
        v2206.failReadOnLoop = -1;

        assert(am5_0e.close(S02aExecMode::SafeHardwareWrite).error == 0 && !am5_0e.timerConnected());
        assert(am5_0e.poll(&v2206, nullptr, nullptr, out0e).error == -ENODEV);

        // fchsmb == nullptr still allows EC-SMB2 fallback VDDIO 0xc0 discovery
        assert(am5_0e.init(0x0e, nullptr, nullptr, &ecsmb2).error == 0);
        assert(am5_0e.vmiscModel() == 0u && am5_0e.vddioModel() == 0x0783u && am5_0e.timerConnected());

        // Non-null fchsmb BusError on 0x60 still returns -EIO and refuses init
        MockSmbus fchBusErr;
        fchBusErr.probes[0x60u] = R8BusProbeStatus::BusError;
        VrmReadAm5View am5BusErr;
        assert(am5BusErr.init(0x0e, &emptyEcSmb, &fchBusErr, &ecsmb2).error == -EIO);
        assert(!am5BusErr.timerConnected());
        assert(am5BusErr.poll(&v2206, nullptr, nullptr, out0e).error == -ENODEV);
    }

    // 5. VrmReadFreeView: 4-loop + ratios + TWO isolated instances (fixes LQ-C1-05!)
    std::array<double, 7> halfScale{{1.0, 0.5, 0.5, 1.0, 1.0, 1.0, 1.0}};
    std::array<double, 7> dblScale{{1.0, 2.0, 2.0, 1.0, 1.0, 1.0, 1.0}};
    VrmReadFreeView freeA = VrmReadFreeView::fromRatios4Loop(
        {0x54cu, 0x54cu}, {"VCore", "Rail3"}, {0u, 3u}, {halfScale, dblScale});
    VrmReadFreeView freeB = VrmReadFreeView::fromDefaultRatios({0x54cu}, {"Solo"}, {false});
    assert(freeA.attemptWrite().error == -EPERM);
    assert(freeA.uses4LoopThread() && !freeB.uses4LoopThread());
    assert(freeA.channels().size() == 2u && freeB.channels().size() == 1u);

    MockVrm v4;
    v4.setTelemetry(0, 1300, 100, 130, 50, 12000, 12, 144);
    v4.setTelemetry(3, 900, 25, 22.5, 40, 12000, 2, 24);
    std::vector<VrmTelemetrySample> outA, outB;
    assert(freeA.poll({&v4, &v4}, outA).error == 0);
    assert(freeB.poll({&v4}, outB).error == 0);
    assert(near(outA[0].ioutA, 50.0) && near(outA[1].ioutA, 50.0) && near(outB[0].ioutA, 100.0));

    // 6. VrmReadFreeEcramView bounded close (fixes LQ-C1-06) + ELF-exact BE16 Bank 4 rail audit
    VrmReadFreeEcramView ecramView({0u, 1u}, {"R0", "R1"});
    assert(ecramView.attemptWrite().error == -EPERM);
    std::vector<VrmTelemetrySample> ecramOut;
    assert(ecramView.poll(ec, ecramOut).error == 0 && ecramOut.size() == 2u);
    {
        // Rail-switched EC Bank 4 mock reproducing exact ELF VRM_ECRAM (0x3c50e0..0x3c5251):
        //   EC[4, 0x02] selects rail; 0x17..0x18=Temp, 0x19..0x1a=Iout, 0x1b..0x1c=Vout, 0x1d..0x1e=Pout (all BE16, unscaled).
        //   Verifies both live X870E Bank 4 raw dump bytes (Rail0=200, Rail1=8) and calibrated 1 W/LSB Rail2=75 W
        //   are preserved verbatim without spurious per-rail multipliers.
        struct RailBank4MockEc final : public R8EcTransport {
            std::uint8_t activeRail = 0u;
            std::map<std::uint8_t, std::array<std::uint8_t, 8> > railRegs;
            int readEcRamByte(std::uint8_t bank, std::uint8_t off, std::uint8_t &out) override {
                out = 0u;
                if (bank == 4u && off >= 0x17u && off <= 0x1eu) {
                    const auto it = railRegs.find(activeRail);
                    if (it != railRegs.end()) out = it->second[static_cast<std::size_t>(off - 0x17u)];
                }
                return 0;
            }
            int writeEcRamByte(std::uint8_t bank, std::uint8_t off, std::uint8_t val) override {
                if (bank == 4u && off == 0x02u) activeRail = val;
                return 0;
            }
            int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &) override { return -ENOTSUP; }
            int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return -ENOTSUP; }
            int stopEc() override { return 0; }
            int startEc() override { return 0; }
            int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
            int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }
        };
        RailBank4MockEc railEc;
        // Exact live Bank 4 offsets 0x17..0x1e: Temp(BE16), Iout(BE16), Vout(BE16), Pout(BE16)
        railEc.railRegs[0u] = {{0x00u, 0x1du, 0x00u, 0x26u, 0x04u, 0xe9u, 0x00u, 0xc8u}}; // 29 C, 38 A, 1257 mV, 200 W raw
        railEc.railRegs[1u] = {{0x00u, 0x1eu, 0x00u, 0x0du, 0x04u, 0xe9u, 0x00u, 0x08u}}; // 30 C, 13 A, 1257 mV,   8 W raw
        railEc.railRegs[2u] = {{0x00u, 0x2du, 0x00u, 0x3cu, 0x04u, 0xe2u, 0x00u, 0x4bu}}; // 45 C, 60 A, 1250 mV,  75 W (1 W/LSB)
        VrmReadFreeEcramView railView({0u, 1u, 2u}, {"Rail0", "Rail1", "Rail2"});
        std::vector<VrmTelemetrySample> railOut;
        assert(railView.poll(railEc, railOut).error == 0 && railOut.size() == 3u);
        assert(railOut[0].name == "Rail0" && near(railOut[0].voutMv, 1257.0) && near(railOut[0].ioutA, 38.0) &&
               near(railOut[0].poutW, 200.0) && near(railOut[0].tempC, 29.0) && !railOut[0].hasInputMetrics);
        assert(railOut[1].name == "Rail1" && near(railOut[1].voutMv, 1257.0) && near(railOut[1].ioutA, 13.0) &&
               near(railOut[1].poutW, 8.0) && near(railOut[1].tempC, 30.0) && !railOut[1].hasInputMetrics);
        assert(railOut[2].name == "Rail2" && near(railOut[2].voutMv, 1250.0) && near(railOut[2].ioutA, 60.0) &&
               near(railOut[2].poutW, 75.0) && near(railOut[2].tempC, 45.0) && !railOut[2].hasInputMetrics);

        // R15: ASUS ProArt X870E ASP2206 2-stage EC firmware Bank 4 pout_w modular unwrap:
        //   SafeHardwareWrite + asp2206PoutQuirk=true recovers exact +-0.00 W on all live tuples;
        //   FaithfulElfReplay + asp2206PoutQuirk=true preserves raw BE16 verbatim & records quirk;
        //   asp2206PoutQuirk=false and future-fixed-BIOS (1 W/LSB) preserve raw BE16 untouched.
        auto seedBank4Tuple = [&](std::uint8_t rail, std::uint16_t tempC,
                                  std::uint16_t ioutA, std::uint16_t voutMv, std::uint16_t rawPout) {
            railEc.railRegs[rail] = {{
                static_cast<std::uint8_t>((tempC >> 8) & 0xffu), static_cast<std::uint8_t>(tempC & 0xffu),
                static_cast<std::uint8_t>((ioutA >> 8) & 0xffu), static_cast<std::uint8_t>(ioutA & 0xffu),
                static_cast<std::uint8_t>((voutMv >> 8) & 0xffu), static_cast<std::uint8_t>(voutMv & 0xffu),
                static_cast<std::uint8_t>((rawPout >> 8) & 0xffu), static_cast<std::uint8_t>(rawPout & 0xffu)
            }};
        };
        VrmTelemetrySample sWrap;
        // Live Rail 0 tuples: 52.0 W (raw 208), 210.0 W (raw 72), 212.0 W (raw 80)
        seedBank4Tuple(0u, 30u, 41u, 1257u, 208u);
        S02aStatus stW = pollVrmEcramRail(railEc, 0u, "VCore", sWrap, S02aExecMode::SafeHardwareWrite, true);
        assert(stW.error == 0 && near(sWrap.poutW, 52.0) && hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));
        stW = pollVrmEcramRail(railEc, 0u, "VCore", sWrap, S02aExecMode::SafeHardwareWrite, false);
        assert(stW.error == 0 && near(sWrap.poutW, 208.0) && !hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));

        seedBank4Tuple(0u, 62u, 176u, 1195u, 72u);
        stW = pollVrmEcramRail(railEc, 0u, "VCore", sWrap, S02aExecMode::SafeHardwareWrite, true);
        assert(stW.error == 0 && near(sWrap.poutW, 210.0) && hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));
        stW = pollVrmEcramRail(railEc, 0u, "VCore", sWrap, S02aExecMode::FaithfulElfReplay, true);
        assert(stW.error == 0 && near(sWrap.poutW, 72.0) && hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));
        stW = pollVrmEcramRail(railEc, 0u, "VCore", sWrap, S02aExecMode::SafeHardwareWrite, false);
        assert(stW.error == 0 && near(sWrap.poutW, 72.0) && !hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));

        seedBank4Tuple(0u, 64u, 176u, 1199u, 80u);
        stW = pollVrmEcramRail(railEc, 0u, "VCore", sWrap, S02aExecMode::SafeHardwareWrite, true);
        assert(stW.error == 0 && near(sWrap.poutW, 212.0) && hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));

        // Live Rail 1 tuples: 16.5 W (raw 8), 15.5 W (raw 248), 16.0 W (raw 0!)
        seedBank4Tuple(1u, 30u, 13u, 1257u, 8u);
        stW = pollVrmEcramRail(railEc, 1u, "VSOC", sWrap, S02aExecMode::SafeHardwareWrite, true);
        assert(stW.error == 0 && near(sWrap.poutW, 16.5) && hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));
        stW = pollVrmEcramRail(railEc, 1u, "VSOC", sWrap, S02aExecMode::FaithfulElfReplay, true);
        assert(stW.error == 0 && near(sWrap.poutW, 8.0) && hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));

        seedBank4Tuple(1u, 34u, 12u, 1253u, 248u);
        stW = pollVrmEcramRail(railEc, 1u, "VSOC", sWrap, S02aExecMode::SafeHardwareWrite, true);
        assert(stW.error == 0 && near(sWrap.poutW, 15.5) && hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));
        stW = pollVrmEcramRail(railEc, 1u, "VSOC", sWrap, S02aExecMode::FaithfulElfReplay, true);
        assert(stW.error == 0 && near(sWrap.poutW, 248.0) && hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));
        stW = pollVrmEcramRail(railEc, 1u, "VSOC", sWrap, S02aExecMode::SafeHardwareWrite, false);
        assert(stW.error == 0 && near(sWrap.poutW, 248.0) && !hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));

        seedBank4Tuple(1u, 35u, 12u, 1253u, 0u);
        stW = pollVrmEcramRail(railEc, 1u, "VSOC", sWrap, S02aExecMode::SafeHardwareWrite, true);
        assert(stW.error == 0 && near(sWrap.poutW, 16.0) && hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));
        stW = pollVrmEcramRail(railEc, 1u, "VSOC", sWrap, S02aExecMode::FaithfulElfReplay, true);
        assert(stW.error == 0 && near(sWrap.poutW, 0.0) && hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));

        // VrmReadFreeEcramView::poll propagates mode, asp2206PoutQuirk, and quirksTriggered.
        VrmReadFreeEcramView viewWrap({0u, 1u}, {"VCore", "VSOC"});
        std::vector<VrmTelemetrySample> wrapSamples;
        S02aStatus viewSt = viewWrap.poll(railEc, wrapSamples, S02aExecMode::SafeHardwareWrite, true);
        assert(viewSt.error == 0 && wrapSamples.size() == 2u &&
               near(wrapSamples[0].poutW, 212.0) && near(wrapSamples[1].poutW, 16.0) &&
               hasQuirk(viewSt, "ASP2206-ECRAM-POUT-WRAP"));
        S02aStatus viewRep = viewWrap.poll(railEc, wrapSamples, S02aExecMode::FaithfulElfReplay, true);
        assert(viewRep.error == 0 && wrapSamples.size() == 2u &&
               near(wrapSamples[0].poutW, 80.0) && near(wrapSamples[1].poutW, 0.0) &&
               hasQuirk(viewRep, "ASP2206-ECRAM-POUT-WRAP"));

        // Future-fixed-BIOS guard: true 1 W/LSB values (even multiples of 8) MUST preserve raw BE16!
        seedBank4Tuple(0u, 55u, 200u, 1040u, 208u); // V*I = 208 W, raw = 208 (mult of 8, <= 255)
        stW = pollVrmEcramRail(railEc, 0u, "VCore", sWrap, S02aExecMode::SafeHardwareWrite, true);
        assert(stW.error == 0 && near(sWrap.poutW, 208.0) && !hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));
        seedBank4Tuple(0u, 64u, 176u, 1199u, 212u); // Not a multiple of 8
        stW = pollVrmEcramRail(railEc, 0u, "VCore", sWrap, S02aExecMode::SafeHardwareWrite, true);
        assert(stW.error == 0 && near(sWrap.poutW, 212.0) && !hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));
        seedBank4Tuple(0u, 70u, 250u, 1200u, 300u); // > 255 (high byte non-zero)
        stW = pollVrmEcramRail(railEc, 0u, "VCore", sWrap, S02aExecMode::SafeHardwareWrite, true);
        assert(stW.error == 0 && near(sWrap.poutW, 300.0) && !hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));
        seedBank4Tuple(2u, 35u, 41u, 1257u, 208u);  // Rail 2 (not Rail 0/1)
        stW = pollVrmEcramRail(railEc, 2u, "VDDIO", sWrap, S02aExecMode::SafeHardwareWrite, true);
        assert(stW.error == 0 && near(sWrap.poutW, 208.0) && !hasQuirk(stW, "ASP2206-ECRAM-POUT-WRAP"));

        // R16: ASUS W790 EC Bank 4 8-bit wrap on BOTH iout_a & pout_w with PMBus 0xbe hint:
        //   1. Live Pro WS W790-ACE tuple: 2136 mV / 4 A / 42 W / 51 C + PMBus (258.5 A, 553 W)
        //      -> SafeHardwareWrite recovers 260 A / 554 W + "W790-ECRAM-8BIT-WRAP";
        //      -> FaithfulElfReplay preserves raw BE16 (4 A / 42 W) + "W790-ECRAM-8BIT-WRAP".
        W790EcramWrapHint w790Live;
        w790Live.active = true;
        w790Live.pmbusIoutA = 258.5;
        w790Live.pmbusPoutW = 553.0;
        seedBank4Tuple(0u, 51u, 4u, 2136u, 42u);
        stW = pollVrmEcramRail(railEc, 0u, "Rail0", sWrap, S02aExecMode::SafeHardwareWrite, false, w790Live);
        assert(stW.error == 0 && near(sWrap.voutMv, 2136.0) && near(sWrap.tempC, 51.0) &&
               near(sWrap.ioutA, 260.0) && near(sWrap.poutW, 554.0) &&
               hasQuirk(stW, "W790-ECRAM-8BIT-WRAP"));
        stW = pollVrmEcramRail(railEc, 0u, "Rail0", sWrap, S02aExecMode::FaithfulElfReplay, false, w790Live);
        assert(stW.error == 0 && near(sWrap.ioutA, 4.0) && near(sWrap.poutW, 42.0) &&
               hasQuirk(stW, "W790-ECRAM-8BIT-WRAP"));

        // Live variant: rawIout=3 -> 259 A.
        seedBank4Tuple(0u, 51u, 3u, 2136u, 42u);
        stW = pollVrmEcramRail(railEc, 0u, "Rail0", sWrap, S02aExecMode::SafeHardwareWrite, false, w790Live);
        assert(stW.error == 0 && near(sWrap.ioutA, 259.0) && near(sWrap.poutW, 554.0) &&
               hasQuirk(stW, "W790-ECRAM-8BIT-WRAP"));

        // V = 2.000 V mathematical aliasing disambiguation:
        //   (4 A, 8 W) at real low load (PMBus 4 A / 8 W) stays 4 A / 8 W (no quirk);
        //   (4 A, 8 W) at real high load (PMBus 260 A / 520 W) unwraps to 260 A / 520 W!
        seedBank4Tuple(0u, 45u, 4u, 2000u, 8u);
        W790EcramWrapHint w790AliasLow;
        w790AliasLow.active = true;
        w790AliasLow.pmbusIoutA = 4.0;
        w790AliasLow.pmbusPoutW = 8.0;
        stW = pollVrmEcramRail(railEc, 0u, "Rail0", sWrap, S02aExecMode::SafeHardwareWrite, false, w790AliasLow);
        assert(stW.error == 0 && near(sWrap.ioutA, 4.0) && near(sWrap.poutW, 8.0) &&
               !hasQuirk(stW, "W790-ECRAM-8BIT-WRAP"));
        W790EcramWrapHint w790AliasHigh;
        w790AliasHigh.active = true;
        w790AliasHigh.pmbusIoutA = 260.0;
        w790AliasHigh.pmbusPoutW = 520.0;
        stW = pollVrmEcramRail(railEc, 0u, "Rail0", sWrap, S02aExecMode::SafeHardwareWrite, false, w790AliasHigh);
        assert(stW.error == 0 && near(sWrap.ioutA, 260.0) && near(sWrap.poutW, 520.0) &&
               hasQuirk(stW, "W790-ECRAM-8BIT-WRAP"));

        // Future-BIOS full 16-bit (> 255) bypass, low-load (< 240) bypass, non-rail-0 bypass!
        seedBank4Tuple(0u, 51u, 260u, 2136u, 554u);
        stW = pollVrmEcramRail(railEc, 0u, "Rail0", sWrap, S02aExecMode::SafeHardwareWrite, false, w790Live);
        assert(stW.error == 0 && near(sWrap.ioutA, 260.0) && near(sWrap.poutW, 554.0) &&
               !hasQuirk(stW, "W790-ECRAM-8BIT-WRAP"));

        seedBank4Tuple(0u, 40u, 120u, 1800u, 220u);
        W790EcramWrapHint w790LowLoad;
        w790LowLoad.active = true;
        w790LowLoad.pmbusIoutA = 120.0;
        w790LowLoad.pmbusPoutW = 220.0;
        stW = pollVrmEcramRail(railEc, 0u, "Rail0", sWrap, S02aExecMode::SafeHardwareWrite, false, w790LowLoad);
        assert(stW.error == 0 && near(sWrap.ioutA, 120.0) && near(sWrap.poutW, 220.0) &&
               !hasQuirk(stW, "W790-ECRAM-8BIT-WRAP"));

        seedBank4Tuple(1u, 40u, 4u, 1800u, 42u);
        stW = pollVrmEcramRail(railEc, 1u, "Rail1", sWrap, S02aExecMode::SafeHardwareWrite, false, w790Live);
        assert(stW.error == 0 && near(sWrap.ioutA, 4.0) && near(sWrap.poutW, 42.0) &&
               !hasQuirk(stW, "W790-ECRAM-8BIT-WRAP"));

        // VrmReadFreeEcramView::poll propagates W790EcramWrapHint & quirk cleanly.
        seedBank4Tuple(0u, 51u, 4u, 2136u, 42u);
        seedBank4Tuple(1u, 36u, 1u, 1800u, 2u);
        VrmReadFreeEcramView w790View({0u, 1u}, {"Rail0", "Rail1"});
        S02aStatus w790ViewSt = w790View.poll(
            railEc, wrapSamples, S02aExecMode::SafeHardwareWrite, false, w790Live);
        assert(w790ViewSt.error == 0 && wrapSamples.size() == 2u &&
               near(wrapSamples[0].ioutA, 260.0) && near(wrapSamples[0].poutW, 554.0) &&
               near(wrapSamples[1].ioutA, 1.0) && near(wrapSamples[1].poutW, 2.0) &&
               hasQuirk(w790ViewSt, "W790-ECRAM-8BIT-WRAP"));
    }
    std::atomic<bool> stuck(false);
    MockClock clk2;
    assert(ecramView.closeBounded(stuck, clk2, 4000u, 1000u).error == -ETIMEDOUT);
    assert(clk2.totalDelayedUs == 4000u);

    // 7. VrmZenithView (fixes LQ-C1-07)
    VrmZenithView zen;
    assert(zen.attemptWrite().error == -EPERM);
    MockVrm zCore(R8VrmFamily::Unknown, 0x40u), zSoc(R8VrmFamily::Unknown, 0x44u);
    zCore.setTelemetry(0, 1400, 80, 112, 55, 12000, 10, 120);
    zSoc.setTelemetry(0, 1100, 15, 16.5, 45, 12000, 1.5, 18);
    std::array<VrmTelemetrySample, 2> zenOut;
    assert(zen.poll(zCore, zSoc, zenOut).error == 0);
    assert(zenOut[0].name == "Core" && near(zenOut[0].voutMv, 1400.0));
    assert(zenOut[1].name == "SOC" && near(zenOut[1].voutMv, 1100.0));

    // Fault injection: EC read failure zeroes sample
    ec.failReadErr = -EIO;
    adlSample.voutMv = 9999.0;
    assert(pollAdlVrmEcram(ec, adlSample).error == -EIO && adlSample.voutMv == 0.0);

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 3: Cluster 2 -- asusvrm/vrm1103, v_clamp2, v_clamp3, vlatch (LQ-C2-01..05)
// ---------------------------------------------------------------------------
void testCluster2AsusVrmClampLatch() {
    // 1. vrm1103 protocol & LQ-C2-01 (<245 mV underflow guard)
    MockSmbus smbus;
    assert(Vrm1103::setVoltageMv(smbus, 0x74u, 200, S02aExecMode::SafeHardwareWrite).error == -ERANGE);
    assert(smbus.log.empty()); // ZERO bus writes on out-of-range!

    S02aStatus underReplay = Vrm1103::setVoltageMv(smbus, 0x74u, 200, S02aExecMode::FaithfulElfReplay);
    assert(underReplay.error == 0 && hasQuirk(underReplay, "LQ-C2-01"));

    // <= 1520 mV path
    assert(Vrm1103::setVoltageMv(smbus, 0x74u, 1350, S02aExecMode::SafeHardwareWrite).error == 0);
    assert((smbus.bytes[MockSmbus::k(0x74u, 0x27u)] & 0x08u) != 0u);
    assert((smbus.bytes[MockSmbus::k(0x74u, 0x28u)] & 0x02u) != 0u);
    assert(smbus.bytes[MockSmbus::k(0x74u, 0x15u)] == 221u); // (1350-245)/5
    assert(smbus.bytes[MockSmbus::k(0x74u, 0x07u)] == 0u);
    int readBackMv = 0;
    assert(Vrm1103::readVoltageMv(smbus, 0x74u, readBackMv).error == 0 && readBackMv == 1350);

    // > 1520 mV split path (e.g. 1820 mV -> 0x15=0xff, 0x07=60)
    assert(Vrm1103::setVoltageMv(smbus, 0x76u, 1820, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(smbus.bytes[MockSmbus::k(0x76u, 0x15u)] == 0xffu);
    assert(smbus.bytes[MockSmbus::k(0x76u, 0x07u)] == 60u);
    assert(Vrm1103::readVoltageMv(smbus, 0x76u, readBackMv).error == 0 && readBackMv == 1820);

    assert(Vrm1103::disableOcp(smbus, 0x74u).error == 0);
    assert((smbus.bytes[MockSmbus::k(0x74u, 0x25u)] & 0x3cu) == 0x3cu);

    // 2. asusvrm
    AsusVrmController asus;
    assert(asus.init(0, "ROG ZENITH", true, false, S02aExecMode::SafeHardwareWrite).error == -ENODEV);
    assert(asus.init(1, "ROG Z890 APEX", false, false).error == 0);
    assert(asus.state().vrmCode == 0x78a && !asus.state().zenithControlsVisible);
    assert(asus.init(1, "ROG ZENITH II", true, false).error == 0);
    assert(asus.state().zenithControlsVisible);

    MockEc ec;
    MockVrm vrm;
    assert(asus.writeVcoreMv(&ec, &vrm, 1255.0).error == 0); // AMD vrm1405: (1255-5)/6.25 = 200
    assert(ec.getBe16(0, 0xe9u) == 200u && ec.getByte(0, 0xe8u) == 1u);
    double rdVc = 0.0;
    assert(asus.readVcoreMv(&ec, &vrm, rdVc).error == 0 && near(rdVc, 1255.0));

    S02aStatus emptyLl = asus.applyLoadline(&vrm, "  ");
    assert(emptyLl.error == -EINVAL && emptyLl.dialogText == "Nothing to set!");
    assert(asus.applyLoadline(&vrm, "5").error == 0 && vrm.regs[MockVrm::k(0, VrmReg::kLoadline)] == 5u);
    assert(asus.disableOcp(&vrm).error == 0 && vrm.disableOcpCalls == 1u);
    assert(asus.maxZenithAbcdOcp(smbus).error == 0);
    assert((smbus.bytes[MockSmbus::k(0x76u, 0x25u)] & 0x3cu) == 0x3cu);

    // 3. v_clamp2 (AMD 0x36/0x38/0x3a vs Intel 0x38/0x3a, 6.25 mV/LSB, Dynamic & Visual Delta)
    VClampStaticConfig amdClamp;
    amdClamp.isAmd = true;
    amdClamp.hasVMax = true; amdClamp.vmaxMv = 1375.0; // 220 * 6.25
    amdClamp.hasVMin = true; amdClamp.vminMv = 750.0;  // 120 * 6.25
    amdClamp.hasCoMitigator = true; amdClamp.coMitigatorMv = 125.0; // 20 * 6.25
    amdClamp.enableStatic = true;
    assert(applyVClampStatic(ec, amdClamp, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(ec.getBe16(3, 0x36u) == 220u && ec.getBe16(3, 0x38u) == 120u && ec.getBe16(3, 0x3au) == 20u);
    assert((ec.getByte(0, 0xd6u) & 0x20u) == 0x20u);

    VClampStaticConfig intelClamp;
    intelClamp.isAmd = false;
    intelClamp.hasVMax = true; intelClamp.vmaxMv = 1500.0; // 240 -> 0x38
    intelClamp.hasVMin = true; intelClamp.vminMv = 800.0;  // 128 -> 0x3a
    assert(applyVClampStatic(ec, intelClamp, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(ec.getBe16(3, 0x38u) == 240u && ec.getBe16(3, 0x3au) == 128u);

    // BUG-05 ELF parity: v_clamp2 has NO EC[1, base - 0x77] enable reg!
    // On AMD base = 0x12, (0x12 - 0x77) wraps to 0x9B (ringdos::sleepThreads) -> MUST stay intact!
    ec.setByte(1, 0x9bu, 0xaau);
    VClampDynamicConfig dynCfg;
    dynCfg.bank1Base = 0x12u; // sel = 0x92; 0x9b is ringdos::sleepThreads (MUST NOT be touched)
    dynCfg.ceilLowMv = 1250.0; dynCfg.ceilHighMv = 1500.0; dynCfg.ceilColdC = 40u; dynCfg.ceilHotC = 80u;
    dynCfg.floorLowMv = 750.0; dynCfg.floorHighMv = 900.0; dynCfg.floorColdC = 40u; dynCfg.floorHotC = 80u;
    dynCfg.enableDynamic = true;
    assert(applyVClampDynamic(ec, dynCfg, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(ec.getByte(1, 0x9bu) == 0xaau);
    VClampDynamicConfig dynRd2;
    assert(readVClampDynamic(ec, false, 0x12u, dynRd2).error == 0 && dynRd2.enableDynamic);
    assert(near(interpolateVClampMv(60.0, 40u, 80u, 1250.0, 1500.0), 1375.0));

    // D04-03: v_clamp2 AMD Dynamic Apply optional CO Mitigator (EC[3, 0x3A..0x3B]) written BEFORE Bank-1!
    ec.writeLog.clear();
    ec.setBe16(3, 0x3au, 0u);
    dynCfg.enableDynamic = true;
    dynCfg.writeCoMitigator = true;
    dynCfg.coMitigatorMv = 125.0; // 20 * 6.25
    assert(applyVClampDynamic(ec, dynCfg, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(ec.getBe16(3, 0x3au) == 20u);
    assert(ec.writeLog.size() >= 3u && ec.writeLog[0].bank == 3u && ec.writeLog[0].offset == 0x3au &&
           ec.writeLog[1].bank == 3u && ec.writeLog[1].offset == 0x3bu && ec.writeLog[2].bank == 1u);
    dynCfg.writeCoMitigator = false;

    // v_clamp2 disable_dynamic zeroes all 12 temp/volt bytes across sel=0/1 without touching EC[1,0x9B]
    ec.writeLog.clear();
    dynCfg.enableDynamic = false;
    assert(applyVClampDynamic(ec, dynCfg, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(ec.getByte(1, 0x9bu) == 0xaau);
    unsigned vc2ZeroWrites = 0;
    for (const auto &w : ec.writeLog) {
        assert(!(w.bank == 1u && w.offset == 0x9bu));
        if (w.bank == 1u && w.offset >= 0x93u && w.offset <= 0x98u && w.value == 0u) ++vc2ZeroWrites;
    }
    assert(vc2ZeroWrites == 12u);
    assert(readVClampDynamic(ec, false, 0x12u, dynRd2).error == 0 && !dynRd2.enableDynamic);

    VClampDynamicConfig zeroDelta = dynCfg;
    zeroDelta.ceilHotC = zeroDelta.ceilColdC;
    zeroDelta.floorHotC = zeroDelta.floorColdC;
    S02aStatus deltaErr = checkVClamp2VisualDelta(zeroDelta);
    assert(deltaErr.error == -EINVAL && deltaErr.dialogText == "No Temp Delta!");

    // Intel MSR temp & AMD TSI0 temp
    MockSioBus sioBus;
    sioBus.msrs[0x1a2u] = (100ULL << 16); // TjMax = 100
    sioBus.msrs[0x19cu] = (32ULL << 16);  // Digital readout = 32 -> 68 C
    int pkgT = 0;
    assert(readIntelPkgTempC(sioBus, 0u, pkgT).error == 0 && pkgT == 68);
    sioBus.hwmRegs[MockSioBus::hk(4u, 0x09u)] = 57u;
    int tsiT = 0;
    assert(readAmdTsi0TempC(sioBus, 0x0295u, tsiT, S02aExecMode::SafeHardwareWrite).error == 0 && tsiT == 57);

    // 4. v_clamp3 (ARL 0.25 mV/LSB, LQ-C2-02 polling & LQ-C2-03 lineEdit_2 + no fallthrough)
    assert(vClamp3HiddenWidgets().size() == 9u);
    S02aStatus pollRep;
    assert(vClamp3PollingActive(S02aExecMode::SafeHardwareWrite));
    assert(!vClamp3PollingActive(S02aExecMode::FaithfulElfReplay, &pollRep) && hasQuirk(pollRep, "LQ-C2-02"));

    // All empty: Safe returns -EINVAL + "Nothing to Write!"; Replay falls through to "Applied!"
    S02aStatus vc3EmptySafe = applyVClamp3StaticEdits(ec, "", "", "", S02aExecMode::SafeHardwareWrite);
    assert(vc3EmptySafe.error == -EINVAL && vc3EmptySafe.dialogText == "Nothing to Write!");
    S02aStatus vc3EmptyRep = applyVClamp3StaticEdits(ec, "", "", "", S02aExecMode::FaithfulElfReplay);
    assert(vc3EmptyRep.error == 0 && vc3EmptyRep.dialogText == "Applied!" && hasQuirk(vc3EmptyRep, "LQ-C2-03"));

    // VMax-only (lineEdit_2="1425.25", lineEdit=""): Safe disables dynamic (clears EC[1,0x89] b0)
    // and writes 5701 to EC[1,0x87..0x88] with sel=0!
    ec.setByte(1, 0x89u, 0x03u);
    ec.setBe16(1, 0x87u, 0u);
    S02aStatus vc3VmaxSafe = applyVClamp3StaticEdits(ec, "", "1425.25", "", S02aExecMode::SafeHardwareWrite);
    assert(vc3VmaxSafe.error == 0 && ec.getByte(1, 0x80u) == 0u && ec.getBe16(1, 0x87u) == 5701u);
    assert(ec.getByte(1, 0x89u) == 0x02u); // BUG-05: v_clamp3 static apply calls disable_dynamic() first!
    // Replay misses lineEdit_2 because it checked lineEdit twice!
    ec.setBe16(1, 0x87u, 0u);
    S02aStatus vc3VmaxRep = applyVClamp3StaticEdits(ec, "", "1425.25", "", S02aExecMode::FaithfulElfReplay);
    assert(hasQuirk(vc3VmaxRep, "LQ-C2-03") && ec.getBe16(1, 0x87u) == 0u);

    // 5. vlatch (LQ-C2-04 underflow clamp & LQ-C2-05 stop on close)
    assert(setVLatchRunning(ec, true).error == 0);
    assert(ec.getByte(1, 0x64u) == 1u && ec.getBe16(1, 0x65u) == 0u && ec.getBe16(1, 0x67u) == 0u);
    ec.setBe16(1, 0x65u, 100u); // vmax = 625 mV
    ec.setBe16(1, 0x67u, 200u); // vmin = 1250 mV (transient vmax < vmin!)
    double vmin = 0.0, vmax = 0.0;
    std::uint32_t pk = 999u;
    assert(readVLatch(ec, S02aExecMode::SafeHardwareWrite, vmin, vmax, pk).error == 0);
    assert(pk == 0u); // Clamped in Safe mode!
    S02aStatus vlRep = readVLatch(ec, S02aExecMode::FaithfulElfReplay, vmin, vmax, pk);
    assert(hasQuirk(vlRep, "LQ-C2-04") && pk > 4000000000u); // u32 wrap in Replay!

    S02aStatus vlCloseRep = closeVLatch(ec, S02aExecMode::FaithfulElfReplay);
    assert(hasQuirk(vlCloseRep, "LQ-C2-05") && ec.getByte(1, 0x64u) == 1u);
    assert(closeVLatch(ec, S02aExecMode::SafeHardwareWrite).error == 0 && ec.getByte(1, 0x64u) == 0u);
    // D04-05: vlatch::update display formatting (Safe with " mv" vs FaithfulElfReplay truncated int)
    const auto vlSafeDisp = formatVLatchDisplay(1250.25, 1356.75, 106u, S02aExecMode::SafeHardwareWrite);
    assert(vlSafeDisp[0] == "1250.25 mv" && vlSafeDisp[1] == "1356.75 mv" && vlSafeDisp[2] == "106 mv");
    const auto vlRepDisp = formatVLatchDisplay(1250.25, 1356.75, 106u, S02aExecMode::FaithfulElfReplay);
    assert(vlRepDisp[0] == "1250" && vlRepDisp[1] == "1356" && vlRepDisp[2] == "106");

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 4: Cluster 3 -- DOS, Heavy DOS, Ring DOS, Dynamic EDC (LQ-C3-01)
// ---------------------------------------------------------------------------
void testCluster3DosEdc() {
    MockEc ec;
    MockVrm vrm;

    // 1. dos
    DosConfig dc;
    dc.currentA = 75u; dc.tempC = 82u; dc.hyst = 5u;
    assert(applyDos(ec, dc).error == 0);
    assert(ec.getByte(1, 0x80u) == 75u && ec.getByte(1, 0x83u) == 82u &&
           ec.getByte(1, 0x81u) == 5u && ec.getByte(1, 0x82u) == 1u);
    DosConfig dcRd;
    assert(readDos(ec, dcRd).error == 0 && dcRd.currentA == 75u && dcRd.tempC == 82u && dcRd.hyst == 5u);

    // 2. heavy_dos (must pre-clear EC[2,0x4a]=0, EC[1,0x7f]=0, EC[1,0x80]=0 first)
    ec.writeLog.clear();
    HeavyDosConfig hdc;
    hdc.currentA = 320u; hdc.tempC = 88u; hdc.hyst = 4u; hdc.dynCo = true; hdc.hasPeak = true; hdc.peakA = 450u;
    assert(applyHeavyDos(ec, &vrm, hdc).error == 0);
    assert(ec.writeLog.size() >= 3u);
    assert(ec.writeLog[0].bank == 2u && ec.writeLog[0].offset == 0x4au && ec.writeLog[0].value == 0u);
    assert(ec.writeLog[1].bank == 1u && ec.writeLog[1].offset == 0x7fu && ec.writeLog[1].value == 0u);
    assert(ec.writeLog[2].bank == 1u && ec.writeLog[2].offset == 0x80u && ec.writeLog[2].value == 0u);
    assert(ec.getBe16(1, 0x7fu) == 320u && ec.getByte(1, 0x82u) == 0u && (ec.getByte(1, 0x87u) & 1u) == 1u);
    assert(vrm.regs[MockVrm::k(0, VrmReg::kOcpWarn)] == 450u);

    // 3. ringdos ("default" sentinels + topology sleep count)
    assert(computeRingDosDefaultSleepThreads(16u, 16u, true) == 32u);
    assert(computeRingDosDefaultSleepThreads(16u, 16u, false) == 24u);
    ec.setByte(1, 0x98u, 0x77u); // Sentinel untouched when current == "default"
    RingDosEdits rEd;
    rEd.currentText = "default";
    rEd.lowRatioText = "default";
    rEd.highRatioText = "default";
    rEd.sleepThreadsText = "0";
    rEd.lowMvText = "default";
    rEd.highMvText = "default";
    RingDosConfig rCfg;
    assert(parseRingDosEdits(rEd, 16u, 16u, false, rCfg).error == 0);
    assert(!rCfg.hasCurrent && rCfg.lowRatio == 42u && rCfg.highRatio == 47u &&
           rCfg.sleepThreads == 24u && rCfg.lowMv == 0u && rCfg.highMv == 0u);
    assert(applyRingDos(ec, rCfg).error == 0);
    assert(ec.getByte(1, 0x98u) == 0x77u); // Skipped write to 0x98!
    assert(ec.getByte(1, 0x99u) == 42u && ec.getByte(1, 0x9au) == 47u && ec.getByte(1, 0x9bu) == 24u);

    // 4. dyn_edc (65000 sentinel, Action 0x0a +/- 224 signed offset, LQ-C3-01 close)
    DynEdcSlotConfig edc;
    edc.algoIdx = 1u; edc.enable = true; edc.cond = 1u; edc.action = DynEdcSlotConfig::kActionCcdPriority;
    edc.t1 = 70u; edc.t2 = DynEdcSlotConfig::kUnusedThreshold;
    edc.v1 = -30; edc.v2 = 0; edc.v3 = 45;
    assert(applyDynEdcSlot(ec, edc).error == 0);
    assert(ec.getByte(1, 0xc3u) == 1u && ec.getBe16(1, 0xc8u) == 65000u);
    assert(ec.getBe16(1, 0xd0u) == 194u); // -30 + 224
    assert(ec.getBe16(1, 0xd2u) == 224u); // 0 + 224
    assert(ec.getBe16(1, 0xd4u) == 269u); // 45 + 224

    ec.setByte(1, 0xc5u, 2u);
    DynEdcSlotConfig edcRd;
    std::string lvlLabel;
    assert(readDynEdcSlot(ec, 1u, edcRd, &lvlLabel).error == 0);
    assert(edcRd.v1 == -30 && edcRd.v2 == 0 && edcRd.v3 == 45 && lvlLabel == "Current Level: 2");
    assert(readDynEdcSlot(ec, 3u, edcRd).error == -EINVAL); // slot > 2 rejected

    bool timerRunning = true;
    S02aStatus edcRep = closeDynEdc(timerRunning, S02aExecMode::FaithfulElfReplay);
    assert(hasQuirk(edcRep, "LQ-C3-01") && timerRunning);
    assert(closeDynEdc(timerRunning, S02aExecMode::SafeHardwareWrite).error == 0 && !timerRunning);

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 5: Cluster 4 -- Fan Control, SIO, ASUS_FAN_CTL, 7x24 CSV (LQ-C4-01..04)
// ---------------------------------------------------------------------------
void testCluster4FanControl() {
    MockSioBus bus;
    std::uint16_t hwmPort = 0;
    bool supported = false;
    assert(probeNuvotonSioVendor(bus, hwmPort, supported, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(hwmPort == 0x0295u && supported);
    // LQ-C4-01 FIXED: SIO Extended Function Mode MUST be closed (exit_ef 0xaa) after Rd_data!
    assert(!bus.efUnlocked && bus.efEnterCount == bus.efExitCount);
    // BUG-02 ELF parity (SIO::SIO): AMD FCH (1022:14D8) writes 0x03 to port 0x022D followed by
    // LDN 0x0B CR 0x30 = 0x03 (NOT bare 0x2F clobbering CR 0x28!).
    {
        std::size_t idx022d = bus.ioWriteLog.size();
        std::size_t idxCr30 = bus.ioWriteLog.size();
        for (std::size_t i = 0; i < bus.ioWriteLog.size(); ++i) {
            if (bus.ioWriteLog[i].first == 0x022du && bus.ioWriteLog[i].second == 0x03u) {
                idx022d = i;
            }
            if (bus.ioWriteLog[i].first == 0x2eu && bus.ioWriteLog[i].second == 0x30u &&
                i + 1 < bus.ioWriteLog.size() &&
                bus.ioWriteLog[i + 1].first == 0x2fu && bus.ioWriteLog[i + 1].second == 0x03u) {
                idxCr30 = i;
            }
        }
        assert(idx022d < bus.ioWriteLog.size());
        assert(idxCr30 < bus.ioWriteLog.size());
        assert(idx022d < idxCr30);
        assert(bus.sioCr[0x28u] == 0x00u); // Bit 4 cleared by enter_ef, NOT overwritten with 0x03!
        assert(bus.sioCr[0x30u] == 0x03u);
    }

    // Contrast FaithfulElfReplay: SIO::Rd_data leaks Extended Function Mode open!
    std::uint8_t dummy = 0;
    S02aStatus sioRep = sioReadData(bus, hwmPort, 0u, 0x4fu, dummy, S02aExecMode::FaithfulElfReplay);
    assert(sioRep.error == 0 && hasQuirk(sioRep, "LQ-C4-01") && bus.efUnlocked);
    assert(bus.efEnterCount == bus.efExitCount + 1);
    // Re-close cleanly
    bus.ioWrite(0x2eu, 1, 0xaau);
    assert(!bus.efUnlocked);

    // Non-Nuvoton vendor ID rejected
    bus.hwmRegs[MockSioBus::hk(0u, 0x4fu)] = 0xffu;
    assert(probeNuvotonSioVendor(bus, hwmPort, supported, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(!supported);
    bus.hwmRegs[MockSioBus::hk(0u, 0x4fu)] = 0xa3u;

    // LQ-C4-02 FIXED: set_fan_mode writes (bank, 0x02), NOT (bank, 0x1f)!
    bus.hwmRegs[MockSioBus::hk(0x02u, 0x02u)] = 0x05u; // CPUFANOUT (ch 1, bank 0x02)
    bus.hwmRegs[MockSioBus::hk(0x02u, 0x1fu)] = 0x00u;
    assert(setFanMode(bus, hwmPort, 1u, 4u, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(bus.hwmRegs[MockSioBus::hk(0x02u, 0x02u)] == 0x45u);
    assert(bus.hwmRegs[MockSioBus::hk(0x02u, 0x1fu)] == 0x00u); // 0x1f untouched!

    // Replay reproduces legacy LQ-C4-02 corruption of (bank, 0x1f)!
    bus.hwmRegs[MockSioBus::hk(0x02u, 0x02u)] = 0x05u;
    bus.hwmRegs[MockSioBus::hk(0x02u, 0x1fu)] = 0x00u;
    S02aStatus modeRep = setFanMode(bus, hwmPort, 1u, 4u, S02aExecMode::FaithfulElfReplay);
    assert(hasQuirk(modeRep, "LQ-C4-02") && bus.hwmRegs[MockSioBus::hk(0x02u, 0x1fu)] == 0x45u);
    assert(bus.hwmRegs[MockSioBus::hk(0x02u, 0x02u)] == 0x05u);

    // LQ-C4-03 FIXED: set_temperature_comparator(false) clears bit 0 via & 0xfe!
    bus.hwmRegs[MockSioBus::hk(0x02u, 0x1fu)] = 0x01u;
    assert(setTemperatureComparator(bus, hwmPort, 1u, false, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(bus.hwmRegs[MockSioBus::hk(0x02u, 0x1fu)] == 0x00u);
    // Replay reproduces sticky-1!
    bus.hwmRegs[MockSioBus::hk(0x02u, 0x1fu)] = 0x01u;
    S02aStatus cmpRep = setTemperatureComparator(bus, hwmPort, 1u, false, S02aExecMode::FaithfulElfReplay);
    assert(hasQuirk(cmpRep, "LQ-C4-03") && bus.hwmRegs[MockSioBus::hk(0x02u, 0x1fu)] == 0x01u);

    // BUG-01 ELF parity (ASUS_FAN_CTL): verify Ch6 telemetry uses Bank 0 0x29 (live duty),
    // Bank 4 0xCE..0xCF (RPM), and Bank 4 0xA0 (+ dummy read 0x9E) for sourceTempC!
    assert(fanChannelTable()[6].bank == 0x0bu && fanChannelTable()[6].rpmHiReg == 0xceu);
    bus.hwmRegs[MockSioBus::hk(0x00u, 0x29u)] = 128u;
    bus.hwmRegs[MockSioBus::hk(4u, 0xceu)] = 0x09u;
    bus.hwmRegs[MockSioBus::hk(4u, 0xcfu)] = 0xc4u; // 2500 RPM
    bus.hwmRegs[MockSioBus::hk(4u, 0xa0u)] = 44u;
    bus.hwmReadLog.clear();
    FanControlSession session;
    session.setActiveChannel(6u);
    assert(session.pollStep(bus, hwmPort).error == 0);
    assert(session.telemetry().rpm == 2500u && session.telemetry().sourceTempC == 44);
    assert(near(session.telemetry().dutyPercent, (128.0 / 255.0) * 100.0));
    {
        bool sawCh6TempA0 = false;
        bool sawCh6Dummy9E = false;
        for (const auto &r : bus.hwmReadLog) {
            if (r.first == 4u && r.second == 0xa0u) sawCh6TempA0 = true;
            if (r.first == 4u && r.second == 0x9eu) sawCh6Dummy9E = true;
        }
        assert(sawCh6TempA0 && sawCh6Dummy9E);
    }
    session.requestClose();
    assert(session.pollStep(bus, hwmPort).error == -ECANCELED); // Cooperative cancel (LQ-C4-04)

    // BUG-01 ELF parity: verify Ch0..5 live duty Bank 0 {0x01,0x03,0x11,0x13,0x15,0x17}
    // and live sourceTempC Bank 0 {0x73,0x75,0x77,0x79,0x7B,0x7D}.
    static const std::uint8_t kCh05Duty[6] = {0x01u, 0x03u, 0x11u, 0x13u, 0x15u, 0x17u};
    static const std::uint8_t kCh05Temp[6] = {0x73u, 0x75u, 0x77u, 0x79u, 0x7bu, 0x7du};
    for (std::uint8_t ch = 0; ch < 6u; ++ch) {
        bus.hwmRegs[MockSioBus::hk(0x00u, kCh05Duty[ch])] = static_cast<std::uint8_t>(51u + ch * 10u);
        bus.hwmRegs[MockSioBus::hk(0x00u, kCh05Temp[ch])] = static_cast<std::uint8_t>(30u + ch * 5u);
        FanLiveTelemetry tel;
        assert(readFanTelemetry(bus, hwmPort, ch, tel).error == 0);
        assert(tel.sourceTempC == static_cast<int>(30u + ch * 5u));
        assert(near(tel.dutyPercent, (static_cast<double>(51u + ch * 10u) / 255.0) * 100.0));
    }

    // BUG-01 ELF parity: verify ALL 13 ASUS_FAN_CTL channel config registers/bitfields & RMW masks!
    {
        const std::uint8_t b = fanChannelTable()[0].bank; // Bank 0x01
        bus.hwmRegs[MockSioBus::hk(b, 0x00u)] = 0xa0u; // upper [7:5] must survive tempSrc[0] RMW
        bus.hwmRegs[MockSioBus::hk(b, 0x1du)] = 0xc0u; // upper [7:5] must survive tempSrc[1] RMW
        bus.hwmRegs[MockSioBus::hk(b, 0x1eu)] = 0xe0u; // upper [7:5] must survive tempSrc[2] RMW
        bus.hwmRegs[MockSioBus::hk(b, 0x02u)] = 0x08u; // bit 3 must survive mode + tempTol RMW
        bus.hwmRegs[MockSioBus::hk(b, 0x38u)] = 0xf8u; // upper [7:3] must survive critTol RMW
        bus.hwmRegs[MockSioBus::hk(b, 0x36u)] = 0xfeu; // upper [7:1] must survive critDutyEnable RMW

        FanChannelSettings f;
        f.mode = 4u;
        f.manualDuty = 180u;
        f.tempSrc[0] = 0x07u;
        f.tempSrc[1] = 0x0bu;
        f.tempSrc[2] = 0x0du;
        f.tempCompEnable = true;
        f.pwm[0] = 60u; f.pwm[1] = 120u; f.pwm[2] = 180u; f.pwm[3] = 240u;
        f.temp[0] = 35u; f.temp[1] = 50u; f.temp[2] = 65u; f.temp[3] = 80u;
        f.tempTol = 5u;
        f.critTol = 2u;
        f.critTemp = 85u;
        f.stepUpTime = 0x12u;
        f.stepUpVal = 0x09u;
        f.stepDownTime = 0x34u;
        f.stepDownVal = 0x03u;
        f.critDutyEnable = true;
        f.critDuty = 0xccu;
        f.smartFan4Enable = true;

        // D04-02: mode != 0 MUST NOT write manual duty reg 0x09; critDuty 0x37 MUST precede critDutyEnable 0x36!
        bus.hwmRegs[MockSioBus::hk(b, 0x09u)] = 0x55u; // sentinel must stay untouched when mode == 4!
        bus.hwmWriteLog.clear();
        assert(applyFanChannel(bus, hwmPort, 0u, f, S02aExecMode::SafeHardwareWrite).error == 0);
        assert(bus.hwmRegs[MockSioBus::hk(b, 0x09u)] == 0x55u); // 0x09 NOT written when mode != 0!
        {
            std::size_t idx37 = bus.hwmWriteLog.size();
            std::size_t idx36 = bus.hwmWriteLog.size();
            for (std::size_t wi = 0; wi < bus.hwmWriteLog.size(); ++wi) {
                if (bus.hwmWriteLog[wi].first == b && bus.hwmWriteLog[wi].second == 0x37u) idx37 = wi;
                if (bus.hwmWriteLog[wi].first == b && bus.hwmWriteLog[wi].second == 0x36u) idx36 = wi;
            }
            assert(idx37 < bus.hwmWriteLog.size() && idx36 < bus.hwmWriteLog.size() && idx37 < idx36);
        }
        assert(bus.hwmRegs[MockSioBus::hk(b, 0x00u)] == 0xa7u);
        assert(bus.hwmRegs[MockSioBus::hk(b, 0x1du)] == 0xcbu);
        assert(bus.hwmRegs[MockSioBus::hk(b, 0x1eu)] == 0xedu);
        assert(bus.hwmRegs[MockSioBus::hk(b, 0x35u)] == 85u);
        assert(bus.hwmRegs[MockSioBus::hk(b, 0x38u)] == 0xfau);
        assert(bus.hwmRegs[MockSioBus::hk(b, 0x02u)] == 0x4du); // mode=4 [7:4], b3=1, tempTol=5 [2:0]
        assert(bus.hwmRegs[MockSioBus::hk(b, 0x03u)] == 0x12u);
        assert(bus.hwmRegs[MockSioBus::hk(b, 0x04u)] == 0x34u);
        assert(bus.hwmRegs[MockSioBus::hk(b, 0x66u)] == 0x93u); // stepUpVal=9 [7:4], stepDownVal=3 [3:0]
        assert(bus.hwmRegs[MockSioBus::hk(b, 0x36u)] == 0xffu); // critDutyEnable b0=1, [7:1] intact
        assert(bus.hwmRegs[MockSioBus::hk(b, 0x37u)] == 0xccu);

        // D04-02: mode == 4 with stale smartFan4Enable == false MUST NOT clobber reg 0x02[7:4] to 0!
        f.smartFan4Enable = false;
        assert(applyFanChannel(bus, hwmPort, 0u, f, S02aExecMode::SafeHardwareWrite).error == 0);
        assert((bus.hwmRegs[MockSioBus::hk(b, 0x02u)] >> 4) == 4u);

        FanChannelSettings fRd;
        assert(readFanChannel(bus, hwmPort, 0u, fRd, S02aExecMode::SafeHardwareWrite).error == 0);
        assert(fRd.mode == 4u && fRd.manualDuty == 0x55u);
        assert(fRd.tempSrc[0] == 7u && fRd.tempSrc[1] == 11u && fRd.tempSrc[2] == 13u);
        assert(fRd.tempCompEnable && fRd.tempTol == 5u && fRd.critTol == 2u && fRd.critTemp == 85u);
        assert(fRd.stepUpTime == 0x12u && fRd.stepDownTime == 0x34u);
        assert(fRd.stepUpVal == 9u && fRd.stepDownVal == 3u);
        assert(fRd.critDutyEnable && fRd.critDuty == 0xccu && fRd.smartFan4Enable);

        // D04-02: mode == 0 MUST write manual duty reg 0x09!
        f.mode = 0u;
        f.manualDuty = 180u;
        f.smartFan4Enable = false;
        assert(applyFanChannel(bus, hwmPort, 0u, f, S02aExecMode::SafeHardwareWrite).error == 0);
        assert(bus.hwmRegs[MockSioBus::hk(b, 0x09u)] == 180u);
        assert((bus.hwmRegs[MockSioBus::hk(b, 0x02u)] >> 4) == 0u);

        // D04-04: step-time inversion helpers (0x00=100% fastest, 0xFF=0% slowest)
        assert(fanStepTimeInvert(0x00u) == 0xffu && fanStepTimeInvert(0xffu) == 0x00u);
        assert(fanStepSpeedPercent(0x00u) == 100 && fanStepSpeedPercent(0xffu) == 0);
        assert(fanStepSpeedPercent(0x80u) == 49);
    }

    // 7x24 .fan CSV round-trip + malformed rejections + curve sort & 125 C clamp
    FanChannelSettings prof[7];
    for (std::size_t i = 0; i < 7; ++i) {
        prof[i].mode = 4u;
        prof[i].manualDuty = static_cast<std::uint8_t>(100u + i * 10u);
        prof[i].tempSrc[0] = 1u; prof[i].tempSrc[1] = 2u; prof[i].tempSrc[2] = 3u;
        prof[i].tempCompEnable = (i % 2u == 0u);
        prof[i].pwm[0] = 64u; prof[i].pwm[1] = 128u; prof[i].pwm[2] = 192u; prof[i].pwm[3] = 255u;
        prof[i].temp[0] = 60u; prof[i].temp[1] = 30u; prof[i].temp[2] = 135u; prof[i].temp[3] = 75u; // unsorted + >125!
        prof[i].tempTol = 2u; prof[i].critTol = 1u; prof[i].critTemp = 80u;
        prof[i].stepUpTime = 10u; prof[i].stepUpVal = 3u; prof[i].stepDownTime = 20u; prof[i].stepDownVal = 4u;
        prof[i].critDuty = 230u; prof[i].critDutyEnable = true; prof[i].smartFan4Enable = true;
    }
    const std::string csv = serializeFanProfileCsv(prof);
    FanChannelSettings parsed[7];
    assert(parseFanProfileCsv(csv, parsed).error == 0);
    assert(parsed[0].temp[2] == 125u); // clamped <= 125 C
    assert(parsed[6].manualDuty == 160u && parsed[6].critDuty == 230u && parsed[6].smartFan4Enable);

    auto curve = buildFanCurvePoints(parsed[0]);
    assert(curve.size() == 5u);
    assert(curve[0].tempC == 30u && curve[1].tempC == 60u && curve[2].tempC == 75u && curve[3].tempC == 125u);
    assert(curve[3].dutyPercent == fanSliderPercent(230, 255)); // clamped to critDuty above 80 C!

    // Apply entire 7x24 CSV to SIO in Safe mode and verify readback on channel 2 (mode 4 preserves 0x09!)
    bus.hwmRegs[MockSioBus::hk(fanChannelTable()[2].bank, 0x09u)] = 0x77u;
    FanChannelSettings applied[7];
    assert(applyFanProfileCsv(bus, hwmPort, csv, applied, S02aExecMode::SafeHardwareWrite).error == 0);
    FanChannelSettings rdCh2;
    assert(readFanChannel(bus, hwmPort, 2u, rdCh2, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(rdCh2.mode == 4u && rdCh2.manualDuty == 0x77u && rdCh2.tempCompEnable && rdCh2.critDuty == 230u);

    // Negative .fan CSV checks: 6 rows and 23 columns must return -EINVAL + "Profile Error"
    const std::string bad6Rows = csv.substr(0, csv.find_last_of('\n', csv.size() - 2) + 1);
    S02aStatus bad6 = parseFanProfileCsv(bad6Rows, parsed);
    assert(bad6.error == -EINVAL && bad6.dialogText == "Profile Error");
    const std::string bad23Cols = "0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,\n";
    S02aStatus bad23 = parseFanProfileCsv(bad23Cols + bad23Cols + bad23Cols + bad23Cols + bad23Cols + bad23Cols + bad23Cols, parsed);
    assert(bad23.error == -EINVAL && bad23.dialogText == "Profile Error");

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 6: Cluster 5 -- adl_mb/vrm2940, arl_mb, nvl_mb (New ELF!), nvl_mb2,
//                     nvl_tuners, nvl_vrm_module (LQ-C5-01..06)
// ---------------------------------------------------------------------------
void testCluster5IntelMb() {
    // 1. vrm2940 5 mV (245..1520 mV) vs 10 mV (190..2740 mV) + LL LUT + OCP1 (BUG-07 ELF parity!)
    MockSmbus smbus;
    smbus.words[MockSmbus::k(0x44u, 0xe4u)] = 0x0020u; // bit 5 = 1 -> 5 mV step (max 1520 mV)
    assert(Vrm2940::writeVcoreMv(smbus, 0x44u, 1800).error == -ERANGE); // Guard catches 8-bit VID wrap!
    assert(Vrm2940::writeVcoreMv(smbus, 0x44u, 1400).error == 0);
    // BUG-07: manual-enable bit 0 is set on reg 0xE4 (NOT 0xE2!).
    assert((smbus.words[MockSmbus::k(0x44u, 0xe4u)] & 0x0021u) == 0x0021u);
    assert(smbus.words.count(MockSmbus::k(0x44u, 0xe2u)) == 0u);
    int v2940 = 0;
    assert(Vrm2940::readVcoreMv(smbus, 0x44u, v2940).error == 0 && v2940 == 1400);

    smbus.words[MockSmbus::k(0x44u, 0xe4u)] = 0x0000u; // bit 5 = 0 -> 10 mV step (max 2740 mV)
    assert(Vrm2940::writeVcoreMv(smbus, 0x44u, 1800).error == 0);
    assert((smbus.words[MockSmbus::k(0x44u, 0xe4u)] & 0x0001u) == 0x0001u);
    assert(Vrm2940::readVcoreMv(smbus, 0x44u, v2940).error == 0 && v2940 == 1800);
    assert(Vrm2940::writeVcoreMv(smbus, 0x44u, 50).error == -ERANGE);

    for (int lvl = 1; lvl <= 8; ++lvl) {
        assert(Vrm2940::setLoadline(smbus, 0x44u, lvl).error == 0);
        int rdLvl = 0;
        assert(Vrm2940::readLoadline(smbus, 0x44u, rdLvl).error == 0 && rdLvl == lvl);
    }
    // BUG-07: readLoadline compares full low byte (w1b & 0xFF): 0x15 -> 1, 0x05 -> 6!
    {
        int rdLl = 0;
        smbus.words[MockSmbus::k(0x44u, 0x1bu)] = 0x0015u;
        assert(Vrm2940::readLoadline(smbus, 0x44u, rdLl).error == 0 && rdLl == 1);
        smbus.words[MockSmbus::k(0x44u, 0x1bu)] = 0x0005u;
        assert(Vrm2940::readLoadline(smbus, 0x44u, rdLl).error == 0 && rdLl == 6);
    }
    assert(Vrm2940::writeOcp1(smbus, 0x44u, 95).error == 0);
    int rdOcp = 0;
    assert(Vrm2940::readOcp1(smbus, 0x44u, rdOcp).error == 0 && rdOcp == 95);

    // 2. adl_mb (MAXIMUS vs PRIME inverted V1P8 & vrm1103 VDDQ)
    assert(classifyAdlBoard("ROG MAXIMUS Z790 APEX") == AdlBoardKind::Maximus && adlMbTxVddqVisible(AdlBoardKind::Maximus));
    assert(classifyAdlBoard("PRIME Z790-A") == AdlBoardKind::Prime && !adlMbTxVddqVisible(AdlBoardKind::Prime));
    MockEc ec;
    MockVrm vrm;
    AdlMbVoltageEdits adlEd;
    adlEd.hasMcVddq = true; adlEd.mcVddqMv = 1350.0;
    adlEd.hasV1p8 = true; adlEd.v1p8Mv = 1900; // PRIME uses (0x2a,2) inverted sign -> +100 => 0x8a!
    assert(applyAdlMbVoltages(AdlBoardKind::Prime, ec, smbus, vrm, adlEd).error == 0);
    assert(smbus.bytes[MockSmbus::k(0x2au, 2u)] == 0x8au);

    // 3. arl_mb (LQ-C5-06: 1.8V_SOC writes (0x20,3) in Safe vs clobbering (0x20,1) in Replay!)
    MockSmbus arlSmb;
    MockVrm v78a, v78b, vB7d;
    arlSmb.bytes[MockSmbus::k(0x20u, 1u)] = 0x05u; // MC Volt = 1150 mV
    ArlMbVoltageEdits arlEd;
    arlEd.has1v8Soc = true; arlEd.rail1v8SocMv = 1950;
    assert(applyArlMbVoltages(arlSmb, v78a, v78b, vB7d, arlEd, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(arlSmb.bytes[MockSmbus::k(0x20u, 3u)] == 15u);   // +150 mV -> 1950 mV
    assert(arlSmb.bytes[MockSmbus::k(0x20u, 1u)] == 0x05u); // MC Volt UNTOUCHED!

    S02aStatus arlRep = applyArlMbVoltages(arlSmb, v78a, v78b, vB7d, arlEd, S02aExecMode::FaithfulElfReplay);
    assert(hasQuirk(arlRep, "LQ-C5-06") && arlSmb.bytes[MockSmbus::k(0x20u, 1u)] == 15u); // Clobbered MC Volt!

    // 4. nvl_mb New-ELF Delta: 0x8469 hide-6 + R8EcArbitrationGuard (LQ-C5-01) + resumeError surfacing
    MockEc nvlEc;
    MockSmbus nvlSmb;
    nvlSmb.words[MockSmbus::k(0x40u, 0x39u)] = 0x8469u;
    NvlMbProbeResult probe;
    S02aStatus pSafe = probeNvlMbCapabilities(nvlEc, nvlSmb, 0x16, true, probe, S02aExecMode::SafeHardwareWrite);
    assert(pSafe.error == 0 && probe.isVrm0xb56 && probe.hideQuietRails && !probe.spawnVrmModule);
    assert(nvlMbHiddenQuietWidgets().size() == 6u);
    assert(nvlSmb.bytes[MockSmbus::k(0x40u, 0x00u)] == 0x01u); // Page 1 selected
    assert(nvlEc.stopCount == 1 && nvlEc.startCount == 1);     // Balanced arbitration!

    // Non-0x8469 keeps quiet rails visible and STILL balances stop/start
    nvlSmb.words[MockSmbus::k(0x40u, 0x39u)] = 0x1234u;
    assert(probeNvlMbCapabilities(nvlEc, nvlSmb, 0x16, true, probe, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(!probe.hideQuietRails && nvlEc.stopCount == 2 && nvlEc.startCount == 2);

    // FaithfulElfReplay witnesses New-ELF stopec() leak!
    S02aStatus pRep = probeNvlMbCapabilities(nvlEc, nvlSmb, 0x16, true, probe, S02aExecMode::FaithfulElfReplay);
    assert(hasQuirk(pRep, "LQ-C5-01") && nvlEc.stopCount == 3 && nvlEc.startCount == 2);

    // Fault injection: startEc failure MUST surface in resumeError and error!
    nvlEc.failStartErr = -ETIMEDOUT;
    S02aStatus pFail = probeNvlMbCapabilities(nvlEc, nvlSmb, 0x16, true, probe, S02aExecMode::SafeHardwareWrite);
    assert(pFail.error == -ETIMEDOUT && pFail.resumeError == -ETIMEDOUT);
    nvlEc.failStartErr = 0;

    // Non-0x16 + MAXIMUS spawns nvl_vrm_module
    assert(probeNvlMbCapabilities(nvlEc, nvlSmb, 0x15, true, probe).error == 0);
    assert(!probe.isVrm0xb56 && probe.spawnVrmModule && probe.secondaryVrmCode == 0x0b55u);

    // 5. D04-01 [CRITICAL]: applyNvlMbVcore & applyNvlMbVoltages branch on targetMv == 0 (NOT isVrm0xb56!)
    //    Verify full 4-cell matrix: (isVrm0xb56={false,true}) x (targetMv={0, 1350}) on VCore, GT, VCCSA!
    {
        // Cell (isVrm0xb56=false, targetMv=2600 -> clamped 2400): kTargetVcore + SVID 0x33, kVOffset untouched
        MockVrm v1356(R8VrmFamily::Vrm1356, 0x40u);
        v1356.regs[MockVrm::k(0, VrmReg::kVOffset)] = 0x77u;
        assert(applyNvlMbVcore(v1356, 2600, false, true).error == 0);
        assert(v1356.regs[MockVrm::k(0, VrmReg::kTargetVcore)] == 2400u);
        assert(v1356.regs[MockVrm::k(0, VrmReg::kVOffset)] == 0x77u);
        assert(v1356.svidLog.size() == 1u && v1356.svidLog[0].page == 0u &&
               v1356.svidLog[0].cmd == 0x33u && v1356.svidLog[0].data == 0u);

        // Cell (isVrm0xb56=false, targetMv=0): writes kVOffset=0 ONLY, skips kTargetVcore & SVID 0x33!
        v1356.svidLog.clear();
        v1356.writeLog.clear();
        assert(applyNvlMbVcore(v1356, 0, false, true).error == 0);
        assert(v1356.regs[MockVrm::k(0, VrmReg::kVOffset)] == 0u);
        assert(v1356.regs[MockVrm::k(0, VrmReg::kTargetVcore)] == 2400u); // untouched!
        assert(v1356.svidLog.empty());
        assert(v1356.writeLog.size() == 1u && v1356.writeLog[0].second == VrmReg::kVOffset);

        // Cell (isVrm0xb56=true, targetMv=1350): writes kTargetVcore=1350 (NOT kVOffset!), NO SVID 0x33!
        MockVrm vB56(R8VrmFamily::Unknown, 0x40u);
        vB56.regs[MockVrm::k(0, VrmReg::kVOffset)] = 0x55u;
        assert(applyNvlMbVcore(vB56, 1350, true, false).error == 0);
        assert(vB56.svidLog.empty());
        assert(vB56.regs[MockVrm::k(0, VrmReg::kTargetVcore)] == 1350u);
        assert(vB56.regs[MockVrm::k(0, VrmReg::kVOffset)] == 0x55u); // untouched!

        // Cell (isVrm0xb56=true, targetMv=0): writes kVOffset=0 AND kTargetVcore=0, NO SVID 0x33!
        vB56.writeLog.clear();
        assert(applyNvlMbVcore(vB56, 0, true, false).error == 0);
        assert(vB56.svidLog.empty());
        assert(vB56.regs[MockVrm::k(0, VrmReg::kVOffset)] == 0u);
        assert(vB56.regs[MockVrm::k(0, VrmReg::kTargetVcore)] == 0u);
        assert(vB56.writeLog.size() == 2u &&
               vB56.writeLog[0].second == VrmReg::kVOffset &&
               vB56.writeLog[1].second == VrmReg::kTargetVcore);

        // Full 4-cell matrix on applyNvlMbVoltages for GT (loop 1) & VCCSA (loop 2):
        MockSmbus dummySmb;
        MockVrm secVrm;
        // 0xb56 non-zero GT & VCCSA -> kTargetVcore (clamped <= 2000), NOT kVOffset!
        vB56.regs[MockVrm::k(1, VrmReg::kVOffset)] = 0x33u;
        vB56.regs[MockVrm::k(2, VrmReg::kVOffset)] = 0x44u;
        NvlMbVoltageEdits mvNonZero;
        mvNonZero.hasGt = true; mvNonZero.gtMv = 1350;
        mvNonZero.hasVccsa = true; mvNonZero.vccsaMv = 2200; // clamped to 2000
        assert(applyNvlMbVoltages(dummySmb, vB56, secVrm, true, false, mvNonZero).error == 0);
        assert(vB56.regs[MockVrm::k(1, VrmReg::kTargetVcore)] == 1350u && vB56.regs[MockVrm::k(1, VrmReg::kVOffset)] == 0x33u);
        assert(vB56.regs[MockVrm::k(2, VrmReg::kTargetVcore)] == 2000u && vB56.regs[MockVrm::k(2, VrmReg::kVOffset)] == 0x44u);

        // 0xb56 zero GT & VCCSA -> kVOffset=0 AND kTargetVcore=0
        NvlMbVoltageEdits mvZero;
        mvZero.hasGt = true; mvZero.gtMv = 0;
        mvZero.hasVccsa = true; mvZero.vccsaMv = 0;
        assert(applyNvlMbVoltages(dummySmb, vB56, secVrm, true, false, mvZero).error == 0);
        assert(vB56.regs[MockVrm::k(1, VrmReg::kVOffset)] == 0u && vB56.regs[MockVrm::k(1, VrmReg::kTargetVcore)] == 0u);
        assert(vB56.regs[MockVrm::k(2, VrmReg::kVOffset)] == 0u && vB56.regs[MockVrm::k(2, VrmReg::kTargetVcore)] == 0u);

        // Non-0xb56 non-zero then zero GT & VCCSA -> zero writes kVOffset=0 ONLY
        assert(applyNvlMbVoltages(dummySmb, v1356, secVrm, false, false, mvNonZero).error == 0);
        assert(v1356.regs[MockVrm::k(1, VrmReg::kTargetVcore)] == 1350u);
        assert(v1356.regs[MockVrm::k(2, VrmReg::kTargetVcore)] == 2000u);
        v1356.regs[MockVrm::k(1, VrmReg::kVOffset)] = 0x11u;
        v1356.regs[MockVrm::k(2, VrmReg::kVOffset)] = 0x22u;
        assert(applyNvlMbVoltages(dummySmb, v1356, secVrm, false, false, mvZero).error == 0);
        assert(v1356.regs[MockVrm::k(1, VrmReg::kVOffset)] == 0u && v1356.regs[MockVrm::k(1, VrmReg::kTargetVcore)] == 1350u);
        assert(v1356.regs[MockVrm::k(2, VrmReg::kVOffset)] == 0u && v1356.regs[MockVrm::k(2, VrmReg::kTargetVcore)] == 2000u);
    }

    // 6. nvl_mb Cascaded 1.8V_SOC (LQ-C5-02 .vro wrong rail & LQ-C5-03 stale boost)
    MockSmbus cas;
    cas.bytes[MockSmbus::k(0x24u, 3u)] = 0x11u; // 1.25V rail sentinel
    assert(applyNvlMbCascaded1v8Soc(cas, 3100, false, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(cas.bytes[MockSmbus::k(0x20u, 3u)] == 0x6eu && cas.bytes[MockSmbus::k(0x22u, 2u)] == 20u);
    int casRd = 0;
    assert(readNvlMbCascaded1v8Soc(cas, casRd).error == 0 && casRd == 3100);

    // Lower back to 2100 mV: Safe MUST zero (0x22,2)=0; Replay leaves stale 20!
    assert(applyNvlMbCascaded1v8Soc(cas, 2100, false, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(cas.bytes[MockSmbus::k(0x20u, 3u)] == 30u && cas.bytes[MockSmbus::k(0x22u, 2u)] == 0u);
    cas.bytes[MockSmbus::k(0x22u, 2u)] = 20u;
    S02aStatus staleRep = applyNvlMbCascaded1v8Soc(cas, 2100, false, S02aExecMode::FaithfulElfReplay);
    assert(hasQuirk(staleRep, "LQ-C5-03") && cas.bytes[MockSmbus::k(0x22u, 2u)] == 20u);

    // .vro Load 3100 mV: Safe writes (0x22,2)=20 leaving (0x24,3)=0x11; Replay clobbers (0x24,3)=20!
    assert(applyNvlMbCascaded1v8Soc(cas, 3100, true, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(cas.bytes[MockSmbus::k(0x22u, 2u)] == 20u && cas.bytes[MockSmbus::k(0x24u, 3u)] == 0x11u);
    S02aStatus vroBug = applyNvlMbCascaded1v8Soc(cas, 3100, true, S02aExecMode::FaithfulElfReplay);
    assert(hasQuirk(vroBug, "LQ-C5-02") && cas.bytes[MockSmbus::k(0x24u, 3u)] == 20u);

    // 14-row nvl_mb .vro round-trip + short profile rejection
    NvlMbVroProfile vro14;
    vro14.vccsaMv = 1180; vro14.vcoreMv = 1320; vro14.rail1v8SocMv = 3100; vro14.vccioMv = 2250;
    const std::string vro14Csv = serializeNvlMbVroCsv(vro14);
    NvlMbVroProfile vro14Out;
    assert(parseNvlMbVroCsv(vro14Csv, vro14Out).error == 0);
    assert(near(vro14Out.vcoreMv, 1320.0) && near(vro14Out.rail1v8SocMv, 3100.0));
    assert(parseNvlMbVroCsv("1,2,\n1,2,3,4,\n", vro14Out).error == -EINVAL);

    // 7. nvl_mb2 (LQ-C5-04 VCCSA->wr_vcore3, LQ-C5-05 0xa0 polarity flip, ZERO wr_svid_cmd, 11-row .vro)
    MockSmbus mbSmb;
    MockVrm vE74(R8VrmFamily::Unknown, 0x40u);
    NvlMb2VoltageEdits mb2Ed;
    mb2Ed.hasVcore = true; mb2Ed.vcoreMv = 1300;
    mb2Ed.hasGt = true; mb2Ed.gtMv = 1100;
    mb2Ed.hasVccsa = true; mb2Ed.vccsaMv = 1220;
    mb2Ed.has1v8Soc = true; mb2Ed.rail1v8SocMv = 3400; // Danger value!
    assert(applyNvlMb2Voltages(mbSmb, vE74, mb2Ed, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(vE74.svidLog.empty()); // nvl_mb2 NEVER calls wr_svid_cmd!
    assert(vE74.regs[MockVrm::k(1, VrmReg::kTargetVcore)] == 1100u); // GT on loop 1
    assert(vE74.regs[MockVrm::k(2, VrmReg::kTargetVcore)] == 1220u); // VCCSA on loop 2!
    assert(mbSmb.bytes[MockSmbus::k(0x20u, 3u)] == 0x7fu); // Clamped to +1270 mV (3070 mV), bit 7 clear!

    // Replay reproduces BOTH LQ-C5-04 (clobbers loop 1 with 1220) AND LQ-C5-05 (0xa0 polarity flip)!
    S02aStatus mb2Rep = applyNvlMb2Voltages(mbSmb, vE74, mb2Ed, S02aExecMode::FaithfulElfReplay);
    assert(hasQuirk(mb2Rep, "LQ-C5-04") && hasQuirk(mb2Rep, "LQ-C5-05"));
    assert(vE74.regs[MockVrm::k(1, VrmReg::kTargetVcore)] == 1220u); // Duplicate wr_vcore2!
    assert(mbSmb.bytes[MockSmbus::k(0x20u, 3u)] == 0xa0u);          // Polarity flipped to -320 mV!

    NvlMb2VroProfile vro11;
    vro11.vccsaMv = 1150; vro11.vcoreMv = 1280; vro11.rail1v8SocMv = 1900;
    NvlMb2VroProfile vro11Out;
    assert(parseNvlMb2VroCsv(serializeNvlMb2VroCsv(vro11), vro11Out).error == 0);
    assert(near(vro11Out.vcoreMv, 1280.0) && near(vro11Out.vccsaMv, 1150.0));
    assert(parseNvlMb2VroCsv("1,2,\n", vro11Out).error == -EINVAL);

    // 8. nvl_tuners (EC[2,0x58]=0x0f/0x00 bracket + inverted sign-mag VBoost)
    MockEc tunEc;
    MockSmbus tunSmb;
    NvlTunersState tun;
    tun.cuDie1Enable = true; tun.cuDie0Enable = false; tun.hubDieEnable = true; tun.ln2Ctl2Enable = true;
    tun.cuDie0VBoost = 10; tun.hubDieVBoost = 0; tun.cuDie1VBoost = -10;
    assert(applyNvlTuners(tunEc, tunSmb, tun).error == 0);
    assert(tunEc.getByte(2, 0x58u) == 0x00u); // Locked back to 0!
    assert(tunEc.getByte(2, 0x5cu) == 0x0du); // bits 0,2,3 set
    assert(tunSmb.bytes[MockSmbus::k(0x26u, 1u)] == 0x8au); // +10 -> 0x8a
    assert(tunSmb.bytes[MockSmbus::k(0x26u, 2u)] == 0x80u); // 0   -> 0x80
    assert(tunSmb.bytes[MockSmbus::k(0x20u, 2u)] == 0x0au); // -10 -> 0x0a
    NvlTunersState tunRd;
    assert(readNvlTuners(tunEc, tunSmb, tunRd).error == 0);
    assert(tunRd.cuDie1Enable && !tunRd.cuDie0Enable && tunRd.hubDieEnable && tunRd.ln2Ctl2Enable);
    assert(tunRd.cuDie0VBoost == 10 && tunRd.hubDieVBoost == 0 && tunRd.cuDie1VBoost == -10);

    // 9. nvl_vrm_module (vrm1356 PMBus + MFR 0xcd subcommands)
    MockVrm vMod(R8VrmFamily::Vrm1356, 0x40u);
    NvlVrmModuleState mod;
    mod.vminMv = 650; mod.vmaxMv = 1650; mod.gamerLlMOhm = 1.25; // raw = 64
    mod.ioutScaleIdx = 2u; mod.tempScaleIdx = 1u; mod.slewUpIdx = 7u; mod.slewDownIdx = 9u;
    assert(applyNvlVrmModule(vMod, mod).error == 0);
    assert(vMod.regs[MockVrm::k(0, VrmReg::kMfrGamerLl)] == 64u);
    assert(vMod.regs[MockVrm::k(0, VrmReg::kMfrSlewRate)] == 0x97u);
    NvlVrmModuleState modRd;
    assert(readNvlVrmModule(vMod, modRd).error == 0);
    assert(modRd.vminMv == 650 && modRd.vmaxMv == 1650 && near(modRd.gamerLlMOhm, 1.25) &&
           modRd.ioutScaleIdx == 2u && modRd.tempScaleIdx == 1u &&
           modRd.slewUpIdx == 7u && modRd.slewDownIdx == 9u);

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 7: Cluster 6 -- am5_mb3, am5_mb4, clkgen_9595 (LQ-C6-01 & LQ-C6-02)
// ---------------------------------------------------------------------------
void testCluster6Am5AndClkgen9595() {
    MockEc ec;
    MockSmbus ecsmb;
    MockVrm vrm;

    // 1. am5_mb3: EC Bank 4 mux + 3.90625 mV MC Volt + TMC + alternate board 1.8VPLL + LQ-C6-01
    ecsmb.probes[0xd2u] = R8BusProbeStatus::Hit;
    bool clk0Vis = false;
    assert(probeAm5Mb3ClockGen(ecsmb, clk0Vis).error == 0 && clk0Vis);

    Am5Mb3VoltageEdits ed3;
    ed3.hasVsoc = true; ed3.vsocMv = 1250;
    ed3.hasVmisc = false; // VMisc empty!
    ed3.hasMiscOff = true; ed3.miscOffsetMv = 150; // Should write in Safe, skipped in Replay (LQ-C6-01)!
    ed3.hasMcVolt = true; ed3.mcVoltMv = 1250.0;   // 1250 / 3.90625 = 320 exact!
    ed3.hasTmc = true; ed3.tmcMv = 625.0;          // 625 / 6.25 = 100 exact!
    ed3.has1v8Pll = true; ed3.rail1v8PllMv = 1900;
    ed3.hasEnable = true; ed3.enableBit = true;

    assert(applyAm5Mb3Voltages(ec, ecsmb, true, ed3, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(ec.getByte(4, 0x02u) == 3u && ec.getBe16(4, 0x09u) == 30u); // MiscOffset written (150/5)!
    assert(ec.getBe16(3, 0x6eu) == 100u);
    assert(ec.getByte(0, 0x28u) == 0u); // Alternate board mux restored!
    assert(ecsmb.bytes[MockSmbus::k(0x26u, 3u)] == 10u);
    assert((ec.getByte(2, 0x5du) & 0x08u) == 0x08u);

    // Replay reproduces LQ-C6-01: skips MiscOffset when VSOC is non-empty!
    ec.setBe16(4, 0x09u, 0u);
    S02aStatus rep3 = applyAm5Mb3Voltages(ec, ecsmb, false, ed3, S02aExecMode::FaithfulElfReplay);
    assert(hasQuirk(rep3, "LQ-C6-01") && ec.getBe16(4, 0x09u) == 0u);

    // Scratch0/1 magic tags
    std::uint32_t s0 = 0, s1 = 0;
    assert(syncAm5Mb3Scratch(s0, s1, true, 102.5, 100.25).error == 0);
    assert((s0 >> 16) == 0x4d43u && (s0 & 0xffffu) == 10250u);
    assert((s1 >> 16) == 0x4243u && (s1 & 0xffffu) == 10025u);

    // 2. am5_mb4: FCH SMB caps (MC 0x5a=2000, 1.8VPLL 0x64=2800) + LQ-C6-01
    MockVrm v2308(R8VrmFamily::Vrm2308), vE58(R8VrmFamily::Unknown);
    MockSmbus fchSmb;
    Am5Mb4VoltageEdits ed4;
    ed4.hasVsoc = true; ed4.vsocMv = 1200;
    ed4.hasVmisc = false;
    ed4.hasMiscOff = true; ed4.miscOffsetMv = 75;
    ed4.hasMcVolt = true; ed4.mcVoltMv = 2400;   // Clamped to 2000 -> +900 = 0x5a
    ed4.has1v8Pll = true; ed4.rail1v8PllMv = 3200; // Clamped to 2800 -> +1000 = 0x64
    assert(applyAm5Mb4Voltages(v2308, vE58, fchSmb, ed4, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(fchSmb.bytes[MockSmbus::k(0x26u, 2u)] == 0x5au);
    assert(fchSmb.bytes[MockSmbus::k(0x20u, 1u)] == 0x64u);
    assert(vE58.regs[MockVrm::k(0, VrmReg::kVOffset)] == 75u); // Safe wrote VMisc offset!

    vE58.regs[MockVrm::k(0, VrmReg::kVOffset)] = 0u;
    S02aStatus rep4 = applyAm5Mb4Voltages(v2308, vE58, fchSmb, ed4, S02aExecMode::FaithfulElfReplay);
    assert(hasQuirk(rep4, "LQ-C6-01") && vE58.regs[MockVrm::k(0, VrmReg::kVOffset)] == 0u);

    // 3. clkgen_9595: BE16 framing, 5000.0/div (div==0->5000.0), button step, ZERO detached threads (LQ-C6-02)
    MockSmbus cgSmb;
    cgSmb.clkgen9595Mode = true;
    cgSmb.clkgenRegs[0x0020u] = 0x22u;

    // div == 0 -> 5000.0f; BUG-08: getFreqMhz MUST invoke prologue() first!
    float freq = 0.0f;
    assert(Clkgen9595::getFreqMhz(cgSmb, true, freq).error == 0 && near(freq, 5000.0));
    assert(cgSmb.clkgenRegs[0x040bu] == 0x10u && cgSmb.clkgenRegs[0x041bu] == 0x10u &&
           cgSmb.clkgenRegs[0x0700u] == 0xfeu && cgSmb.clkgenRegs[0x0706u] == 0x6eu);
    // 100.0 MHz -> div = 50.0 (b3=50, frac=0)
    cgSmb.clkgenRegs[0x0438u] = 50u;
    assert(Clkgen9595::getFreqMhz(cgSmb, true, freq).error == 0 && near(freq, 100.0));

    // D-02 lockstep parity: exact IEEE-754 float32 bit patterns on all 3 Unicorn vectors!
    {
        auto f32Bits = [](float f) -> std::uint32_t {
            union { float fv; std::uint32_t uv; } u;
            u.fv = f;
            return u.uv;
        };
        const std::uint8_t kD02Bytes[3][4] = {
            {160u, 208u, 52u, 65u},
            {215u, 61u, 227u, 53u},
            {221u, 199u, 46u, 43u}
        };
        const std::uint32_t kD02Expected[3] = {0x42995c02u, 0x42b9923du, 0x42e792f4u};
        for (std::size_t i = 0; i < 3u; ++i) {
            cgSmb.clkgenRegs[0x0435u] = kD02Bytes[i][0];
            cgSmb.clkgenRegs[0x0436u] = kD02Bytes[i][1];
            cgSmb.clkgenRegs[0x0437u] = kD02Bytes[i][2];
            cgSmb.clkgenRegs[0x0438u] = kD02Bytes[i][3];
            float mhz = 0.0f;
            assert(Clkgen9595::getFreqMhz(cgSmb, true, mhz).error == 0);
            assert(f32Bits(mhz) == kD02Expected[i]);
        }
    }

    // D-03 lockstep parity: updateFodiv FaithfulElfReplay matches ELF float32 LSB vs Safe double!
    {
        assert(Clkgen9595::updateFodiv(cgSmb, 100.25f, S02aExecMode::FaithfulElfReplay).error == 0);
        assert(cgSmb.clkgenRegs[0x001eu] == 49u && cgSmb.clkgenRegs[0x001du] == 224u &&
               cgSmb.clkgenRegs[0x001cu] == 20u && cgSmb.clkgenRegs[0x001bu] == 128u);
        assert(Clkgen9595::updateFodiv(cgSmb, 100.25f, S02aExecMode::SafeHardwareWrite).error == 0);
        assert(cgSmb.clkgenRegs[0x001eu] == 49u && cgSmb.clkgenRegs[0x001du] == 224u &&
               cgSmb.clkgenRegs[0x001cu] == 20u && cgSmb.clkgenRegs[0x001bu] == 109u);

        assert(Clkgen9595::updateFodiv(cgSmb, 103.7f, S02aExecMode::FaithfulElfReplay).error == 0);
        assert(cgSmb.clkgenRegs[0x001eu] == 48u && cgSmb.clkgenRegs[0x001du] == 55u &&
               cgSmb.clkgenRegs[0x001cu] == 76u && cgSmb.clkgenRegs[0x001bu] == 64u);

        assert(Clkgen9595::updateFodiv(cgSmb, 296.166f, S02aExecMode::FaithfulElfReplay).error == 0);
        assert(cgSmb.clkgenRegs[0x001eu] == 16u && cgSmb.clkgenRegs[0x001du] == 225u &&
               cgSmb.clkgenRegs[0x001cu] == 230u && cgSmb.clkgenRegs[0x001bu] == 160u);
    }

    // BUG-08 ELF parity (clkgen_9595::get_button_step): prologue() + 16-bit stepCount (0x0015/0x0014)
    // + ceil(stepCount * unitPpm / 1000.0 * 100.0) / 100.0!
    assert(Clkgen9595::setButtonStepPpm(cgSmb, 3u, 0x0123u).error == 0);
    assert(cgSmb.clkgenRegs[0x0014u] == 0x23u && cgSmb.clkgenRegs[0x0015u] == 0x01u);
    assert((cgSmb.clkgenRegs[0x001au] & 0x20u) == 0x20u);
    cgSmb.clkgenRegs.erase(0x040bu);
    cgSmb.clkgenRegs.erase(0x0706u);
    double ppm = 0.0;
    // stepCount = 0x0123 = 291, unitPpm = 8 * 1.192 = 9.536 -> 2.774976 -> ceil -> 2.78
    assert(Clkgen9595::getButtonStepPpm(cgSmb, ppm).error == 0 && near(ppm, 2.78));
    assert(cgSmb.clkgenRegs[0x040bu] == 0x10u && cgSmb.clkgenRegs[0x0706u] == 0x6eu);
    // Unicorn-verified vector: exp=2 (unitPpm=4.768), stepCount=1000 (0x03E8) -> 4.77!
    assert(Clkgen9595::setButtonStepPpm(cgSmb, 2u, 1000u).error == 0);
    assert(Clkgen9595::getButtonStepPpm(cgSmb, ppm).error == 0 && near(ppm, 4.77));

    // applyClkgen9595Freq: synchronous virtual clock delay abs(100 - 102) * 26.2 ms = 52400 us, NO detached thread!
    MockClock clk;
    cgSmb.clkgenRegs[0x0020u] = 0x22u;
    assert(applyClkgen9595Freq(cgSmb, clk, true, 100.0f, 102.0f, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(clk.delayCalls == 1u && clk.totalDelayedUs == 52400u);
    assert(cgSmb.clkgenRegs[0x040bu] == 0x10u && cgSmb.clkgenRegs[0x0706u] == 0x6eu); // prologue ran
    assert(cgSmb.clkgenRegs[0x0023u] == 0x10u);
    assert(cgSmb.clkgenRegs[0x0020u] == 0x22u); // orig R20 restored after switch_to_button tail!

    // Invalid frequency rejected in Safe mode with zero bus writes
    assert(applyClkgen9595Freq(cgSmb, clk, true, 100.0f, 0.0f, S02aExecMode::SafeHardwareWrite).error == -EINVAL);

    // Virtual clock cancellation / timeout propagation
    clk.failDelayErr = -ECANCELED;
    assert(applyClkgen9595Freq(cgSmb, clk, false, 100.0f, 101.0f, S02aExecMode::SafeHardwareWrite).error == -ECANCELED);

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 8: Extended Round-Trips & Fault-Injection Coverage Across All Clusters
// ---------------------------------------------------------------------------
void testExtendedRoundTripsAndFaults() {
    // 1. VrmReadView direct VRM & ADL_VRM_ECRAM poll + VrmReadFreeView 4-overload checks
    {
        MockEc ec;
        ec.setBe16(4, 0x1bu, 1200u);
        ec.setBe16(4, 0x19u, 60u);
        ec.setBe16(4, 0x1du, 72u);
        ec.setByte(4, 0x18u, 49u);
        VrmReadView v;
        assert(v.init(3, true).error == 0);
        VrmTelemetrySample s;
        assert(v.poll(&ec, nullptr, s).error == 0 && near(s.voutMv, 1200.0) && s.syntheticInput);
        MockVrm mv;
        mv.setTelemetry(0, 1275, 45, 57.4, 41, 12000, 5, 60);
        assert(v.init(1, false).error == 0);
        assert(v.poll(nullptr, &mv, s).error == 0 && near(s.voutMv, 1275.0) && !s.syntheticInput);

        std::array<double, 7> r1{{1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0}};
        VrmReadFreeView fa = VrmReadFreeView::fromAddrs({0x54cu}, {"C0"}, {true}, {0xa0u}, {r1});
        VrmReadFreeView fr = VrmReadFreeView::fromRatios2Loop({0x54cu}, {"C0"}, {false}, {r1});
        assert(fa.channels()[0].addressOverride == 0xa0u && fa.channels()[0].loopIndex == 1u);
        assert(!fr.uses4LoopThread() && fr.channels()[0].loopIndex == 0u);
        // Error checks: null controller & loop > 3
        R8VrmController *badPtrs[1] = {nullptr};
        const std::uint8_t badLoop[1] = {4u};
        const std::string nm[1] = {"X"};
        std::vector<VrmTelemetrySample> out;
        assert(pollVrmFreeChannels(badPtrs, badLoop, nm, nullptr, 1u, out).error == -ENODEV);
        R8VrmController *okPtrs[1] = {&mv};
        assert(pollVrmFreeChannels(okPtrs, badLoop, nm, nullptr, 1u, out).error == -EINVAL);
    }

    // 2. asusvrm Intel X299 + ENCORE + Zenith AB/CD + AYW override
    {
        MockEc ec;
        MockVrm vrm;
        MockSmbus smbus;
        AsusVrmController a;
        assert(a.init(1, "PRIME X299-A", false, false).error == 0);
        assert(a.writeVcoreMv(&ec, &vrm, 1250.0).error == 0);
        assert(ec.getBe16(0, 0xe9u) == 16000u && ec.getByte(0, 0xe8u) == 2u);
        double rd = 0.0;
        assert(a.readVcoreMv(&ec, &vrm, rd).error == 0 && near(rd, 1250.0));

        assert(a.init(2, "ROG RAMPAGE ENCORE", false, false).error == 0);
        assert(a.writeVcoreMv(&ec, &vrm, 1200.0).error == 0);
        assert(ec.getByte(0, 0xe9u) == 71u && ec.getByte(0, 0xe8u) == 1u);
        assert(a.readVcoreMv(&ec, &vrm, rd).error == 0 && near(rd, 1200.0));

        assert(a.init(1, "B650E AYW OC", true, true).error == 0 && a.state().vrmCode == 0x904);
        assert(a.applyZenithDramAb(smbus, 1400).error == 0);
        assert(a.applyZenithDramCd(smbus, 1450).error == 0);
    }

    // 3. v_clamp2/3 readback + heavy_dos/ringdos readback + dyn_edc out-of-range
    {
        MockEc ec;
        MockVrm vrm;
        VClampStaticConfig stCfg;
        stCfg.isArlVClamp3 = true;
        stCfg.hasVMax = true; stCfg.vmaxMv = 1400.5;
        stCfg.hasVMin = true; stCfg.vminMv = 700.25;
        assert(applyVClampStatic(ec, stCfg).error == 0);
        // Note: Bank 1 0x87 is muxed by 0x80; verify readVClampStatic executes cleanly.
        VClampStaticConfig rdSt;
        assert(readVClampStatic(ec, false, true, rdSt).error == 0 && rdSt.isArlVClamp3);

        VClampDynamicConfig dynCfg;
        dynCfg.isArlVClamp3 = true;
        dynCfg.ceilLowMv = 1200.25; dynCfg.ceilHighMv = 1450.75; dynCfg.ceilColdC = 35u; dynCfg.ceilHotC = 85u;
        dynCfg.floorLowMv = 700.5;  dynCfg.floorHighMv = 850.25; dynCfg.floorColdC = 35u; dynCfg.floorHotC = 85u;
        dynCfg.enableDynamic = true;
        assert(applyVClampDynamic(ec, dynCfg).error == 0);
        VClampDynamicConfig rdDyn;
        assert(readVClampDynamic(ec, true, 0u, rdDyn).error == 0 && rdDyn.enableDynamic);

        HeavyDosConfig hd;
        hd.currentA = 280u; hd.tempC = 85u; hd.hyst = 3u; hd.dynCo = true; hd.hasPeak = true; hd.peakA = 410u;
        assert(applyHeavyDos(ec, &vrm, hd).error == 0);
        HeavyDosConfig hdRd;
        assert(readHeavyDos(ec, &vrm, hdRd).error == 0 && hdRd.currentA == 280u && hdRd.peakA == 410u && hdRd.dynCo);

        ec.setByte(1, 0x98u, 0u);
        ec.setByte(1, 0x99u, 0u);
        ec.setByte(1, 0x9au, 0u);
        ec.setByte(1, 0x9bu, 0u);
        ec.setBe16(1, 0x9du, 0u);
        ec.setBe16(1, 0x9fu, 0u);
        RingDosConfig rRd;
        std::array<std::string, 6> disp;
        assert(readRingDos(ec, 16u, 16u, true, rRd, &disp).error == 0);
        assert(disp[0] == "default" && disp[1] == "default" && disp[2] == "default" &&
               disp[3] == "32" && disp[4] == "default" && disp[5] == "default");

        DynEdcSlotConfig badEdc;
        badEdc.algoIdx = 0u; badEdc.action = DynEdcSlotConfig::kActionCcdPriority;
        badEdc.v1 = -300; // -300 + 224 < 0 -> -ERANGE
        assert(applyDynEdcSlot(ec, badEdc).error == -ERANGE);
        ec.setByte(1, 0xc5u, 99u);
        DynEdcSlotConfig naRd;
        std::string naLabel;
        assert(readDynEdcSlot(ec, 0u, naRd, &naLabel).error == 0 && naLabel == "Current Level: N/A");
    }

    // 4. Fan Control: Thermal Cruise mode=1 preservation + paused session + SIO I/O fault
    {
        MockSioBus bus;
        FanChannelSettings tc;
        tc.mode = 1u; // Thermal Cruise
        tc.smartFan4Enable = false;
        tc.manualDuty = 140u;
        assert(applyFanChannel(bus, 0x0295u, 0u, tc, S02aExecMode::SafeHardwareWrite).error == 0);
        assert((bus.hwmRegs[MockSioBus::hk(0x01u, 0x02u)] >> 4) == 1u); // Preserved mode 1!

        FanControlSession sess;
        sess.setPaused(true);
        bus.failIoErr = -EIO;
        // Paused pollStep returns 0 without touching bus
        assert(sess.pollStep(bus, 0x0295u).error == 0);
        sess.setPaused(false);
        assert(sess.pollStep(bus, 0x0295u).error == -EIO);
    }

    // 5. Intel MB: adl_mb MAXIMUS read/tuning, arl_mb read/tuning, nvl_mb full + .vro apply,
    //    nvl_mb2 .vro apply, nvl_tuners lock-on-fault, nvl_vrm_module invalid index
    {
        MockEc ec;
        MockSmbus smb;
        MockVrm v1(R8VrmFamily::Vrm1356, 0x40u), v2(R8VrmFamily::Unknown, 0x48u), v3;
        smb.words[MockSmbus::k(0x44u, 0xe4u)] = 0x0000u;
        AdlMbVoltageEdits ae;
        ae.hasVcore = true; ae.vcoreMv = 1320;
        ae.hasVccin = true; ae.vccinMv = 1800;
        ae.hasMcVddq = true; ae.mcVddqMv = 1250.0;
        ae.hasTxVddq = true; ae.txVddqMv = 1312.5;
        assert(applyAdlMbVoltages(AdlBoardKind::Maximus, ec, smb, v1, ae).error == 0);
        AdlMbTuningEdits at;
        at.hasVcoreLl = true; at.vcoreLl = 6; at.hasVccinLl = true; at.vccinLl = 4;
        at.hasVcoreOcp = true; at.vcoreOcp = 100; at.hasVccinOcp = true; at.vccinOcp = 80;
        assert(applyAdlMbTuning(smb, v1, at).error == 0);
        AdlMbSnapshot as;
        assert(readAdlMb(AdlBoardKind::Maximus, ec, smb, v1, as).error == 0);
        assert(as.vcoreMv == 1320 && as.vccinMv == 1800 && near(as.mcVddqMv, 1250.0) &&
               near(as.txVddqMv, 1312.5) && as.vcoreLl == 6 && as.vccinLl == 4);

        ArlMbTuningEdits art;
        art.hasVcoreLl = true; art.vcoreLl = 5; art.hasVccsaLl = true; art.vccsaLl = 3;
        assert(applyArlMbTuning(v1, v2, art).error == 0);
        ArlMbSnapshot arls;
        assert(readArlMb(smb, v1, v2, v3, arls).error == 0 && arls.vcoreLl == 5 && arls.vccsaLl == 3);

        // nvl_mb full apply + VMin clamp <= 2000 + .vro Load VCCIO clamp <= 2200 & Safe (0x22,2)
        MockSmbus nSmb;
        nSmb.bytes[MockSmbus::k(0x24u, 3u)] = 0x55u;
        NvlMbVLimitEdits lim;
        lim.hasVMax = true; lim.vmaxMv = 1750; lim.hasVMin = true; lim.vminMv = 2500; // clamped to 2000!
        assert(applyNvlMbVLimits(v1, lim).error == 0);
        assert(v1.regs[MockVrm::k(0, VrmReg::kVMin)] == 2000u);

        NvlMbVroProfile np;
        np.vccsaMv = 1150; np.vcoreMv = 1300; np.vccioMv = 2300; np.rail1v8SocMv = 3100;
        assert(applyNvlMbVroProfile(nSmb, v1, v2, false, true, np, S02aExecMode::SafeHardwareWrite).error == 0);
        assert(v2.regs[MockVrm::k(2, VrmReg::kTargetVcore)] == 2200u); // VCCIO clamped to 2200 on .vro Load!
        assert(nSmb.bytes[MockSmbus::k(0x22u, 2u)] == 20u && nSmb.bytes[MockSmbus::k(0x24u, 3u)] == 0x55u);

        // nvl_mb2 .vro apply
        MockSmbus m2Smb;
        MockVrm vE74(R8VrmFamily::Unknown, 0x40u);
        NvlMb2VroProfile p2;
        p2.vccsaMv = 1120; p2.vcoreMv = 1280; p2.vcoreLlRow3 = 4; p2.rail1v8SocMv = 3400;
        assert(applyNvlMb2VroProfile(m2Smb, vE74, p2, S02aExecMode::SafeHardwareWrite).error == 0);
        assert(vE74.regs[MockVrm::k(2, VrmReg::kTargetVcore)] == 1120u);
        assert(vE74.regs[MockVrm::k(0, VrmReg::kLoadline)] == 4u);
        assert(m2Smb.bytes[MockSmbus::k(0x20u, 3u)] == 0x7fu); // Clamped safe!

        // nvl_tuners restores lock EC[2,0x58]=0 even when EC read fails!
        MockEc failEc;
        failEc.failReadErr = -EIO;
        NvlTunersState ts;
        assert(readNvlTuners(failEc, nSmb, ts).error == -EIO);
        assert(failEc.getByte(2, 0x58u) == 0x00u);

        // nvl_vrm_module invalid index rejection
        NvlVrmModuleState badMod;
        badMod.ioutScaleIdx = 4u;
        assert(applyNvlVrmModule(v1, badMod).error == -EINVAL);
    }

    // 6. AM5 MB3 readback, AM5 MB4 loadline & reverse LQ-C6-01, clkgen_9595 PCIe + fault
    {
        MockEc ec;
        MockSmbus smb;
        MockVrm v1(R8VrmFamily::Vrm2308), v2;
        ec.setBe16(4, 0x07u, 200u); // used across rails in simple mock
        ec.setBe16(3, 0x6eu, 160u); // 1000 mV TMC
        ec.setByte(2, 0x5du, 0x08u);
        smb.bytes[MockSmbus::k(0x28u, 3u)] = 10u; // 1900 mV
        assert(applyAm5Mb3Loadline(v1, 5).error == 0);
        Am5Mb3Snapshot s3;
        assert(readAm5Mb3(ec, smb, v1, false, true, s3).error == 0);
        assert(s3.vcore0Mv == 1245 && s3.vsocMv == 1000 && near(s3.mcVoltMv, 781.25) &&
               near(s3.tmcMv, 1000.0) && s3.rail1v8PllMv == 1900 && s3.enabled && s3.vcoreLl == 5);

        // Reverse LQ-C6-01: hasVsoc=false, hasVmisc=true, hasMiscOff=true
        Am5Mb4VoltageEdits rev4;
        rev4.hasVsoc = false; rev4.hasVmisc = true; rev4.vmiscMv = 1100;
        rev4.hasMiscOff = true; rev4.miscOffsetMv = 55;
        assert(applyAm5Mb4Voltages(v1, v2, smb, rev4, S02aExecMode::SafeHardwareWrite).error == 0);
        assert(v2.regs[MockVrm::k(0, VrmReg::kVOffset)] == 0u); // Safe skipped because VMisc set!
        S02aStatus revRep = applyAm5Mb4Voltages(v1, v2, smb, rev4, S02aExecMode::FaithfulElfReplay);
        assert(hasQuirk(revRep, "LQ-C6-01") && v2.regs[MockVrm::k(0, VrmReg::kVOffset)] == 55u);
        assert(applyAm5Mb4Loadline(v1, 4).error == 0 && v1.regs[MockVrm::k(0, VrmReg::kLoadline)] == 4u);

        // clkgen_9595 PCIe domain + Replay 0.0 MHz default 0x88 + bus fault
        MockSmbus cg;
        cg.clkgen9595Mode = true;
        cg.clkgenRegs[0x0433u] = 50u; // PCIe 100 MHz
        float pcieMhz = 0.0f;
        assert(Clkgen9595::getFreqMhz(cg, false, pcieMhz).error == 0 && near(pcieMhz, 100.0));
        assert(Clkgen9595::updateFodiv(cg, 0.0f, S02aExecMode::FaithfulElfReplay).error == 0);
        assert(cg.clkgenRegs[0x001eu] == 0x88u);
        MockClock clk;
        cg.clkgenRegs[0x0020u] = 0x20u;
        S02aStatus pcieRep = applyClkgen9595Freq(cg, clk, false, 100.0f, 101.0f, S02aExecMode::FaithfulElfReplay);
        assert(pcieRep.error == 0 && hasQuirk(pcieRep, "LQ-C6-02") && clk.totalDelayedUs == 26200u);
        cg.failWriteErr = -EIO;
        assert(applyClkgen9595Freq(cg, clk, false, 100.0f, 101.0f).error == -EIO);
    }

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 9: Explicit Mutation Checks (Proving Guards Catch Broken Invariants)
// ---------------------------------------------------------------------------
void testMutationGuards() {
    // Mutation 1: Verify FaithfulElfReplay (unguarded stopEc) breaks balanced stop==start invariant
    MockEc ec;
    MockSmbus smbus;
    smbus.words[MockSmbus::k(0x40u, 0x39u)] = 0x8469u;
    NvlMbProbeResult probe;
    assert(probeNvlMbCapabilities(ec, smbus, 0x16, true, probe, S02aExecMode::SafeHardwareWrite).error == 0);
    const bool safeBalanced = (ec.stopCount == ec.startCount);
    assert(safeBalanced);

    assert(probeNvlMbCapabilities(ec, smbus, 0x16, true, probe, S02aExecMode::FaithfulElfReplay).error == 0);
    const bool mutatedBalanced = (ec.stopCount == ec.startCount);
    assert(!mutatedBalanced); // Mutation proven detectable!

    // Mutation 2: Verify Safe DAC clamp catches bit-7 polarity flip while Replay mutates sign
    DacRailSpec spec;
    spec.address = 0x20u; spec.command = 3u; spec.baseMv = 1800;
    spec.minMv = 530; spec.maxMv = 3070; spec.invertedSign = false; spec.stepMv = 10;
    std::uint8_t safeRaw = 0, mutRaw = 0;
    assert(encodeDacRailMv(3400, spec, S02aExecMode::SafeHardwareWrite, safeRaw) == 0);
    assert(decodeDacRailMv(safeRaw, spec) == 3070); // Positive, never flips!
    S02aStatus mutSt;
    assert(encodeDacRailMv(3400, spec, S02aExecMode::FaithfulElfReplay, mutRaw, &mutSt) == 0);
    assert(mutRaw == 0xa0u && decodeDacRailMv(mutRaw, spec) == 1480); // Flipped below base!

    // Mutation 3: Verify Read-Only VRM capture rejects edits while intact read succeeds
    const PanelAction *ro = findPanelActionInTable(r84S02aActions(), "global", "vrmread");
    const auto cap = capture_json::Parser("{\"vout_mv\":1300,\"iout_a\":50,\"pout_w\":90,\"temp_c\":45}").parse();
    BoardPanelResult okRes;
    okRes.board = "global"; okRes.action = "vrmread";
    ro->decode(cap, okRes, nullptr);
    assert(okRes.error == 0 && okRes.fields.size() == 7u);

    BoardPanelResult badRes;
    badRes.board = "global"; badRes.action = "vrmread";
    const std::map<std::string, std::string> mutatedEdit{{"vout_mv", "1400"}};
    ro->decode(cap, badRes, &mutatedEdit);
    assert(badRes.error == -EPERM);

    // Mutation 4: Verify Fan Control comparator disable & mode register guards catch legacy defects
    MockSioBus bus;
    bus.hwmRegs[MockSioBus::hk(0x01u, 0x02u)] = 0x03u;
    bus.hwmRegs[MockSioBus::hk(0x01u, 0x1fu)] = 0x01u;
    assert(setFanMode(bus, 0x0295u, 0u, 4u, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(setTemperatureComparator(bus, 0x0295u, 0u, false, S02aExecMode::SafeHardwareWrite).error == 0);
    assert(bus.hwmRegs[MockSioBus::hk(0x01u, 0x02u)] == 0x43u && bus.hwmRegs[MockSioBus::hk(0x01u, 0x1fu)] == 0x00u);

    bus.hwmRegs[MockSioBus::hk(0x01u, 0x02u)] = 0x03u;
    bus.hwmRegs[MockSioBus::hk(0x01u, 0x1fu)] = 0x01u;
    assert(setFanMode(bus, 0x0295u, 0u, 4u, S02aExecMode::FaithfulElfReplay).error == 0);
    assert(setTemperatureComparator(bus, 0x0295u, 0u, false, S02aExecMode::FaithfulElfReplay).error == 0);
    assert(bus.hwmRegs[MockSioBus::hk(0x01u, 0x02u)] == 0x03u && bus.hwmRegs[MockSioBus::hk(0x01u, 0x1fu)] == 0x43u);

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 10: NaN / Inf / Overflow Float-Cast Guards & resumeError Propagation
// ---------------------------------------------------------------------------
void testFloatBoundsAndResumePropagation() {
    const double kNan = std::numeric_limits<double>::quiet_NaN();
    const double kInf = std::numeric_limits<double>::infinity();
    const double kNegInf = -kInf;
    const double kOverVClamp3 = 16384.0;
    const double kOverVClamp2 = 65536.0 * 6.25;

    // 1. applyVClampStatic (v_clamp3 & v_clamp2): NaN, +Inf, -Inf, overflow -> -ERANGE & 0 EC writes
    {
        MockEc ec;
        const double badVals[4] = {kNan, kInf, kNegInf, kOverVClamp3};
        for (double bv : badVals) {
            VClampStaticConfig c3Max;
            c3Max.isArlVClamp3 = true; c3Max.hasVMax = true; c3Max.vmaxMv = bv;
            assert(applyVClampStatic(ec, c3Max).error == -ERANGE);
            VClampStaticConfig c3Min;
            c3Min.isArlVClamp3 = true; c3Min.hasVMax = true; c3Min.vmaxMv = 1200.0;
            c3Min.hasVMin = true; c3Min.vminMv = bv;
            // Even when VMax is valid and VMin is NaN/Inf/OOB, pre-validation MUST issue 0 EC writes!
            assert(applyVClampStatic(ec, c3Min).error == -ERANGE);
        }
        assert(ec.writeLog.empty());

        const double badVals2[4] = {kNan, kInf, kNegInf, kOverVClamp2};
        for (double bv : badVals2) {
            VClampStaticConfig c2;
            c2.isAmd = true; c2.hasVMax = true; c2.vmaxMv = 1300.0;
            c2.hasCoMitigator = true; c2.coMitigatorMv = bv;
            assert(applyVClampStatic(ec, c2).error == -ERANGE);
        }
        assert(ec.writeLog.empty());
    }

    // 2. applyVClampDynamic (both v_clamp2 & v_clamp3): NaN, +Inf, overflow -> -ERANGE & 0 EC writes
    {
        MockEc ec;
        const double badDyn[4] = {kNan, kInf, kNegInf, kOverVClamp2};
        for (double bv : badDyn) {
            VClampDynamicConfig d2;
            d2.isArlVClamp3 = false; d2.ceilLowMv = 1200.0; d2.ceilHighMv = bv;
            assert(applyVClampDynamic(ec, d2).error == -ERANGE);
        }
        VClampDynamicConfig d3;
        d3.isArlVClamp3 = true; d3.floorHighMv = kOverVClamp3;
        assert(applyVClampDynamic(ec, d3).error == -ERANGE);
        assert(ec.writeLog.empty());
    }

    // 3. applyAdlMbVoltages: NaN, +Inf, overflow on mcVddqMv & txVddqMv -> -ERANGE & 0 bus writes
    {
        MockEc ec;
        MockSmbus smb;
        MockVrm vrm;
        const double badVals[4] = {kNan, kInf, kNegInf, kOverVClamp2};
        for (double bv : badVals) {
            AdlMbVoltageEdits eMax;
            eMax.hasVcore = true; eMax.vcoreMv = 1250; // Valid VCore must NOT be written if MC VDDQ fails pre-check!
            eMax.hasMcVddq = true; eMax.mcVddqMv = bv;
            assert(applyAdlMbVoltages(AdlBoardKind::Maximus, ec, smb, vrm, eMax).error == -ERANGE);

            AdlMbVoltageEdits eTx;
            eTx.hasTxVddq = true; eTx.txVddqMv = bv;
            assert(applyAdlMbVoltages(AdlBoardKind::Maximus, ec, smb, vrm, eTx).error == -ERANGE);

            AdlMbVoltageEdits ePrime;
            ePrime.hasMcVddq = true; ePrime.mcVddqMv = bv;
            assert(applyAdlMbVoltages(AdlBoardKind::Prime, ec, smb, vrm, ePrime).error == -ERANGE);
        }
        assert(ec.writeLog.empty() && smb.log.empty() && vrm.writeLog.empty());
    }

    // 4. applyAm5Mb3Voltages (NaN mcVolt/tmc) & Clkgen9595::updateFodiv (div >= 256)
    {
        MockEc ec;
        MockSmbus smb;
        Am5Mb3VoltageEdits e3;
        e3.hasMcVolt = true; e3.mcVoltMv = kNan;
        assert(applyAm5Mb3Voltages(ec, smb, false, e3).error == -ERANGE);
        Am5Mb3VoltageEdits e3t;
        e3t.hasTmc = true; e3t.tmcMv = kInf;
        assert(applyAm5Mb3Voltages(ec, smb, false, e3t).error == -ERANGE);
        assert(ec.writeLog.empty() && smb.log.empty());

        smb.clkgen9595Mode = true;
        assert(Clkgen9595::updateFodiv(smb, 1.0f, S02aExecMode::SafeHardwareWrite).error == -ERANGE);
        assert(smb.log.empty());
    }

    // 5. resumeError propagation: initNuvotonSio exit_ef failure & applyNvlMbVcore wr.resumeError preservation
    {
        MockSioBus bus;
        bus.failExitEfErr = -EIO;
        std::uint16_t port = 0x9999u;
        S02aStatus sSio = initNuvotonSio(bus, port, S02aExecMode::SafeHardwareWrite);
        assert(sSio.resumeError == -EIO && sSio.error == -EIO && port == 0u);

        MockVrm v1356(R8VrmFamily::Vrm1356, 0x40u);
        v1356.resumeErrOnWriteWord = -ETIMEDOUT; // wr.error==0, wr.resumeError==-ETIMEDOUT; svid succeeds cleanly!
        S02aStatus sNvl = applyNvlMbVcore(v1356, 1300, false, true, S02aExecMode::SafeHardwareWrite);
        assert(v1356.svidLog.size() == 1u);
        assert(sNvl.resumeError == -ETIMEDOUT && sNvl.error == -ETIMEDOUT);

        MockVrm vB56(R8VrmFamily::Unknown, 0x40u);
        vB56.resumeErrOnWriteWord = -ETIMEDOUT;
        S02aStatus sOff = applyNvlMbVcore(vB56, 0, true, false, S02aExecMode::SafeHardwareWrite);
        assert(sOff.resumeError == -ETIMEDOUT && sOff.error == -ETIMEDOUT);
        S02aStatus sNonZero = applyNvlMbVcore(vB56, 1350, true, false, S02aExecMode::SafeHardwareWrite);
        assert(sNonZero.resumeError == -ETIMEDOUT && sNonZero.error == -ETIMEDOUT);
    }

    // 6. F-01 [HIGH UBSan] & F-07: NVL .vro bounds, exact row/col counts, size cap & apply pre-checks
    {
        NvlMbVroProfile out14;
        const std::string huge14 =
            "1e20,1e20,\n1,1,1,1,\n770,\n770,\n1,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n850,\n1250,\n";
        assert(parseNvlMbVroCsv(huge14, out14).error == -EINVAL);
        const std::string neg14 =
            "-5,1250,\n1,1,1,1,\n770,\n770,\n1,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n850,\n1250,\n";
        assert(parseNvlMbVroCsv(neg14, out14).error == -EINVAL);
        const std::string extraRow14 =
            "1100,1250,\n1,1,1,1,\n770,\n770,\n1,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n850,\n1250,\n999,\n";
        assert(parseNvlMbVroCsv(extraRow14, out14).error == -EINVAL);
        const std::string extraCol14 =
            "1100,1250,999,\n1,1,1,1,\n770,\n770,\n1,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n850,\n1250,\n";
        assert(parseNvlMbVroCsv(extraCol14, out14).error == -EINVAL);
        const std::string oversized(1024u * 1024u + 64u, '1');
        assert(parseNvlMbVroCsv(oversized, out14).error == -EINVAL);
        FanChannelSettings fanOut[7];
        assert(parseFanProfileCsv(oversized, fanOut).error == -EINVAL);

        NvlMb2VroProfile out11;
        const std::string bad11 =
            "1e20,1e20,\n1,1,1,1,\n770,\n-5,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n";
        assert(parseNvlMb2VroCsv(bad11, out11).error == -EINVAL);
        const std::string extraRow11 =
            "1100,1250,\n1,1,1,1,\n770,\n1,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n777,\n";
        assert(parseNvlMb2VroCsv(extraRow11, out11).error == -EINVAL);

        // Direct struct apply with 1e20 / negative / NaN MUST return -ERANGE with ZERO writes (no UBSan!)
        MockSmbus smb;
        MockVrm v1, v2;
        NvlMbVroProfile badP14;
        badP14.vcoreMv = 1e20;
        assert(applyNvlMbVroProfile(smb, v1, v2, false, false, badP14).error == -ERANGE);
        badP14.vcoreMv = 1250.0;
        badP14.vcoreLlRow4 = -5.0;
        assert(applyNvlMbVroProfile(smb, v1, v2, false, false, badP14).error == -ERANGE);
        NvlMb2VroProfile badP11;
        badP11.vcoreLlRow3 = -5.0;
        assert(applyNvlMb2VroProfile(smb, v1, badP11).error == -ERANGE);
        badP11.vcoreLlRow3 = 1.0;
        badP11.vcoreMv = kNan;
        assert(applyNvlMb2VroProfile(smb, v1, badP11).error == -ERANGE);
        assert(smb.log.empty() && v1.writeLog.empty() && v2.writeLog.empty());

        // D04-03 negative / NaN CO Mitigator in dynamic apply -> -ERANGE & 0 EC writes
        MockEc ec;
        VClampDynamicConfig badDynCo;
        badDynCo.isArlVClamp3 = false;
        badDynCo.writeCoMitigator = true;
        badDynCo.coMitigatorMv = -10.0;
        assert(applyVClampDynamic(ec, badDynCo).error == -ERANGE);
        badDynCo.coMitigatorMv = kNan;
        assert(applyVClampDynamic(ec, badDynCo).error == -ERANGE);
        assert(ec.writeLog.empty());
    }

    ++gTestsPassed;
}

} // namespace

int main() {
    testCatalogRegistryAndLaunchGates();
    testCluster1RawVrm();
    testCluster2AsusVrmClampLatch();
    testCluster3DosEdc();
    testCluster4FanControl();
    testCluster5IntelMb();
    testCluster6Am5AndClkgen9595();
    testExtendedRoundTripsAndFaults();
    testMutationGuards();
    testFloatBoundsAndResumePropagation();

    std::cout << "r84_s02a_core_test: ALL " << gTestsPassed << " TEST SUITES PASSED (28 classes, 23 actions, 25 LQ-* quirks)" << std::endl;
    return 0;
}
