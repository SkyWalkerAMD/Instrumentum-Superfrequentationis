// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s04b_xoc_pm_tools.h"
#include "bounded_json.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <deque>
#include <iostream>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;
using namespace octool::core::r84_s04b;

namespace {

bool approxEq(double a, double b, double eps = 1e-4) {
    return std::fabs(a - b) <= eps;
}

bool hasQuirk(const ActionStatus &st, const char *tag) {
    for (std::size_t i = 0; i < st.quirksTriggered.size(); ++i) {
        if (st.quirksTriggered[i] == tag) return true;
    }
    return false;
}

// ============================================================================
// Deterministic Mock Backend (Zero wall-clock sleep, zero live hardware)
// ============================================================================

class MockClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        delays.push_back(us);
        return 0;
    }
    std::vector<std::uint32_t> delays;
private:
    std::uint64_t now_ = 0;
};

struct MsrWriteRecord {
    unsigned cpu;
    std::uint32_t reg;
    std::uint64_t value;
};

struct OcmbScriptReply {
    unsigned busyPolls;
    std::uint8_t statusByte;
    std::uint32_t data;
    bool hangForever;
    OcmbScriptReply(unsigned bp = 0u, std::uint8_t st = 0u,
                    std::uint32_t d = 0u, bool hang = false)
        : busyPolls(bp), statusByte(st), data(d), hangForever(hang) {}
};

class MockBus final : public R8LowLevelBus {
public:
    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { ++ioOps; out = 0; return -ENOTSUP; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { ++ioOps; return -ENOTSUP; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { ++ecOps; out = 0; return -ENOTSUP; }
    int ecWrite(std::uint8_t, std::uint8_t) override { ++ecOps; return -ENOTSUP; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { ++memOps; out = 0; return -ENOTSUP; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { ++memOps; return -ENOTSUP; }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        ++pciOps;
        out = 0;
        return -ENOTSUP;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override {
        ++pciOps;
        return -ENOTSUP;
    }

    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        ++msrReads;
        msrReadRegs.push_back(reg);
        out = 0;
        if (reg == kMsrOcMailbox) {
            ++ocmbReads;
            if (activeOcmb_.hangForever) {
                out = (static_cast<std::uint64_t>(0x80000000u) << 32) | activeOcmb_.data;
                return 0;
            }
            if (activeBusyRemaining_ > 0u) {
                --activeBusyRemaining_;
                out = (static_cast<std::uint64_t>(0x80000000u) << 32) | activeOcmb_.data;
                return 0;
            }
            out = (static_cast<std::uint64_t>(activeOcmb_.statusByte) << 32) | activeOcmb_.data;
            return 0;
        }
        const auto it = msrs.find(std::make_pair(cpu, reg));
        if (it != msrs.end()) {
            out = it->second;
            return 0;
        }
        const auto it0 = msrs.find(std::make_pair(0u, reg));
        if (it0 != msrs.end()) {
            out = it0->second;
            return 0;
        }
        out = 0;
        return 0;
    }

    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        writes.push_back(MsrWriteRecord{cpu, reg, value});
        if (reg == kMsrOcMailbox) {
            ocmbWrites.push_back(MsrWriteRecord{cpu, reg, value});
            const std::uint32_t cmd = static_cast<std::uint32_t>(value >> 32);
            const std::uint32_t data = static_cast<std::uint32_t>(value & 0xffffffffu);
            if (!ocmbQueue.empty()) {
                activeOcmb_ = ocmbQueue.front();
                ocmbQueue.pop_front();
                activeBusyRemaining_ = activeOcmb_.busyPolls;
                return 0;
            }
            const auto it = ocmbByCmd.find(cmd);
            if (it != ocmbByCmd.end()) {
                activeOcmb_ = it->second;
                activeBusyRemaining_ = activeOcmb_.busyPolls;
                return 0;
            }
            // Default echo/OK reply
            activeOcmb_ = OcmbScriptReply();
            activeOcmb_.data = data;
            activeBusyRemaining_ = 0u;
            return 0;
        }
        msrs[std::make_pair(cpu, reg)] = value;
        return 0;
    }

    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        if (leaf == 0u) return cpuidLeaf0;
        if (leaf == 1u) return cpuidLeaf1;
        return CpuIdReply();
    }
    R8Clock &clock() override { return clk; }

    void setAmdCpuid() {
        cpuidLeaf0 = CpuIdReply();
        cpuidLeaf1 = CpuIdReply();
        cpuidLeaf0.error = 0;
        cpuidLeaf0.words[0] = 0x10u;
        cpuidLeaf0.words[1] = 0x68747541u; // "Auth"
        cpuidLeaf0.words[3] = 0x69746e65u; // "enti"
        cpuidLeaf0.words[2] = 0x444d4163u; // "cAMD"
    }

    void setIntelCpuid() {
        cpuidLeaf0 = CpuIdReply();
        cpuidLeaf1 = CpuIdReply();
        cpuidLeaf0.error = 0;
        cpuidLeaf0.words[0] = 0x20u;
        cpuidLeaf0.words[1] = 0x756e6547u; // "Genu"
        cpuidLeaf0.words[3] = 0x49656e69u; // "ineI"
        cpuidLeaf0.words[2] = 0x6c65746eu; // "ntel"
    }

    void setIntelCpuidLeaf1(std::uint32_t leaf1Eax) {
        setIntelCpuid();
        cpuidLeaf1.error = 0;
        cpuidLeaf1.words[0] = leaf1Eax;
    }

    void setMsr(unsigned cpu, std::uint32_t reg, std::uint64_t val) {
        msrs[std::make_pair(cpu, reg)] = val;
    }

    std::uint64_t getMsr(unsigned cpu, std::uint32_t reg) const {
        const auto it = msrs.find(std::make_pair(cpu, reg));
        return (it != msrs.end()) ? it->second : 0ULL;
    }

    unsigned totalNonCpuidOps() const {
        return msrReads + static_cast<unsigned>(writes.size()) + ioOps + ecOps + memOps + pciOps;
    }

    void resetTraces() {
        writes.clear();
        ocmbWrites.clear();
        msrReadRegs.clear();
        msrReads = 0u;
        ocmbReads = 0u;
        ioOps = 0u;
        ecOps = 0u;
        memOps = 0u;
        pciOps = 0u;
        clk.delays.clear();
    }

    MockClock clk;
    CpuIdReply cpuidLeaf0;
    CpuIdReply cpuidLeaf1;
    std::map<std::pair<unsigned, std::uint32_t>, std::uint64_t> msrs;
    std::vector<std::uint32_t> msrReadRegs;
    std::vector<MsrWriteRecord> writes;
    std::vector<MsrWriteRecord> ocmbWrites;
    unsigned msrReads = 0u;
    unsigned ocmbReads = 0u;
    unsigned ioOps = 0u;
    unsigned ecOps = 0u;
    unsigned memOps = 0u;
    unsigned pciOps = 0u;
    std::deque<OcmbScriptReply> ocmbQueue;
    std::map<std::uint32_t, OcmbScriptReply> ocmbByCmd;

private:
    OcmbScriptReply activeOcmb_;
    unsigned activeBusyRemaining_ = 0u;
};

class MockVrm final : public R8VrmController {
public:
    R8VrmFamily family() const override { return R8VrmFamily::Vrm1356; }
    std::uint8_t address() const override { return 0x20u; }
    int setLoopOrPage(std::uint8_t) override { return 0; }
    R8VrmTransferResult readWord(std::uint16_t reg) override {
        ++readCount;
        R8VrmTransferResult r;
        r.rawValue = regs[reg];
        return r;
    }
    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override {
        R8VrmTransferResult r;
        r.writeAttempted = true;
        r.rawValue = value;
        regs[reg] = value;
        writeHistory.push_back(std::make_pair(reg, value));
        return r;
    }
    R8VrmTransferResult readDword(std::uint16_t) override { return R8VrmTransferResult(); }
    R8VrmTransferResult writeDword(std::uint16_t, std::uint32_t) override { return R8VrmTransferResult(); }
    R8VrmTransferResult disableOcp(unsigned) override { return R8VrmTransferResult(); }
    R8VrmTransferResult writeSvidCmd(std::uint8_t, std::uint8_t, std::uint32_t) override {
        return R8VrmTransferResult();
    }

    unsigned readCount = 0u;
    std::map<std::uint16_t, std::uint16_t> regs;
    std::vector<std::pair<std::uint16_t, std::uint16_t> > writeHistory;
};

class MockSmbus final : public R8SmbusI2cTransport {
public:
    struct ByteWrite { std::uint8_t addr; std::uint8_t cmd; std::uint8_t val; };
    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *) override { return R8BusProbeStatus::Hit; }
    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, R8BusStatus *) override {
        ++readCount;
        const auto it = byteRegs.find(std::make_pair(address, command));
        out = (it != byteRegs.end()) ? it->second : 0u;
        return 0;
    }
    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, R8BusStatus *) override {
        byteRegs[std::make_pair(address, command)] = value;
        byteWrites.push_back(ByteWrite{address, command, value});
        return 0;
    }
    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *) override {
        ++readCount;
        out = 0u;
        return 0;
    }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *) override { return 0; }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                  std::uint8_t *, std::size_t, R8BusStatus *) override { return 0; }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                   const std::uint8_t *, std::size_t, R8BusStatus *) override { return 0; }
    int resetController() override { return 0; }

    unsigned readCount = 0u;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> byteRegs;
    std::vector<ByteWrite> byteWrites;
};

class MockProfileStore final : public ProfileStore {
public:
    int readBytes(const std::string &path, std::vector<std::uint8_t> &out) override {
        const auto it = files.find(path);
        if (it == files.end()) return -ENOENT;
        out = it->second;
        return 0;
    }
    int writeBytes(const std::string &path, const std::vector<std::uint8_t> &data) override {
        files[path] = data;
        lastWrittenPath = path;
        return 0;
    }
    std::map<std::string, std::vector<std::uint8_t> > files;
    std::string lastWrittenPath;
};

class MockPlatformEnv final : public PlatformEnv {
public:
    std::string motherboardName() const override { return mobo; }
    std::string cpuBrandString() const override { return brand; }
    bool isProcessRunning(const std::string &) const override { return false; }
    bool findWindowByName(const std::string &name) const override {
        foundQueries.push_back(name);
        return windowExists;
    }
    int sendHotkeyF7() override {
        ++f7Calls;
        return -ENOTSUP;
    }

    std::string mobo = "GENERIC_BOARD";
    std::string brand = "Intel Test CPU";
    bool windowExists = false;
    mutable std::vector<std::string> foundQueries;
    unsigned f7Calls = 0u;
};

class MockMemCfg final : public PlatformMemCfgSeam {
public:
    int setUfsMinMaxRatio(unsigned ccd, std::uint8_t minR, std::uint8_t maxR) override {
        ufsCalls.push_back(std::make_pair(ccd, std::make_pair(minR, maxR)));
        return 0;
    }
    int setOcTurboRatioLimits(bool isECore, unsigned ccd,
                              const std::vector<std::uint8_t> &ratios) override {
        const std::uint8_t firstRatio = ratios.empty() ? static_cast<std::uint8_t>(0u) : ratios[0];
        trlCalls.push_back(std::make_pair(isECore ? 1u : 0u, std::make_pair(ccd, firstRatio)));
        return 0;
    }
    int maxOutAllLimits() override {
        ++maxOutCalls;
        return 0;
    }
    int readPm1Telemetry(std::vector<double> &valuesOut) override {
        valuesOut = pm1Values;
        return 0;
    }
    int readNvlAdcRailMv(unsigned railIndex, double &mvOut) override {
        mvOut = (railIndex == 0u) ? adcRail0Mv : adcRail1Mv;
        return 0;
    }
    int readNvlAdcVftMv(std::vector<double> &perCoreMvOut) override {
        perCoreMvOut = adcVftMv;
        return 0;
    }
    int printGnrReportSections(
        std::vector<std::pair<std::string, std::string> > &sectionsOut) override {
        sectionsOut.clear();
        const auto &names = IntelReportUiTool::gnrSpReportSectionNames();
        for (std::size_t i = 0; i < names.size(); ++i) {
            sectionsOut.push_back(std::make_pair(std::string(names[i]), std::string("ok")));
        }
        return 0;
    }

    std::vector<std::pair<unsigned, std::pair<std::uint8_t, std::uint8_t> > > ufsCalls;
    std::vector<std::pair<unsigned, std::pair<unsigned, std::uint8_t> > > trlCalls;
    unsigned maxOutCalls = 0u;
    std::vector<double> pm1Values;
    double adcRail0Mv = 1125.0;
    double adcRail1Mv = 1140.0;
    std::vector<double> adcVftMv;
};

class MockWorkingIgcl final : public IgclAdapter {
public:
    std::uint32_t init() override { return kCtlResultSuccess; }
    std::uint32_t enumerateAndWaive(std::uint32_t &adapterCount) override {
        adapterCount = 1u;
        return kCtlResultSuccess;
    }
    std::uint32_t getProperties(IgclOcProps &out) override {
        out.supported = true;
        out.freqOffsetMin = -500.0;
        out.freqOffsetMax = 500.0;
        out.powerMin = 50.0;
        out.powerMax = 300.0;
        out.tempMin = 60.0;
        out.tempMax = 100.0;
        return kCtlResultSuccess;
    }
    std::uint32_t getState(IgclOcState &out) override {
        out = current;
        return kCtlResultSuccess;
    }
    std::uint32_t applyState(const IgclOcState &in, bool useLock) override {
        applied = in;
        appliedUseLock = useLock;
        current = in;
        ++applyCount;
        return kCtlResultSuccess;
    }
    void close() override { closed = true; }

    IgclOcState current;
    IgclOcState applied;
    bool appliedUseLock = false;
    unsigned applyCount = 0u;
    bool closed = false;
};

// ============================================================================
// Test Groups
// ============================================================================

void testCatalogAndActionRegistry() {
    const auto &cat = s04bClassCatalog();
    assert(cat.size() == 20u);

    // Compile-time ABI check matching board_panel.cpp::findR8PanelAction (`PanelActionTable (*)()`).
    using RegistryFn = PanelActionTable (*)();
    const RegistryFn regFn = &r84S04bActions;
    const PanelActionTable table = regFn();
    assert(table.entries != nullptr);
    assert(table.count == 16u);

    struct ExpectedAction { const char *board; const char *name; bool editable; };
    const ExpectedAction expected[16] = {
        {"z790",   "adl_xoc",           true},
        {"arl",    "arl_xoc",           true},
        {"global", "gnr_xoc",           true},
        {"nvl",    "nvl_xoc",           true},
        {"global", "intel_pm0",         false},
        {"global", "intel_pm2",         false},
        {"nvl",    "intel_pm3",         false},
        {"global", "intel_perfbias",    true},
        {"arl",    "arl_perf_bias",     true},
        {"global", "gnr_sp_perf_bias",  true},
        {"global", "intel_hgs",         true},
        {"global", "intel_perf_metric", false},
        {"global", "intel_hedt_window", true},
        {"global", "freq_valid",        true},
        {"global", "intel_report_ui",   false},
        {"global", "arc_oc",            true}
    };

    const std::map<std::string, std::string> nonEmptyEdits = {{"k", "v"}};
    for (std::size_t i = 0; i < 16u; ++i) {
        const PanelAction *hit = findPanelActionInTable(table, expected[i].board, expected[i].name);
        assert(hit != nullptr);
        assert(hit->editable == expected[i].editable);
        assert(hit->decode != nullptr);

        capture_json::Json obj;
        obj.kind = capture_json::Json::Object;
        BoardPanelResult res;
        hit->decode(obj, res, nullptr);
        assert(!res.fields.empty());
        assert(!res.detail.empty());

        // Read-only actions MUST reject non-empty edits!
        if (!expected[i].editable) {
            bool threw = false;
            try {
                BoardPanelResult editRes;
                hit->decode(obj, editRes, &nonEmptyEdits);
            } catch (const std::invalid_argument &) {
                threw = true;
            }
            assert(threw);
        }
    }

    // Confirm legacy unreachable "intel" board is NOT registered.
    assert(findPanelActionInTable(table, "intel", "arc_oc") == nullptr);

    // Verify specific action decode checks (arc_oc Q01 safe vs replay)
    {
        const PanelAction *arc = findPanelActionInTable(table, "global", "arc_oc");
        assert(arc != nullptr);
        capture_json::Json safeObj;
        safeObj.kind = capture_json::Json::Object;
        BoardPanelResult safeRes;
        arc->decode(safeObj, safeRes, nullptr);
        assert(safeRes.error == -ENODEV);
        assert(safeRes.fields[1].raw == "false");

        capture_json::Json replayObj;
        replayObj.kind = capture_json::Json::Object;
        capture_json::Json modeVal;
        modeVal.kind = capture_json::Json::String;
        modeVal.text = "replay";
        replayObj.members["mode"] = modeVal;
        BoardPanelResult replayRes;
        arc->decode(replayObj, replayRes, nullptr);
        assert(replayRes.error == -ENODEV);
        assert(replayRes.fields[1].raw == "true");
    }

    // Verify UBSan-safe bounds rejection in JSON decoders (negative / out-of-range numbers)
    const auto assertThrowsDecode = [&](const char *board, const char *name,
                                        const char *key, const char *numText) {
        const PanelAction *act = findPanelActionInTable(table, board, name);
        assert(act != nullptr);
        capture_json::Json obj;
        obj.kind = capture_json::Json::Object;
        capture_json::Json num;
        num.kind = capture_json::Json::Number;
        num.text = numText;
        obj.members[key] = num;
        bool threw = false;
        try {
            BoardPanelResult res;
            act->decode(obj, res, nullptr);
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        assert(threw);
    };
    assertThrowsDecode("nvl", "intel_pm3", "tick", "-1");
    assertThrowsDecode("nvl", "intel_pm3", "tick", "1e30");
    assertThrowsDecode("global", "intel_hgs", "row", "-1");
    assertThrowsDecode("global", "intel_hgs", "row", "12");
    assertThrowsDecode("global", "intel_hgs", "class", "4");
    assertThrowsDecode("global", "intel_hedt_window", "core_count", "0");
    assertThrowsDecode("global", "intel_hedt_window", "core_count", "-5");
    assertThrowsDecode("global", "intel_hedt_window", "pct_worst", "101");

    assert(findPanelActionInTable(table, "global", "nonexistent_panel") == nullptr);
}

void testMainWindowLaunchGuards() {
    MockBus bus;
    S04bLaunchContext amdCtx;
    amdCtx.isAmd = true;

    // Gated actions reject AMD
    assert(!evaluateS04bMainWindowLaunch(amdCtx, "Monitoring", &bus).allowed);
    assert(!evaluateS04bMainWindowLaunch(amdCtx, "Intel_Perf_Bais", &bus).allowed);
    assert(!evaluateS04bMainWindowLaunch(amdCtx, "HGS", &bus).allowed);
    assert(!evaluateS04bMainWindowLaunch(amdCtx, "Perf_Metrics", &bus).allowed);
    assert(!evaluateS04bMainWindowLaunch(amdCtx, "Freq_Validation", &bus).allowed);

    // Unconditional actions allow even when isAmd == true (matching MainWindow ELF)
    assert(evaluateS04bMainWindowLaunch(amdCtx, "Intel_HEDT", &bus).targetPanel == "intel_hedt_window");
    assert(evaluateS04bMainWindowLaunch(amdCtx, "CPU_Report", &bus).targetPanel == "intel_report_ui");
    assert(evaluateS04bMainWindowLaunch(amdCtx, "ARC_OC", &bus).targetPanel == "arc_oc");
    assert(evaluateS04bMainWindowLaunch(amdCtx, "ARC_OC", &bus).hiddenTier2);

    // Platform routing for Monitoring & Perf Bias
    S04bLaunchContext nvlCtx; nvlCtx.isNvl = true;
    S04bLaunchContext gnrCtx; gnrCtx.isGnrSp = true;
    S04bLaunchContext arlCtx; arlCtx.isArl = true;
    S04bLaunchContext baseCtx;

    assert(evaluateS04bMainWindowLaunch(nvlCtx, "Monitoring").targetPanel == "intel_pm3");
    assert(evaluateS04bMainWindowLaunch(gnrCtx, "Monitoring").targetPanel == "intel_pm2");
    assert(evaluateS04bMainWindowLaunch(baseCtx, "Monitoring").targetPanel == "intel_pm0");

    assert(evaluateS04bMainWindowLaunch(gnrCtx, "Intel_Perf_Bais").targetPanel == "gnr_sp_perf_bias");
    assert(evaluateS04bMainWindowLaunch(arlCtx, "Intel_Perf_Bais").targetPanel == "arl_perf_bias");
    assert(evaluateS04bMainWindowLaunch(baseCtx, "Intel_Perf_Bais").targetPanel == "intel_perfbias");

    // HGS gate via OCMB 0x80000026 status byte == 0
    OcmbScriptReply failHgs; failHgs.statusByte = 1u;
    bus.ocmbByCmd[0x80000026u] = failHgs;
    assert(!evaluateS04bMainWindowLaunch(baseCtx, "HGS", &bus).allowed);
    OcmbScriptReply okHgs; okHgs.statusByte = 0u;
    bus.ocmbByCmd[0x80000026u] = okHgs;
    assert(evaluateS04bMainWindowLaunch(baseCtx, "HGS", &bus).targetPanel == "intel_hgs");

    // Perf_Metrics gate via MSR 0x345 bit 15
    bus.setMsr(0u, kMsrPerfCapabilities, 0ULL);
    assert(!evaluateS04bMainWindowLaunch(baseCtx, "Perf_Metrics", &bus).allowed);
    bus.setMsr(0u, kMsrPerfCapabilities, 1ULL << 15);
    assert(evaluateS04bMainWindowLaunch(baseCtx, "Perf_Metrics", &bus).targetPanel == "intel_perf_metric");
}

void testSharedCodecsAndGranularHelper() {
    // OCMB VID codec (D08-BUG-3: exact ELF cvttsd2si truncation matching Wr_IVR_L2/SA & set_max_voltage_limit)
    const std::uint32_t vid1200 = encodeOcmbVid(1200);
    assert(vid1200 == 1228u); // int(1200 / 0.9766129) = 1228 (0x4cc)
    assert(encodeOcmbVid(1620) == 1658u); // int(1620 / 0.9766129) = 1658 (0x67a)
    assert(encodeOcmbVid(1300) == 1331u); // int(1300 / 0.9766129) = 1331 (0x533)
    assert(std::abs(decodeOcmbVid(vid1200) - 1200) <= 1);

    // EC-SMBus 0x22:1 codec (1800 mV base, 10 mV/step, bit 7 negative)
    std::uint8_t enc = 0u;
    assert(encodeEcSmbus1p8V(1800, enc) == 0 && enc == 0x00u);
    assert(encodeEcSmbus1p8V(1920, enc) == 0 && enc == 0x0cu);
    assert(decodeEcSmbus1p8V(0x0cu) == 1920);
    assert(encodeEcSmbus1p8V(1650, enc) == 0 && enc == 0x8fu);
    assert(decodeEcSmbus1p8V(0x8fu) == 1650);
    assert(encodeEcSmbus1p8V(4000, enc, ExecutionMode::SafeHardwareWrite) == -ERANGE);

    // CSWTCH.7390 step table
    assert(approxEq(granularStepSizeFromCode(0u), 100.0));
    assert(approxEq(granularStepSizeFromCode(1u), 100.0));
    assert(approxEq(granularStepSizeFromCode(2u), 50.0));
    assert(approxEq(granularStepSizeFromCode(3u), 33.33));
    assert(approxEq(granularStepSizeFromCode(4u), 25.0));
    assert(approxEq(granularStepSizeFromCode(5u), 100.0));
    assert(approxEq(granularStepSizeFromCode(6u), 16.67));
    assert(approxEq(granularStepSizeFromCode(7u), 100.0));

    // setGranularFrequencyMinus rounding & Q12 Safe vs Replay
    MockBus bus;
    OcmbScriptReply granGet; granGet.data = 6u; // 16.67 MHz step
    bus.ocmbByCmd[0x80000026u | (0x5u << 13)] = granGet;
    std::uint8_t steps = 0u;
    // 50.0 / 16.67 = 2.9994 -> frac=0.9994 -> 100*frac >= 50 -> rounds up to 3!
    ActionStatus stSafe = setGranularFrequencyMinus(
        bus, 0u, true, 0x5u, 50.0, ExecutionMode::SafeHardwareWrite, 200u, &steps);
    assert(stSafe.error == 0);
    assert(steps == 3u);
    assert(!hasQuirk(stSafe, "Q12"));
    assert(bus.ocmbReads >= 2u); // polled both GET and SET

    bus.resetTraces();
    ActionStatus stReplay = setGranularFrequencyMinus(
        bus, 0u, true, 0x5u, 50.0, ExecutionMode::FaithfulElfReplay, 200u, &steps);
    assert(stReplay.error == 0);
    assert(steps == 3u);
    assert(hasQuirk(stReplay, "Q12"));
    assert(bus.ocmbReads == 1u); // NO poll after 0x80000027 write in Replay!

    // Negative delta rejected in Safe mode; huge finite 1e30 clamps to 255 without UBSan float-cast-overflow
    ActionStatus stNeg = setGranularFrequencyMinus(bus, 0u, false, 0u, -10.0, ExecutionMode::SafeHardwareWrite);
    assert(stNeg.error == -EINVAL);
    std::uint8_t clampedSteps = 0u;
    ActionStatus stHuge = setGranularFrequencyMinus(
        bus, 0u, true, 0x5u, 1e30, ExecutionMode::SafeHardwareWrite, 200u, &clampedSteps);
    assert(stHuge.error == 0 && clampedSteps == 255u);

    // Rd_Core_Pll_Ratio_Voltage_New (MSR 0x196)
    bus.setMsr(2u, kMsrCorePllRatioVolt, (static_cast<std::uint64_t>(480u) << 16) | 300u);
    double freq = 0.0;
    int vid = 0;
    assert(rdCorePllRatioVoltageNew(bus, 2u, freq, vid) == 0);
    assert(approxEq(freq, 300.0 * 16.67));
    assert(vid == 1200); // 480 * 2.5
}

void testAdlXoc() {
    MockBus bus;
    MockVrm vrm6926;
    MockVrm vrm2940;
    MockProfileStore store;
    AdlXocController adl;

    AdlXocProfile initState;
    initState.pRatio = 55;
    initState.eRatio = 42;
    initState.ringRatio = 45;
    adl.setState(initState);

    // Boundary tests for patchit_in: must ONLY trigger when risky && temp==0 && vcore in (1250, 2049]
    vrm6926.regs[kVrmRegVcoreMv] = 1500u;
    adl.setXocRiskyChecked(false);
    assert(adl.patchitIn(bus, vrm6926, 0).error == 0 && !adl.patchActive());

    adl.setXocRiskyChecked(true);
    assert(adl.patchitIn(bus, vrm6926, 25).error == 0 && !adl.patchActive());

    vrm6926.regs[kVrmRegVcoreMv] = 1250u; // boundary: NOT > 1250
    assert(adl.patchitIn(bus, vrm6926, 0).error == 0 && !adl.patchActive());

    vrm6926.regs[kVrmRegVcoreMv] = 2050u; // boundary: NOT <= 2049
    assert(adl.patchitIn(bus, vrm6926, 0).error == 0 && !adl.patchActive());

    // Exact trigger case: risky=true, temp=0, vcore=1650 -> stepBigCoreRatio(+1) wraps with 2050mV + 100ms
    vrm6926.regs[kVrmRegVcoreMv] = 1650u;
    vrm6926.writeHistory.clear();
    bus.resetTraces();
    ActionStatus st = adl.stepBigCoreRatio(bus, vrm6926, +1, 0);
    assert(st.error == 0);
    assert(!adl.patchActive());
    assert(adl.state().pRatio == 56);
    assert(vrm6926.writeHistory.size() == 2u);
    assert(vrm6926.writeHistory[0].second == 2050u);
    assert(vrm6926.writeHistory[1].second == 1650u);
    assert(bus.clk.delays.size() == 2u);
    assert(bus.clk.delays[0] == 100000u && bus.clk.delays[1] == 100000u);
    assert(bus.getMsr(0u, kMsrTurboRatioLimit) == fillEightBytes(56u));

    // Small core & Ring steps
    assert(adl.stepSmallCoreRatio(bus, +2).error == 0 && adl.state().eRatio == 44);
    assert(bus.getMsr(0u, kMsrAtomTurboLimit) == fillEightBytes(44u));
    assert(adl.stepRingRatio(bus, +1).error == 0 && adl.state().ringRatio == 46);
    assert(bus.getMsr(0u, kMsrUncoreRatioLimit) == ((46ULL << 8) | 46ULL));

    // PB9 applyVoltages + IVR SA/L2 bit 20 override check + Safe-Mode bounds + 7-line profile.sav round-trip
    bus.resetTraces();
    AdlXocVoltages v;
    v.vcoreMv = 1420; v.applyVcore = true;
    v.vrm2940Mv = 1850; v.applyVrm2940 = true;
    v.ivrSaMv = 1280; v.applyIvrSa = true;
    v.ivrL2Mv = 1190; v.applyIvrL2 = true;
    assert(adl.applyVoltages(bus, vrm6926, vrm2940, v).error == 0);
    assert(vrm6926.regs[kVrmRegVcoreMv] == 1420u);
    assert(vrm2940.regs[kVrmRegAuxMv] == 1850u);

    // Verify raw ELF Wr_IVR_SA (0x38c640) & Wr_IVR_L2 (0x38c560) set Override bit 20 (0x00100000)!
    bool sawIvrSaBit20 = false;
    bool sawIvrL2Bit20 = false;
    for (std::size_t i = 0; i < bus.ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(bus.ocmbWrites[i].value >> 32);
        const std::uint32_t eax = static_cast<std::uint32_t>(bus.ocmbWrites[i].value & 0xffffffffu);
        if (cmd == 0x80000411u) {
            assert((eax & 0x00100000u) != 0u);
            sawIvrSaBit20 = true;
        }
        if (cmd == 0x80000511u) {
            assert((eax & 0x00100000u) != 0u);
            sawIvrL2Bit20 = true;
        }
    }
    assert(sawIvrSaBit20 && sawIvrL2Bit20);

    // Safe-Mode range bounds on ivrSaMv / ivrL2Mv (0 writes on rejection)
    bus.resetTraces();
    vrm6926.writeHistory.clear();
    AdlXocVoltages badIvr = v;
    badIvr.ivrSaMv = -50;
    assert(adl.applyVoltages(bus, vrm6926, vrm2940, badIvr).error == -ERANGE);
    assert(bus.ocmbWrites.empty() && vrm6926.writeHistory.empty());
    badIvr = v;
    badIvr.ivrL2Mv = 3500;
    assert(adl.applyVoltages(bus, vrm6926, vrm2940, badIvr).error == -ERANGE);
    assert(bus.ocmbWrites.empty() && vrm6926.writeHistory.empty());

    assert(adl.saveProfile(store, "profile.sav").error == 0);
    AdlXocController adl2;
    assert(adl2.loadProfile(store, "profile.sav", &bus, &vrm6926, &vrm2940).error == 0);
    assert(adl2.state().vcoreMv == 1420);
    assert(adl2.state().vrm2940Mv == 1850);
    assert(adl2.state().ivrSaMv == 1280);
    assert(adl2.state().ivrL2Mv == 1190);
    assert(adl2.state().pRatio == 56);
    assert(adl2.state().eRatio == 44);
    assert(adl2.state().ringRatio == 46);
}

void testArlXocAndQ04Fix() {
    MockBus bus;
    MockVrm vrm;
    MockSmbus smbus;
    MockProfileStore store;
    ArlXocController arl;

    vrm.regs[kVrmRegVcoreMv] = 1250u;
    OcmbScriptReply gran; gran.data = 6u; // 16.67 MHz
    bus.ocmbByCmd[0x80000026u] = gran;
    assert(arl.init(bus, vrm).error == 0);
    assert(approxEq(arl.granularStepMhz(), 16.67));

    // Hybrid topology: CPU 0,1 = P-cores; CPU 2,3 = E-cores
    std::vector<CoreDescriptor> cores(4);
    cores[0].cpuIndex = 0u; cores[0].isPCore = true;
    cores[1].cpuIndex = 1u; cores[1].isPCore = true;
    cores[2].cpuIndex = 2u; cores[2].isPCore = false;
    cores[3].cpuIndex = 3u; cores[3].isPCore = false;

    ArlXocVoltageInputs vin;
    vin.vcoreIn = "1320";
    vin.pcoreV = "1380";
    vin.ecoreV = "1160";
    vin.v1p8Cpu = "1930"; // (1930 - 1800) / 10 = +13 (0x0d)
    vin.ringV = "1210";

    // --- Q04 FIX PROOF (SafeHardwareWrite) ---
    bus.resetTraces();
    smbus.byteWrites.clear();
    ActionStatus safeSt = arl.applyVoltages(bus, vrm, smbus, cores, vin, ExecutionMode::SafeHardwareWrite);
    assert(safeSt.error == 0);
    assert(!hasQuirk(safeSt, "Q04"));
    assert(vrm.regs[kVrmRegVcoreMv] == 1320u);
    assert(smbus.byteWrites.size() == 1u);
    assert(smbus.byteWrites[0].addr == 0x22u && smbus.byteWrites[0].cmd == 0x01u && smbus.byteWrites[0].val == 0x0du);

    // Count OCMB 0x80000011 writes per CPU and verify exact VID encoded!
    std::map<unsigned, std::vector<int> > writtenMvByCpu;
    for (std::size_t i = 0; i < bus.ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(bus.ocmbWrites[i].value >> 32);
        if (cmd == 0x80000011u) {
            const std::uint32_t vid = static_cast<std::uint32_t>((bus.ocmbWrites[i].value >> 8) & 0xfffu);
            writtenMvByCpu[bus.ocmbWrites[i].cpu].push_back(decodeOcmbVid(vid));
        }
    }
    // P-cores (0,1) written ONCE with 1380 mV; E-cores (2,3) written ONCE with 1160 mV!
    assert(writtenMvByCpu[0u].size() == 1u && std::abs(writtenMvByCpu[0u][0] - 1380) <= 1);
    assert(writtenMvByCpu[1u].size() == 1u && std::abs(writtenMvByCpu[1u][0] - 1380) <= 1);
    assert(writtenMvByCpu[2u].size() == 1u && std::abs(writtenMvByCpu[2u][0] - 1160) <= 1);
    assert(writtenMvByCpu[3u].size() == 1u && std::abs(writtenMvByCpu[3u][0] - 1160) <= 1);

    // --- Q04 REPLAY PROOF (FaithfulElfReplay) ---
    bus.resetTraces();
    ActionStatus replaySt = arl.applyVoltages(bus, vrm, smbus, cores, vin, ExecutionMode::FaithfulElfReplay);
    assert(replaySt.error == 0);
    assert(hasQuirk(replaySt, "Q04"));
    std::map<unsigned, std::vector<int> > replayMvByCpu;
    for (std::size_t i = 0; i < bus.ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(bus.ocmbWrites[i].value >> 32);
        if (cmd == 0x80000011u) {
            const std::uint32_t vid = static_cast<std::uint32_t>((bus.ocmbWrites[i].value >> 8) & 0xfffu);
            replayMvByCpu[bus.ocmbWrites[i].cpu].push_back(decodeOcmbVid(vid));
        }
    }
    // ELF copy-paste bug: P-cores written TWICE with PCoreV (1380), E-cores NEVER written!
    assert(replayMvByCpu[0u].size() == 2u && std::abs(replayMvByCpu[0u][1] - 1380) <= 1);
    assert(replayMvByCpu[1u].size() == 2u && std::abs(replayMvByCpu[1u][1] - 1380) <= 1);
    assert(replayMvByCpu[2u].empty());
    assert(replayMvByCpu[3u].empty());

    // Negative EC-SMBus 0x22:1 test (1680 mV -> diff = -12 -> 0x8c)
    ArlXocVoltageInputs negEc;
    negEc.v1p8Cpu = "1680";
    smbus.byteWrites.clear();
    assert(arl.applyVoltages(bus, vrm, smbus, cores, negEc).error == 0);
    assert(smbus.byteWrites.size() == 1u && smbus.byteWrites[0].val == 0x8cu);

    // 8-line profile.sav round-trip
    ArlXocProfile prof = arl.state();
    prof.pRatio = 55.33;
    prof.eRatio = 45.50;
    prof.ringRatio = 42;
    arl.setState(prof);
    assert(arl.saveProfile(store, "arl.sav").error == 0);
    ArlXocController arl2;
    assert(arl2.loadProfile(store, "arl.sav").error == 0);
    assert(arl2.state().vcoreMv == 1320);
    assert(arl2.state().ecoreMv == 1160);
    assert(approxEq(arl2.state().pRatio, 55.33, 0.01));
    assert(arl2.state().ringRatio == 42);
}

void testGnrXocAndQ08Fix() {
    MockBus bus;
    MockVrm vrm;
    MockMemCfg memCfg;
    GnrXocController gnr;

    bool callbackFired = false;
    gnr.setXocSetCallback([&]() { callbackFired = true; });
    assert(gnr.init(bus, vrm).error == 0);
    assert(gnr.defaultConfig().maxVoltageMv == 1200);
    assert(gnr.defaultConfig().maxFreqMhz == 5500);
    assert(gnr.defaultConfig().minFreqMhz == 5400);

    // --- Q08 REGRESSION PROOF ---
    int br = 0;
    int err = 0;
    bool q08 = false;
    const double nanVal = std::numeric_limits<double>::quiet_NaN();

    // Safe mode rejects NaN with -EINVAL
    (void)GnrXocController::predictMinus110CR23Voltage(
        nanVal, 48.0, 1050.0, 100.0, 5500.0, 5800.0,
        ExecutionMode::SafeHardwareWrite, br, err, q08);
    assert(err == -EINVAL);

    // Safe mode reaches branch 1 (<=5500), branch 2 (5600..5800), AND branch 3 (>5800)!
    const double v1 = GnrXocController::predictMinus110CR23Voltage(
        5400.0, 48.0, 1050.0, 100.0, 5500.0, 5800.0,
        ExecutionMode::SafeHardwareWrite, br, err, q08);
    assert(err == 0 && br == 1 && !q08);
    const double exp1 = (0.243361436 * (5400.0 - 4800.0) - 86.7264035) + 1050.0;
    assert(approxEq(v1, exp1));

    const double v2 = GnrXocController::predictMinus110CR23Voltage(
        5700.0, 48.0, 1050.0, 100.0, 5500.0, 5800.0,
        ExecutionMode::SafeHardwareWrite, br, err, q08);
    assert(err == 0 && br == 2 && !q08);
    const double exp2 = (0.243361436 * (5700.0 - 4800.0) - 86.7264035) + 20.0 + 1050.0;
    assert(approxEq(v2, exp2));

    const double v3 = GnrXocController::predictMinus110CR23Voltage(
        6000.0, 48.0, 1050.0, 100.0, 5500.0, 5800.0,
        ExecutionMode::SafeHardwareWrite, br, err, q08);
    assert(err == 0 && br == 3 && !q08);
    const double df3 = 6000.0 - 4800.0;
    const double lin1_3 = 0.243361436 * df3 - 86.7264035;
    const double lin2_3 = 0.482749456 * df3 - 121.6181811;
    const double exp3 = 0.5 * (lin2_3 + lin1_3) + 1050.0 - 30.0;
    assert(approxEq(v3, exp3));

    // Replay mode reproduces ELF Q08 dead 3rd branch (6000 stays in branch 2; NaN hits branch 3)
    (void)GnrXocController::predictMinus110CR23Voltage(
        6000.0, 48.0, 1050.0, 100.0, 5500.0, 5800.0,
        ExecutionMode::FaithfulElfReplay, br, err, q08);
    assert(br == 2 && q08);

    const double vNan = GnrXocController::predictMinus110CR23Voltage(
        nanVal, 48.0, 1050.0, 100.0, 5500.0, 5800.0,
        ExecutionMode::FaithfulElfReplay, br, err, q08);
    assert(br == 3 && q08 && std::isnan(vNan));

    // Apply -110C R23 Predicted Config + xoc_set() signal emission
    std::vector<CoreDescriptor> cores(2);
    cores[0].cpuIndex = 0u; cores[0].fusedRatio = 48u; cores[0].fusedVidMv = 1000.0;
    cores[1].cpuIndex = 1u; cores[1].fusedRatio = 45u; cores[1].fusedVidMv = 1120.0;

    GnrXocR23Config cfg;
    cfg.maxVoltageMv = 1350;
    cfg.maxFreqMhz = 6000;
    cfg.minFreqMhz = 5200;
    const GnrXocR23Result r23 = gnr.applyMinus110CR23Config(bus, cores, cfg);
    assert(r23.status.error == 0);
    assert(r23.xocSetEmitted && callbackFired && gnr.xocSetEmitCount() == 1u);
    assert(r23.status.dialogTitle == "Write" && r23.status.dialogBody == "Applied!");
    assert(r23.selections.size() == 2u);
    assert(r23.selections[0].selectedRatio > r23.selections[1].selectedRatio);

    // PB9 manual VCore clamp <= 3000 mV + Safe-Mode bounds on perCoreMv / ringMv
    GnrXocManualVoltages mv;
    mv.vcoreMv = 3450; mv.applyVcore = true;
    mv.ringMv = 1100; mv.applyRing = true;
    assert(gnr.applyManualVoltages(bus, vrm, cores, mv).error == 0);
    assert(vrm.regs[kVrmRegVcoreMv] == 3000u);

    bus.resetTraces();
    vrm.writeHistory.clear();
    GnrXocManualVoltages badGnr;
    badGnr.vcoreMv = 1200; badGnr.applyVcore = true;
    badGnr.perCoreMv = -10; badGnr.applyPerCore = true;
    assert(gnr.applyManualVoltages(bus, vrm, cores, badGnr).error == -ERANGE);
    assert(bus.ocmbWrites.empty() && vrm.writeHistory.empty());
    badGnr.perCoreMv = 1200; badGnr.ringMv = 3200; badGnr.applyRing = true;
    assert(gnr.applyManualVoltages(bus, vrm, cores, badGnr).error == -ERANGE);
    assert(bus.ocmbWrites.empty() && vrm.writeHistory.empty());

    // Ring step invokes UFS seam
    assert(gnr.stepRingRatio(bus, memCfg, +1, 2u).error == 0);
    assert(memCfg.ufsCalls.size() == 2u);
}

void testNvlXocAll7R8Diffs() {
    MockBus bus;
    MockVrm vrm;
    MockSmbus smbus;
    MockMemCfg memCfg;
    MockProfileStore store;
    NvlXocController nvl;

    // Diff 1 & 2: Unified VRM_PARENT selection (0x16 -> 0x0b56, else 0x054c; vrm2971 removed)
    assert(NvlXocController::selectVrmParentId(0x16) == 0x0b56u);
    assert(NvlXocController::selectVrmParentId(0x00) == 0x054cu);
    assert(NvlXocController::selectVrmParentId(0x12) == 0x054cu);

    vrm.regs[kVrmRegVcoreMv] = 1380u;
    assert(nvl.init(bus, vrm, memCfg, 0x16).error == 0);
    assert(nvl.selectedVrmId() == 0x0b56u);
    assert(memCfg.maxOutCalls == 1u);
    int readVcore = 0;
    assert(nvl.refresh(vrm, readVcore).error == 0 && readVcore == 1380);

    // Diff 3 & 4: PB5/PB6 step Ring + update label_14 + CCD0/1 UFS
    NvlXocProfile initP = nvl.state();
    initP.ringRatio = 40;
    initP.pRatio = 54.0;
    initP.eRatio = 44.0;
    nvl.setState(initP);
    memCfg.ufsCalls.clear();
    assert(nvl.stepRingRatio(bus, memCfg, +1, 2u).error == 0);
    assert(nvl.label14Text() == "41");
    assert(memCfg.ufsCalls.size() == 2u);
    assert(nvl.stepRingRatio(bus, memCfg, -1, 2u).error == 0);
    assert(nvl.label14Text() == "40");

    // Diff 5 & 6: PB9 VCore clamp <= 2400 mV + rd_fused_pcratio(core)+1 when GET ratio==0
    //             + bit 20 override (0x100000) + status 0x12 automatic -10 mV stepdown!
    std::vector<CoreDescriptor> cores(2);
    cores[0].cpuIndex = 0u; cores[0].physId = 3u; cores[0].isPCore = true;  cores[0].fusedRatio = 57u;
    cores[1].cpuIndex = 1u; cores[1].physId = 9u; cores[1].isPCore = false; cores[1].fusedRatio = 46u;

    bus.resetTraces();
    bus.ocmbQueue.clear();
    // P-core 0: GET returns ratio byte == 0 -> must substitute fusedRatio+1 = 58!
    // SET #1 returns status 0x12 -> stepdown -10 mV!
    // SET #2 returns status 0x12 -> stepdown -10 mV!
    // SET #3 returns status 0x00 -> accepted!
    bus.ocmbQueue.push_back(OcmbScriptReply{0u, 0x00u, 0x00000000u, false}); // P0 GET
    bus.ocmbQueue.push_back(OcmbScriptReply{0u, 0x12u, 0x00000000u, false}); // P0 SET #1 (1350)
    bus.ocmbQueue.push_back(OcmbScriptReply{0u, 0x12u, 0x00000000u, false}); // P0 SET #2 (1340)
    bus.ocmbQueue.push_back(OcmbScriptReply{0u, 0x00u, 0x00000000u, false}); // P0 SET #3 (1330)
    // E-core 1: GET returns ratio byte == 45 (non-zero -> kept!), SET OK
    bus.ocmbQueue.push_back(OcmbScriptReply{0u, 0x00u, 0x0000002du, false}); // E1 GET
    bus.ocmbQueue.push_back(OcmbScriptReply{0u, 0x00u, 0x00000000u, false}); // E1 SET
    // Ring CCD0: GET=0, SET status 0x12 -> retry OK
    bus.ocmbQueue.push_back(OcmbScriptReply{0u, 0x00u, 0x00000028u, false}); // Ring0 GET
    bus.ocmbQueue.push_back(OcmbScriptReply{0u, 0x12u, 0x00000000u, false}); // Ring0 SET #1
    bus.ocmbQueue.push_back(OcmbScriptReply{0u, 0x00u, 0x00000000u, false}); // Ring0 SET #2
    // Ring CCD1: GET, SET OK
    bus.ocmbQueue.push_back(OcmbScriptReply{0u, 0x00u, 0x00000028u, false}); // Ring1 GET
    bus.ocmbQueue.push_back(OcmbScriptReply{0u, 0x00u, 0x00000000u, false}); // Ring1 SET

    NvlXocVoltageInputs vin;
    vin.vcoreIn = "2800"; // Must clamp to 2400 mV (0x960)!
    vin.pcoreV = "1350";
    vin.ecoreV = "1180";
    vin.v1p8Cpu = "1850";
    vin.ringV = "1200";

    ActionStatus st = nvl.applyVoltages(bus, vrm, smbus, cores, vin, 2u);
    assert(st.error == 0);
    assert(vrm.regs[kVrmRegVcoreMv] == 2400u); // Clamped <= 2400 mV!
    assert(nvl.lastStepdownRetries() == 3u);  // 2 on P0 + 1 on Ring CCD0

    // Verify P0 SET #1..#3 payloads carried fusedRatio+1 (58), bit 20 (0x100000), and stepped VID!
    std::vector<std::uint32_t> p0SetPayloads;
    for (std::size_t i = 0; i < bus.ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(bus.ocmbWrites[i].value >> 32);
        if (cmd == (0x80000011u | (3u << 13))) {
            p0SetPayloads.push_back(static_cast<std::uint32_t>(bus.ocmbWrites[i].value & 0xffffffffu));
        }
    }
    assert(p0SetPayloads.size() == 3u);
    for (std::size_t k = 0; k < 3u; ++k) {
        assert((p0SetPayloads[k] & 0xffu) == 58u);            // rd_fused_pcratio + 1!
        assert((p0SetPayloads[k] & 0x00100000u) != 0u);      // bit 20 override!
    }
    assert(std::abs(decodeOcmbVid((p0SetPayloads[0] >> 8) & 0xfffu) - 1350) <= 1);
    assert(std::abs(decodeOcmbVid((p0SetPayloads[1] >> 8) & 0xfffu) - 1340) <= 1);
    assert(std::abs(decodeOcmbVid((p0SetPayloads[2] >> 8) & 0xfffu) - 1330) <= 1);

    // Diff 7: PB7/PB8 8-line profile save & load (verifying pRatio & eRatio are applied to HW!)
    assert(nvl.saveProfile(store, "nvl.sav").error == 0);
    bus.resetTraces();
    memCfg.trlCalls.clear();
    memCfg.ufsCalls.clear();
    bus.setMsr(0u, kMsrTurboRatioLimit, 0ULL);
    bus.setMsr(0u, kMsrAtomTurboLimit, 0ULL);
    NvlXocController nvl2;
    assert(nvl2.loadProfile(store, "nvl.sav", bus, vrm, smbus, memCfg, cores, 2u).error == 0);
    assert(nvl2.state().vcoreMv == 2400);
    assert(nvl2.label14Text() == "40");
    // Raw ELF PB7 (0x691680): Wr1AD (pRatio=54), Wr650 (eRatio=44), 4x Set_OcTurboRatioLimits, 2x UFS
    assert(bus.getMsr(0u, kMsrTurboRatioLimit) == fillEightBytes(54u));
    assert(bus.getMsr(0u, kMsrAtomTurboLimit) == fillEightBytes(44u));
    assert(memCfg.trlCalls.size() == 4u);
    assert(memCfg.ufsCalls.size() == 2u);
    // Reject out-of-range loaded pRatio in SafeHardwareWrite (0 writes)
    const std::string badRatioSav = "1300\n1250\n1100\n1150\n1800\n150.00\n44.00\n40\n";
    store.files["nvl_bad_ratio.sav"] = std::vector<std::uint8_t>(badRatioSav.begin(), badRatioSav.end());
    bus.resetTraces();
    assert(nvl2.loadProfile(store, "nvl_bad_ratio.sav", bus, vrm, smbus, memCfg, cores, 2u).error == -ERANGE);
    assert(bus.writes.empty());
}

void testIntelPm0Pm2Pm3AndQ11Fix() {
    MockBus bus;
    MockMemCfg memCfg;
    MockPlatformEnv env;

    // --- intel_pm0 (1000 ms) ---
    assert(IntelPm0Monitor::kPollIntervalMs == 1000u);
    bus.setMsr(0u, kMsrUcodeRev, 0x00000129ULL << 32);
    bus.setMsr(0u, kMsrPkgEnergyStatus, 1000ULL);
    // Core 0: ratio 52 (0x34 << 8), VID 1250 mV -> edx = (1250 << 13) / 1000 = 10240
    bus.setMsr(0u, kMsrPerfStatus, (10240ULL << 32) | (52ULL << 8));
    bus.setMsr(0u, kMsrThermStatus, 35ULL << 16); // DTS = 100 - 35 = 65 C

    IntelPm0Monitor pm0;
    IntelPm0StaticSnapshot snap;
    assert(pm0.init(bus, false, snap).error == 0);
    assert(snap.ucodeRev == 0x129u);
    assert(pm0.timerActive());

    bus.setMsr(0u, kMsrPkgEnergyStatus, 2600ULL); // delta 1600 * 0.0625 = 100 W
    std::vector<CoreDescriptor> cores(2);
    cores[0].cpuIndex = 0u; cores[0].physId = 1u; cores[0].fusedRatio = 55u; cores[0].useLiveBclk = true;
    cores[1].cpuIndex = 1u; cores[1].physId = 2u; cores[1].fusedRatio = 50u; cores[1].useLiveBclk = false;
    bus.setMsr(1u, kMsrPerfStatus, (8192ULL << 32) | (48ULL << 8)); // 1000 mV, ratio 48
    bus.setMsr(1u, kMsrThermStatus, 40ULL << 16); // 60 C

    // BCLK 0.0 -> fallback 100.0
    const IntelPm0TickOutput t0 = pm0.tick(bus, cores, 0.0, 100, 0.0625, 120, 15);
    assert(t0.error == 0);
    assert(approxEq(t0.effectiveBclkMhz, 100.0));
    assert(approxEq(t0.packagePowerW, 100.0));
    assert(t0.cores.size() == 2u);
    assert(t0.cores[0].freqMhz == 5200 && t0.cores[0].dtsTempC == 65 && t0.cores[0].vidMv == 1250);
    assert(t0.preservedScrollV == 120 && t0.preservedScrollH == 15);
    assert(t0.formattedTable.find("Freq MHz") != std::string::npos);
    pm0.stop();
    assert(!pm0.timerActive());

    // --- intel_pm2 + workers + Q11 bounded OCMB polling fix ---
    memCfg.pm1Values = {100.0, 200.0, 300.0};
    IntelPm2Worker pm2w1;
    IntelPm2Worker2 pm2w2;
    IntelPm2Monitor pm2;
    const Pm1DoneEvent ev2 = pm2w1.runOnce(memCfg);
    assert(ev2.error == 0 && ev2.telemetryValues.size() == 3u);
    const PmCoreSampleBatch b2 = pm2w2.runOnce(bus, cores, 100.0, 100);
    assert(b2.error == 0 && b2.cores.size() == 2u);
    pm2.onPm3Done(b2);
    assert(pm2.restretchCount() == 1u);

    // Q11: Stalled OCMB 0x8000001c MUST hit finite 200-poll bound -> -ETIMEDOUT in Safe mode!
    bus.resetTraces();
    OcmbScriptReply hang; hang.hangForever = true;
    bus.ocmbByCmd[0x8000001cu] = hang;
    const Pm2DoneResult pm2Safe = pm2.onPm2Done(bus, cores, ev2, ExecutionMode::SafeHardwareWrite, 200u);
    assert(pm2Safe.status.error == -ETIMEDOUT);
    assert(bus.ocmbReads == 200u); // Exact finite bound!

    bus.resetTraces();
    const Pm2DoneResult pm2Replay = pm2.onPm2Done(bus, cores, ev2, ExecutionMode::FaithfulElfReplay, 200u);
    assert(pm2Replay.status.error == -ETIMEDOUT);
    assert(hasQuirk(pm2Replay.status, "Q11"));
    assert(bus.ocmbReads == 1000u); // Witnessed spin beyond 200 without hanging test!
    bus.ocmbByCmd.erase(0x8000001cu);

    // --- intel_pm3 + workers (R8 CHANGED: MSR 0x196 probe/fallback, VZEDC ADC, tick%15 200-iter 0x1c) ---
    // Core 0 has MSR 0x196 active (freq = 330 * 16.67 = 5501.1 MHz, vid = 500 * 2.5 = 1250 mV).
    // Core 1 has MSR 0x196 == 0 -> MUST fall back to MSR 0x198!
    bus.setMsr(0u, kMsrCorePllRatioVolt, (500ULL << 16) | 330ULL);
    bus.setMsr(1u, kMsrCorePllRatioVolt, 0ULL);
    OcmbScriptReply granC1; granC1.data = (2u << 8) | 4u; // 2 * 25 MHz = 50 MHz -> -0.50 ratio
    bus.ocmbByCmd[0x80000026u | (2u << 13)] = granC1;

    env.mobo = "ROG MAXIMUS VZEDC HERO";
    IntelPm3Monitor pm3;
    const Pm3InitResult p3Init = pm3.init(bus, cores, env, true);
    assert(p3Init.status.error == 0);
    assert(p3Init.pllFastPathFlag == 0x0101u && pm3.usesMsr196FastPath());
    assert(p3Init.adcPromptShown && p3Init.usingAdcReader);
    assert(p3Init.status.dialogTitle == "Question");
    assert(p3Init.status.dialogBody == "Voltage by VID or by ADC (Slower) ?");

    // Worker2: core 0 uses MSR 0x196 (useLiveBclk=true -> *101.0/100.0); core 1 falls back to MSR 0x198 (48 - 0.5 = 47.5)
    IntelPm3Worker2 pm3w2;
    const PmCoreSampleBatch b3 = pm3w2.runOnce(bus, cores, 101.0, 100, nullptr, false);
    assert(b3.error == 0 && b3.cores.size() == 2u);
    assert(b3.cores[0].usedMsr196);
    assert(approxEq(b3.cores[0].ratio, 330.0 * 16.67 / 100.0, 1e-3));
    assert(b3.cores[0].vidMv == 1250);
    assert(!b3.cores[1].usedMsr196); // MSR 0x198 fallback!
    assert(approxEq(b3.cores[1].ratio, 47.5, 1e-3));
    assert(b3.cores[1].freqMhz == 4750); // useLiveBclk == false -> * 100.0

    // ADC VFT override path
    memCfg.adcVftMv = {1211.0, 1188.0};
    const PmCoreSampleBatch b3Adc = pm3w2.runOnce(bus, cores, 100.0, 100, &memCfg, true);
    assert(b3Adc.cores[0].vidMv == 1211 && b3Adc.cores[1].vidMv == 1188);

    // onPm2Done: 2-CCD ADC injection at 0x25 & 0x26 + tick % 15 == 0 OCMB 0x1c polling!
    IntelPm3Worker pm3w1;
    const Pm1DoneEvent ev3 = pm3w1.runOnce(memCfg);
    for (unsigned t = 0u; t < 16u; ++t) {
        bus.resetTraces();
        const Pm3DoneResult dr = pm3.onPm2Done(bus, cores, ev3, &memCfg, 2u);
        assert(dr.status.error == 0);
        assert(dr.tickIndex == t);
        assert(dr.telemetryLabels.size() > 0x26u);
        assert(approxEq(dr.telemetryLabels[0x25u], 1125.0));
        assert(approxEq(dr.telemetryLabels[0x26u], 1140.0));
        if (t == 0u || t == 15u) {
            assert(dr.polledOcmb1cThisTick);
            assert(dr.ocmb1cValues.size() == 2u);
        } else {
            assert(!dr.polledOcmb1cThisTick);
            assert(bus.ocmbWrites.empty());
        }
    }

    // 1-CCD ADC injection at 0x1e + 200-iter timeout check on tick 30
    IntelPm3Monitor pm3Single;
    assert(pm3Single.init(bus, cores, env, true).usingAdcReader);
    bus.resetTraces();
    const Pm3DoneResult dr1 = pm3Single.onPm2Done(bus, cores, ev3, &memCfg, 1u);
    assert(dr1.status.error == 0 && approxEq(dr1.telemetryLabels[0x1eu], 1125.0));

    // Confirm 200-iter (0xc8) cap on pm3 OCMB 0x1c stall
    IntelPm3Monitor pm3Stall;
    assert(pm3Stall.init(bus, cores, env, false).status.error == 0);
    bus.resetTraces();
    bus.ocmbByCmd[0x8000001cu | (1u << 13)] = hang;
    const Pm3DoneResult drHang = pm3Stall.onPm2Done(bus, cores, ev3, nullptr, 1u);
    assert(drHang.status.error == -ETIMEDOUT);
    assert(bus.ocmbReads == 200u);
    bus.ocmbByCmd.erase(0x8000001cu | (1u << 13));
}

void testPerfBiasToolsAllPresets() {
    MockBus bus;
    const std::vector<unsigned> cpus = {0u, 1u, 2u, 3u};

    // --- 1. intel_perfbias (MSR 0x48 bit 1) ---
    bus.setMsr(0u, kMsrSpecCtrl, 0x05ULL); // bit 0 & bit 2 set, bit 1 clear
    bool en = true;
    assert(IntelPerfBiasTool::isEnabled(bus, 0u, en) == 0 && !en);

    bus.resetTraces();
    assert(IntelPerfBiasTool::apply(bus, cpus, true).error == 0);
    assert(bus.clk.delays.size() == 4u && bus.clk.delays[0] == 1000u);
    for (std::size_t i = 0; i < cpus.size(); ++i) {
        assert(bus.getMsr(cpus[i], kMsrSpecCtrl) == 0x07ULL); // bit 1 set, others preserved
    }
    assert(IntelPerfBiasTool::isEnabled(bus, 0u, en) == 0 && en);
    assert(IntelPerfBiasTool::apply(bus, cpus, false).error == 0);
    for (std::size_t i = 0; i < cpus.size(); ++i) {
        assert(bus.getMsr(cpus[i], kMsrSpecCtrl) == 0x05ULL);
    }

    // --- 2. arl_perf_bias (ALL 8 presets exact 64-bit MSR tables) ---
    std::vector<CoreDescriptor> arlCores(2);
    arlCores[0].cpuIndex = 0u; arlCores[0].isPCore = true;
    arlCores[1].cpuIndex = 1u; arlCores[1].isPCore = false;

    // Preset 0: GB bias
    assert(ArlPerfBiasTool::apply(bus, arlCores, ArlPerfBiasPreset::GbBias).error == 0);
    assert(bus.getMsr(0u, kMsrSpecCtrl) == 1ULL);
    assert(bus.getMsr(0u, kMsrPrefetchCtrl) == 0ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 0u) == 0x0000000000000004ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 1u) == 0x0000000018a00000ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 2u) == 0ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 3u) == 0ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 4u) == 0x05fffffffffffd98ULL);

    // Preset 1: R23 CB bias
    assert(ArlPerfBiasTool::apply(bus, arlCores, ArlPerfBiasPreset::R23CbBias).error == 0);
    assert(bus.getMsr(0u, kMsrSpecCtrl) == 3ULL);
    assert(bus.getMsr(0u, kMsrPrefetchCtrl) == 0x100ULL);
    assert(bus.getMsr(1u, kMsrPrefetchCtrl) == 0ULL);

    // Preset 2: 3D Mark
    assert(ArlPerfBiasTool::apply(bus, arlCores, ArlPerfBiasPreset::ThreeDMark).error == 0);
    assert(bus.getMsr(1u, kMsrPrefetchCtrl) == 0x88ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 0u) == 0x248837ea470906d0ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 1u) == 0x0000171121547800ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 2u) == 0x2800e2860cb2046cULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 3u) == 0x0001f9cc00000000ULL);

    // Preset 3: YCruncher 1B
    assert(ArlPerfBiasTool::apply(bus, arlCores, ArlPerfBiasPreset::YCruncher1B).error == 0);
    assert(bus.getMsr(1u, kMsrPrefetchCtrl) == 0x80ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 0u) == 0x208831aa470906c3ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 1u) == 0x0000171124d47800ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 2u) == 0x2800e2860cd0046cULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 3u) == 0x0001f9cc00000000ULL);

    // Preset 4: YCruncher 2.5B
    assert(ArlPerfBiasTool::apply(bus, arlCores, ArlPerfBiasPreset::YCruncher2_5B).error == 0);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 0u) == 0x0088374a470906c5ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 1u) == 0x0000171122147800ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 2u) == 0x2800e2860cd0046cULL);

    // Preset 5: R24 CB bias
    assert(ArlPerfBiasTool::apply(bus, arlCores, ArlPerfBiasPreset::R24CbBias).error == 0);
    assert(bus.getMsr(0u, kMsrPrefetchCtrl) == 1ULL && bus.getMsr(1u, kMsrPrefetchCtrl) == 1ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 0u) == 0x0800024000000008ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 1u) == 0x000000001dc00000ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 2u) == 0x00000000006c4000ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 3u) == 0x0000014000000000ULL);

    // Preset 6: 7Zip
    assert(ArlPerfBiasTool::apply(bus, arlCores, ArlPerfBiasPreset::SevenZip).error == 0);
    assert(bus.getMsr(0u, kMsrPrefetchCtrl) == 1ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 0u) == 0x1400064000000017ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 1u) == 0ULL);

    // Preset 7: Default
    assert(ArlPerfBiasTool::apply(bus, arlCores, ArlPerfBiasPreset::Default).error == 0);
    assert(bus.getMsr(0u, kMsrSpecCtrl) == 1ULL && bus.getMsr(0u, kMsrPrefetchCtrl) == 0ULL);
    assert(bus.getMsr(1u, kMsrPrefetchCtrl) == 0x80ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 0u) == 0x108837ea470906c4ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 1u) == 0x0000171122147800ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 2u) == 0x2800e2860cd0046cULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 3u) == 0x0001f9cc00000000ULL);
    assert(bus.getMsr(1u, kMsrAtomLlcTunerBase + 4u) == 0x05fffffffffffd98ULL);

    // --- 3. gnr_sp_perf_bias (ALL 8 presets + L1 0x10b + LLC 0x98 invalidation) ---
    unsigned flushCount = 0u;
    const auto flushCb = [&]() -> int { ++flushCount; return 0; };

    assert(GnrSpPerfBiasTool::presetMsrTable(GnrSpPerfBiasPreset::SevenZip).size() == 3u);
    assert(GnrSpPerfBiasTool::presetMsrTable(GnrSpPerfBiasPreset::SevenZip)[0].value ==
           GnrSpPerfBiasTool::presetMsrTable(GnrSpPerfBiasPreset::CbBias)[0].value);
    assert(GnrSpPerfBiasTool::presetMsrTable(GnrSpPerfBiasPreset::SevenZip)[2].value ==
           GnrSpPerfBiasTool::presetMsrTable(GnrSpPerfBiasPreset::CbBias)[2].value);
    assert(GnrSpPerfBiasTool::presetMsrTable(GnrSpPerfBiasPreset::GpuPi).size() == 2u);
    assert(GnrSpPerfBiasTool::presetMsrTable(GnrSpPerfBiasPreset::Default).size() == 2u);

    const GnrSpPerfBiasPreset allGnr[8] = {
        GnrSpPerfBiasPreset::GbBias, GnrSpPerfBiasPreset::CbBias,
        GnrSpPerfBiasPreset::YCruncher1B, GnrSpPerfBiasPreset::YCruncher2_5B,
        GnrSpPerfBiasPreset::GpuPi, GnrSpPerfBiasPreset::ThreeDMark,
        GnrSpPerfBiasPreset::SevenZip, GnrSpPerfBiasPreset::Default
    };
    const std::uint64_t expected1a9[8] = {
        0x84848483ULL, 0x84848484ULL, 0x848a8484ULL, 0x81848484ULL,
        0x84838b8aULL, 0x84848483ULL, 0x84848484ULL, 0x84848484ULL
    };
    for (std::size_t p = 0; p < 8u; ++p) {
        bus.setMsr(0u, kMsrInvalidateL1, 0x10ULL);
        bus.setMsr(1u, kMsrInvalidateL1, 0x20ULL);
        ActionStatus gst = GnrSpPerfBiasTool::apply(bus, {0u, 1u}, allGnr[p], flushCb);
        assert(gst.error == 0);
        assert(bus.getMsr(0u, kMsrGnrBias0x1a9) == expected1a9[p]);
        assert(bus.getMsr(1u, kMsrGnrBias0xcd) == 0ULL);
        assert(bus.getMsr(0u, kMsrInvalidateL1) == 0x11ULL); // |= 1 preserving bit 4
        assert(bus.getMsr(1u, kMsrInvalidateL1) == 0x21ULL);
        assert(bus.getMsr(0u, kMsrInvalidateLlc) == 0xffffffffffffffffULL);
        assert(bus.getMsr(1u, kMsrInvalidateLlc) == 0xffffffffffffffffULL);
    }
    assert(flushCount == 8u);
}

void testHgsPerfMetricHedtFreqValidReportArcOc() {
    MockBus bus;
    MockPlatformEnv env;
    MockProfileStore store;
    MockMemCfg memCfg;

    // --- 1. intel_hgs (OCMB 0x80000026/0x80000027 + Q11/Q12) ---
    OcmbScriptReply hgsReply; hgsReply.data = 0x00000503u; // perf=3, ee=5
    bus.ocmbByCmd[0x80000026u | (4u << 8) | (2u << 16)] = hgsReply;
    HgsRowValue hgsVal;
    assert(IntelHgsTool::readRow(bus, 4u, 2u, hgsVal).error == 0);
    assert(hgsVal.perfRaw == 3u && hgsVal.eeRaw == 5u && hgsVal.perfOverrideActive && hgsVal.eeOverrideActive);

    bus.resetTraces();
    HgsRowWrite hgsWr;
    hgsWr.row = 4u; hgsWr.cls = 2u; hgsWr.perfValue = 7u; hgsWr.eeValue = 9u;
    hgsWr.perfNoOverride = true; hgsWr.eeNoOverride = false;
    ActionStatus hSafe = IntelHgsTool::writeRow(bus, hgsWr, ExecutionMode::SafeHardwareWrite);
    assert(hSafe.error == 0 && !hasQuirk(hSafe, "Q12"));
    assert(bus.ocmbWrites.size() == 1u);
    assert(static_cast<std::uint32_t>(bus.ocmbWrites[0].value >> 32) == (0x80000027u | (4u << 8) | (2u << 16)));
    assert(static_cast<std::uint32_t>(bus.ocmbWrites[0].value & 0xffffffffu) == ((1u << 30) | (9u << 8) | 7u));
    assert(bus.ocmbReads == 1u); // Safe mode polls completion!

    bus.resetTraces();
    ActionStatus hReplay = IntelHgsTool::writeRow(bus, hgsWr, ExecutionMode::FaithfulElfReplay);
    assert(hReplay.error == 0 && hasQuirk(hReplay, "Q12") && bus.ocmbReads == 0u);

    // --- 2. intel_perf_metric (MSR 0x345/38f/38d/3f1/3f2/329 + Q09 fix) ---
    assert(IntelPerfMetricTool::kPollIntervalMs == 2000u);
    IntelPerfMetricTool pmTool;
    const std::vector<unsigned> pmCpus = {0u, 1u};
    bus.setMsr(0u, kMsrPerfGlobalCtrl, 0ULL);
    bus.setMsr(0u, kMsrFixedCtrCtrl, 0ULL);
    bus.setMsr(0u, kMsrPebsEnable, 0ULL);
    bus.setMsr(0u, kMsrPebsDataCfg, 0ULL);
    assert(pmTool.enableCounters(bus, pmCpus).error == 0);
    assert(bus.getMsr(0u, kMsrPerfGlobalCtrl) == ((0x0001000fULL << 32) | 0x000000ffULL));
    assert(bus.getMsr(0u, kMsrFixedCtrCtrl) == ((0x00001111ULL << 32) | 0x0000bfffULL));
    assert(bus.getMsr(0u, kMsrPebsEnable) == ((0x0000000fULL << 32) | 0x000000ffULL));
    assert(bus.getMsr(0u, kMsrPebsDataCfg) == 0x1f00000fULL);

    // MSR 0x329 raw bytes: b0=255 (100%), b1=51 (20%), b7=102 (40%)
    const std::uint64_t m329 = 255ULL | (51ULL << 8) | (102ULL << 56);
    bus.setMsr(0u, kMsrPerfMetrics, m329);
    bus.setMsr(1u, kMsrPerfMetrics, m329);

    // Q09 FIX PROOF (SafeHardwareWrite)
    const PerfMetricSnapshot sSafe = pmTool.sample(bus, pmCpus, ExecutionMode::SafeHardwareWrite);
    assert(sSafe.status.error == 0 && !hasQuirk(sSafe.status, "Q09"));
    assert(sSafe.columnHeaders[0] == "Retiring%");
    assert(sSafe.columnHeaders[7] == "Memory_Bound%");
    assert(approxEq(sSafe.overallValues[0], 100.0, 1e-2));
    assert(approxEq(sSafe.overallValues[1], 20.0, 1e-2));
    assert(approxEq(sSafe.overallValues[7], 40.0, 1e-2));
    assert(pmTool.sampleCount() == 1u);
    assert(pmTool.clearStats(ExecutionMode::SafeHardwareWrite).error == 0);
    assert(pmTool.sampleCount() == 0u); // Clear Stats works in Safe mode!

    // Q09 REPLAY PROOF (FaithfulElfReplay): R10-D0708-18 exact ELF 0x8d64f0 math:
    // cols 0..3 SUM across CPUs (255+255=510, 51+51=102); cols 4..7 truncated AVG ((102+102)/2=102)!
    const PerfMetricSnapshot sRep = pmTool.sample(bus, pmCpus, ExecutionMode::FaithfulElfReplay);
    assert(sRep.status.error == 0 && hasQuirk(sRep.status, "Q09"));
    assert(sRep.columnHeaders[0] == "Mem_Bound");
    assert(sRep.columnHeaders[7] == "Utilized%");
    assert(approxEq(sRep.overallValues[0], 510.0)); // cols 0..3 SUM across 2 CPUs!
    assert(approxEq(sRep.overallValues[1], 102.0));
    assert(approxEq(sRep.overallValues[7], 102.0)); // cols 4..7 AVG!
    assert(pmTool.sampleCount() == 1u);
    assert(hasQuirk(pmTool.clearStats(ExecutionMode::FaithfulElfReplay), "Q09"));
    assert(pmTool.sampleCount() == 1u); // Replay no-op!

    assert(pmTool.disableCounters(bus, pmCpus).error == 0);
    assert(bus.getMsr(0u, kMsrPerfGlobalCtrl) == 0ULL);
    assert(bus.getMsr(0u, kMsrFixedCtrCtrl) == 0ULL);
    assert(bus.getMsr(0u, kMsrPebsEnable) == 0ULL);
    assert(bus.getMsr(0u, kMsrPebsDataCfg) == 0ULL);

    // --- 3. intel_hedt_window (Linear/Mid Skew + Ratio Skew + Q14/Q15/Q16) ---
    std::vector<CoreDescriptor> hedtCores(4);
    hedtCores[0].cpuIndex = 0u; hedtCores[0].fusedVidMv = 1000.0; // best
    hedtCores[1].cpuIndex = 1u; hedtCores[1].fusedVidMv = 1050.0;
    hedtCores[2].cpuIndex = 2u; hedtCores[2].fusedVidMv = 1100.0;
    hedtCores[3].cpuIndex = 3u; hedtCores[3].fusedVidMv = 1200.0; // max_vid

    // Invalid targets (negative, > 3000 mV, huge finite 1e30)
    assert(IntelHedtWindowTool::applyVoltageSkew(bus, hedtCores, -5.0, HedtVoltageSkewMode::NormalLinearSkew).status.error == -EINVAL);
    assert(IntelHedtWindowTool::applyVoltageSkew(bus, hedtCores, 3001.0, HedtVoltageSkewMode::NormalLinearSkew).status.error == -EINVAL);
    assert(IntelHedtWindowTool::applyVoltageSkew(bus, hedtCores, 1e30, HedtVoltageSkewMode::ConservativeMidSkew).status.error == -EINVAL);

    // Linear Skew: target 1200 -> core0 = 1000 < 1195 -> +5 = 1005; core3 = 1200 -> no bump
    const HedtVoltageSkewResult linRes = IntelHedtWindowTool::applyVoltageSkew(
        bus, hedtCores, 1200.0, HedtVoltageSkewMode::NormalLinearSkew, ExecutionMode::SafeHardwareWrite);
    assert(linRes.status.error == 0 && linRes.status.dialogTitle == "Status");
    assert(approxEq(linRes.computedVoltagesMv[0], 1005.0));
    assert(approxEq(linRes.computedVoltagesMv[3], 1200.0));

    // Mid Skew: target 1200 -> core0 lin = 1000, + (1200-1000)/2 = 1100
    const HedtVoltageSkewResult midRes = IntelHedtWindowTool::applyVoltageSkew(
        bus, hedtCores, 1200.0, HedtVoltageSkewMode::ConservativeMidSkew, ExecutionMode::FaithfulElfReplay);
    assert(midRes.status.error == 0 && midRes.status.dialogTitle == "Satus"); // Q14 ELF typo
    assert(approxEq(midRes.computedVoltagesMv[0], 1100.0));

    // Ratio Skew: 25% worst out of 4 cores -> k = 3 best get 55, 1 worst gets 54
    const HedtRatioSkewResult rSafe = IntelHedtWindowTool::applyRatioSkew(
        bus, hedtCores, 55u, 25, ExecutionMode::SafeHardwareWrite);
    assert(rSafe.status.error == 0 && rSafe.bestCoreCount == 3u);
    assert(rSafe.perCoreRatios[0] == 55u && rSafe.perCoreRatios[3] == 54u);
    assert(rSafe.maxRatioPcWrites[3] == 54u); // Fixed Q15!

    const HedtRatioSkewResult rRep = IntelHedtWindowTool::applyRatioSkew(
        bus, hedtCores, 55u, 25, ExecutionMode::FaithfulElfReplay);
    assert(rRep.status.error == 0 && hasQuirk(rRep.status, "Q15") && rRep.status.dialogTitle == "Satus");
    assert(rRep.maxRatioPcWrites[3] == 55u); // Replays Q15!

    assert(IntelHedtWindowTool::startHotkeyLoop(true, ExecutionMode::SafeHardwareWrite).error == -ENOTSUP);
    assert(IntelHedtWindowTool::startHotkeyLoop(true, ExecutionMode::FaithfulElfReplay).error == 0);

    // --- 4. freq_valid (Q02 SIGSEGV fix + exact delays + MSR 0x19a restore) ---
    bus.setMsr(0u, kMsrTurboRatioLimit, fillEightBytes(52u));
    bus.setMsr(0u, kMsrTurboRatioLimit1, fillEightBytes(50u));
    bus.setMsr(0u, kMsrAtomTurboLimit, fillEightBytes(41u));
    bus.setMsr(0u, kMsrClockModulation, 0x000000ffULL);
    bus.setMsr(1u, kMsrClockModulation, 0x0000001fULL);

    FreqValidTool fv;
    assert(fv.init(bus, {0u, 1u}).error == 0 && fv.initialized());
    bus.resetTraces();
    env.foundQueries.clear();
    env.windowExists = false;
    FreqValidRequest fvr;
    fvr.targetCpuIndex = 0u; fvr.baseRatio = 30u; fvr.validationRatio = 62u; fvr.isHybrid = true;

    // Q02 FIX PROOF: SafeHardwareWrite calls injected PlatformEnv::findWindowByName cleanly!
    ActionStatus fvSafe = fv.applyValidation(bus, env, fvr, ExecutionMode::SafeHardwareWrite);
    assert(fvSafe.error == 0 && !hasQuirk(fvSafe, "Q02"));
    assert(env.foundQueries.size() == 1u && env.foundQueries[0] == "cpuz_x64.exe");
    assert(!fv.lastWindowFound());
    assert(bus.clk.delays.size() == 4u);
    assert(bus.clk.delays[0] == 3100000u && bus.clk.delays[1] == 10000u &&
           bus.clk.delays[2] == 1000000u && bus.clk.delays[3] == 3000100u);
    assert(bus.getMsr(0u, kMsrAtomTurboLimit) == fillEightBytes(20u));
    assert(bus.getMsr(0u, kMsrTurboRatioLimit) == fillEightBytes(30u));

    // Q02 REPLAY PROOF: records UbFallthroughStub quirk without crashing
    ActionStatus fvRep = fv.applyValidation(bus, env, fvr, ExecutionMode::FaithfulElfReplay);
    assert(fvRep.error == 0 && hasQuirk(fvRep, "Q02"));

    // closeRestore: restores 1AD/1AE/650 and clears MSR 0x19a bits 0,1,4 (0x13)
    assert(fv.closeRestore(bus, {0u, 1u}, true).error == 0);
    assert(bus.getMsr(0u, kMsrTurboRatioLimit) == fillEightBytes(52u));
    assert(bus.getMsr(0u, kMsrTurboRatioLimit1) == fillEightBytes(50u));
    assert(bus.getMsr(0u, kMsrAtomTurboLimit) == fillEightBytes(41u));
    assert(bus.getMsr(0u, kMsrClockModulation) == (0x000000ffULL & ~0x13ULL)); // 0xec
    assert(bus.getMsr(1u, kMsrClockModulation) == (0x0000001fULL & ~0x13ULL)); // 0x0c

    // --- 5. intel_report_ui (16 OC concerns + 15 GNR-SP sections + Q20 save) ---
    IntelReportInputs cleanIn;
    cleanIn.cpuBrand = "Intel Xeon Test";
    cleanIn.motherboard = "TEST_MB";
    assert(IntelReportUiTool::generateReport(cleanIn, nullptr).concerns.empty());

    IntelReportInputs badIn;
    badIn.isGnrSp = true;
    badIn.vrVoltLimitMv = 1400;
    badIn.pl1Maxed = false;
    badIn.pl2Maxed = false;
    badIn.tauMaxed = false;
    badIn.iccmaxDisabled = false;
    badIn.iccmaxMaxed = false;
    badIn.hwGuidedSchEnabled = false;
    badIn.rthDisabled = false;
    badIn.dynamicMemEnabled = false;
    badIn.vrIccmaxMaxed = false;
    badIn.vrFastIccmaxMaxed = false;
    badIn.vrTdcEnabled = true;
    badIn.pppOverride = false;
    badIn.eeTurboDisabled = false;
    badIn.ringEeDisabled = false;
    badIn.iaCepDisabled = false;
    const IntelReportOutput rep = IntelReportUiTool::generateReport(badIn, &memCfg);
    assert(rep.status.error == 0);
    assert(rep.concerns.size() == 16u);
    assert(rep.gnrSectionNames.size() == 15u);
    assert(rep.fullReportText.find("OC Concerns") != std::string::npos);
    assert(rep.fullReportText.find("print_pcu") != std::string::npos);

    assert(IntelReportUiTool::saveReport(store, rep.fullReportText, "custom/out.txt",
                                         ExecutionMode::SafeHardwareWrite).error == 0);
    assert(store.lastWrittenPath == "custom/out.txt");
    ActionStatus repSaveQ20 = IntelReportUiTool::saveReport(
        store, rep.fullReportText, "custom/out.txt", ExecutionMode::FaithfulElfReplay);
    assert(repSaveQ20.error == 0 && hasQuirk(repSaveQ20, "Q20") && store.lastWrittenPath == "report.txt");

    // --- 6. arc_oc (Q01 exit(0) -> -ENODEV fix + mock IGCL *1000.0 scaling) ---
    LinuxStubIgclAdapter linuxStub;
    ArcOcTool arc;

    // Q01 FIX PROOF (SafeHardwareWrite): clean -ENODEV, fatalExitRequested == false!
    ActionStatus arcSafe = arc.init(linuxStub, ExecutionMode::SafeHardwareWrite);
    assert(arcSafe.error == -ENODEV);
    assert(!arcSafe.fatalExitRequested);
    assert(!hasQuirk(arcSafe, "Q01"));
    assert(arcSafe.dialogTitle == "Error" && arcSafe.dialogBody == "No Device!");
    assert(arc.lastIgclResult() == kCtlResultErrorLoad); // 0x40000026
    assert(!arc.initialized());

    // Q01 REPLAY PROOF (FaithfulElfReplay): witnesses exit(0) without terminating process!
    ActionStatus arcReplay = arc.init(linuxStub, ExecutionMode::FaithfulElfReplay);
    assert(arcReplay.error == -ENODEV);
    assert(arcReplay.fatalExitRequested && arcReplay.fatalExitCode == 0);
    assert(hasQuirk(arcReplay, "Q01"));

    // Working IGCL adapter full lifecycle + *1000.0 Lock Volt & Power scaling
    MockWorkingIgcl goodIgcl;
    assert(arc.init(goodIgcl, ExecutionMode::SafeHardwareWrite).error == 0);
    assert(arc.initialized() && arc.adapterCount() == 1u);

    ArcOcApplyRequest aReq;
    aReq.freqOffsetMhz = 150.0;
    aReq.voltOffsetV = 0.050;
    aReq.lockFreqMhz = 2650.0;
    aReq.lockVoltV = 1.075;
    aReq.powerLimitW = 225.5;
    aReq.tempLimitC = 88.0;
    aReq.useLock = true;
    ActionStatus aApply = arc.apply(goodIgcl, aReq, ExecutionMode::SafeHardwareWrite);
    assert(aApply.error == 0 && aApply.dialogTitle == "Apply" && aApply.dialogBody == "Applied!");
    assert(goodIgcl.applyCount == 1u && goodIgcl.appliedUseLock);
    assert(approxEq(goodIgcl.applied.lockVoltMvScaled, 1075.0));
    assert(approxEq(goodIgcl.applied.powerLimitMwScaled, 225500.0));

    // Reject NaN in Safe mode
    ArcOcApplyRequest badReq = aReq;
    badReq.powerLimitW = std::numeric_limits<double>::quiet_NaN();
    assert(arc.apply(goodIgcl, badReq, ExecutionMode::SafeHardwareWrite).error == -EINVAL);

    std::string summary;
    assert(arc.refresh(goodIgcl, summary).error == 0);
    assert(summary.find("225.5W") != std::string::npos);

    arc.close(goodIgcl);
    assert(goodIgcl.closed && !arc.initialized());
    assert(arc.apply(goodIgcl, aReq).error == -ENODEV);
    assert(arc.refresh(goodIgcl, summary).error == -ENODEV);
}

void testExtendedStepAndBoundaryPaths() {
    MockBus bus;
    MockVrm vrm;
    MockSmbus smbus;
    MockMemCfg memCfg;
    MockProfileStore store;

    // 1. ARL XOC stepBigCoreRatio / stepSmallCoreRatio / stepRingRatio (0x20300 fallback) + malformed .sav
    ArlXocController arl;
    OcmbScriptReply gran; gran.data = 6u; // 16.67 MHz
    bus.ocmbByCmd[0x80000026u] = gran;
    vrm.regs[kVrmRegVcoreMv] = 1200u;
    assert(arl.init(bus, vrm).error == 0);
    ArlXocProfile ap = arl.state();
    ap.pRatio = 55.0; ap.eRatio = 44.0; ap.ringRatio = 40;
    arl.setState(ap);

    std::vector<CoreDescriptor> cores(2);
    cores[0].cpuIndex = 0u; cores[0].physId = 4u; cores[0].isPCore = true;  cores[0].fusedRatio = 55u;
    cores[1].cpuIndex = 1u; cores[1].physId = 7u; cores[1].isPCore = false; cores[1].fusedRatio = 44u;

    assert(arl.stepBigCoreRatio(bus, cores, +1).error == 0);
    assert(arl.state().pRatio > 55.1 && arl.state().pRatio < 55.2);
    assert(arl.stepSmallCoreRatio(bus, +1).error == 0 && approxEq(arl.state().eRatio, 45.0));

    // Ring GET returns 0 -> must apply 0x20300 fallback template!
    bus.resetTraces();
    bus.ocmbQueue.push_back(OcmbScriptReply(0u, 0u, 0u, false));
    bus.ocmbQueue.push_back(OcmbScriptReply(0u, 0u, 0u, false));
    assert(arl.stepRingRatio(bus, +1).error == 0 && arl.state().ringRatio == 41);
    assert(bus.ocmbWrites.size() == 2u);
    assert((static_cast<std::uint32_t>(bus.ocmbWrites[1].value & 0xffffffffu) & 0xffffff00u) == 0x00020300u);

    store.files["bad_arl.sav"] = std::vector<std::uint8_t>{'1', '\n', '2', '\n'};
    assert(arl.loadProfile(store, "bad_arl.sav").error == -EINVAL);

    // 2. NVL XOC stepPCoreRatio / stepECoreRatio (0x400000 fallback + TRL CCD0/1) + status 0x12 exhaustion
    NvlXocController nvl;
    assert(nvl.init(bus, vrm, memCfg, 0x00).error == 0);
    assert(nvl.selectedVrmId() == 0x054cu);
    NvlXocProfile np = nvl.state();
    np.pRatio = 55.0; np.eRatio = 45.0; np.ringRatio = 40;
    nvl.setState(np);
    memCfg.trlCalls.clear();
    assert(nvl.stepPCoreRatio(bus, memCfg, cores, +1, 2u).error == 0);
    assert(nvl.stepECoreRatio(bus, memCfg, cores, +1, 2u).error == 0);
    assert(memCfg.trlCalls.size() == 4u); // 2 CCDs for P + 2 CCDs for E

    // Status 0x12 persistent rejection drains voltage down to <= 10 mV and returns -EIO safely
    bus.ocmbQueue.clear();
    bus.ocmbQueue.push_back(OcmbScriptReply(0u, 0u, 0x32u, false)); // GET
    for (int k = 0; k < 5; ++k) {
        bus.ocmbQueue.push_back(OcmbScriptReply(0u, 0x12u, 0u, false)); // persistent 0x12
    }
    NvlXocVoltageInputs lowVin;
    lowVin.pcoreV = "25"; // 25 -> 15 -> 5 (<= 10 -> -EIO)
    assert(nvl.applyVoltages(bus, vrm, smbus, cores, lowVin, 1u).error == -EIO);
    bus.ocmbQueue.clear();

    // 3. ARL Perf Bias P-core-only (no E-cores) fallback + GNR XOC negative checks
    std::vector<CoreDescriptor> pOnly(1);
    pOnly[0].cpuIndex = 0u; pOnly[0].isPCore = true;
    assert(ArlPerfBiasTool::apply(bus, pOnly, ArlPerfBiasPreset::R23CbBias).error == 0);
    assert(bus.getMsr(0u, kMsrPrefetchCtrl) == 0x100ULL);

    GnrXocController gnr;
    assert(gnr.stepCoreRatio(bus, cores, +1).error == 0);
    GnrXocR23Config badCfg;
    badCfg.minFreqMhz = 5600; badCfg.maxFreqMhz = 5400;
    assert(gnr.applyMinus110CR23Config(bus, cores, badCfg).status.error == -EINVAL);
    badCfg.minFreqMhz = 5400; badCfg.maxFreqMhz = 5500; badCfg.optimismScale = 0.0;
    assert(gnr.applyMinus110CR23Config(bus, cores, badCfg).status.error == -EINVAL);

    // 4. HGS invalid bounds & Q11 timeout + PerfMetric multi-sample min/max + FreqValid/Adl negative checks
    bool hgsSup = false;
    assert(IntelHgsTool::probeSupport(bus, 12, hgsSup).error == -EINVAL);
    HgsRowValue hv;
    assert(IntelHgsTool::readRow(bus, 12u, 0u, hv).error == -EINVAL);
    assert(IntelHgsTool::readRow(bus, 0u, 4u, hv).error == -EINVAL);
    bus.resetTraces();
    bus.ocmbByCmd[0x80000026u] = OcmbScriptReply(0u, 0u, 0u, true); // hang
    ActionStatus hgsTimeout = IntelHgsTool::probeSupport(bus, -1, hgsSup, ExecutionMode::SafeHardwareWrite, 200u);
    assert(hgsTimeout.error == -ETIMEDOUT && bus.ocmbReads == 200u);
    bus.ocmbByCmd.erase(0x80000026u);

    IntelPerfMetricTool pm;
    bus.setMsr(0u, kMsrPerfMetrics, 51ULL);  // 20%
    const PerfMetricSnapshot p1 = pm.sample(bus, {0u}, ExecutionMode::SafeHardwareWrite);
    bus.setMsr(0u, kMsrPerfMetrics, 204ULL); // 80%
    const PerfMetricSnapshot p2 = pm.sample(bus, {0u}, ExecutionMode::SafeHardwareWrite);
    assert(p1.sampleCount == 1u && p2.sampleCount == 2u);
    assert(approxEq(p2.minValues[0], 20.0, 1e-2));
    assert(approxEq(p2.maxValues[0], 80.0, 1e-2));

    FreqValidTool uninitFv;
    assert(uninitFv.closeRestore(bus, {0u}).error == -EINVAL);

    AdlXocController adl;
    store.files["bad_adl.sav"] = std::vector<std::uint8_t>{'1', '0', '0', '\n'};
    assert(adl.loadProfile(store, "bad_adl.sav").error == -EINVAL);
}

void testDeepReaD08Regressions() {
    MockBus bus;
    MockVrm vrm;
    MockMemCfg memCfg;

    // 1. D08-BUG-1: ALL 3 percoreoverride_en sites MUST use OCMB 0x80000014 (GET) -> bit 3 (| 8u) -> 0x80000015 (SET)
    //    and NEVER OCMB 0x80000018/19 bit 0!
    auto assertSawPerCoreOverride14_15 = [](const std::vector<MsrWriteRecord> &ocmbWr,
                                            std::uint32_t expectedSetData) {
        bool sawGet14 = false;
        bool sawSet15 = false;
        bool sawBadSet19Bit0 = false;
        for (std::size_t i = 0u; i < ocmbWr.size(); ++i) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(ocmbWr[i].value >> 32);
            const std::uint32_t eax = static_cast<std::uint32_t>(ocmbWr[i].value & 0xffffffffu);
            if (cmd == 0x80000014u && eax == 0u) sawGet14 = true;
            if (cmd == 0x80000015u && eax == expectedSetData) sawSet15 = true;
            if (cmd == 0x80000019u && eax == 1u) sawBadSet19Bit0 = true;
        }
        assert(sawGet14 && sawSet15 && !sawBadSet19Bit0);
    };

    // Site 1: GnrXocController::init
    bus.resetTraces();
    bus.ocmbByCmd.clear();
    bus.ocmbByCmd[0x80000014u] = OcmbScriptReply(0u, 0u, 0x00000001u, false);
    GnrXocController gnr;
    assert(gnr.init(bus, vrm).error == 0);
    assertSawPerCoreOverride14_15(bus.ocmbWrites, 0x00000009u); // 0x1 | 0x8 = 0x9

    // Site 2: NvlXocController::init + D08-BUG-2 (writeMaxVoltageLimitDomain 0x80000028/29 preserving [31:24])
    bus.resetTraces();
    bus.ocmbByCmd.clear();
    bus.ocmbByCmd[0x80000014u] = OcmbScriptReply(0u, 0u, 0x00000001u, false);
    bus.ocmbByCmd[0x80000026u] = OcmbScriptReply(0u, 0u, 6u, false);
    for (unsigned dom = 0u; dom <= 8u; ++dom) {
        bus.ocmbByCmd[0x80000028u | (dom << 8)] = OcmbScriptReply(0u, 0u, 0xaa000055u, false);
    }
    NvlXocController nvl;
    assert(nvl.init(bus, vrm, memCfg, 0x16).error == 0);
    assertSawPerCoreOverride14_15(bus.ocmbWrites, 0x00000009u);
    unsigned nvlVlimCount = 0u;
    for (std::size_t i = 0u; i < bus.ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(bus.ocmbWrites[i].value >> 32);
        const std::uint32_t eax = static_cast<std::uint32_t>(bus.ocmbWrites[i].value & 0xffffffffu);
        if ((cmd & 0xffu) == 0x29u) {
            // Exact ELF set_max_voltage_limit (0x38db20): preserves [31:24] = 0xaa, VID(1620mV) = 0x67a!
            assert(eax == 0xaa00067au);
            ++nvlVlimCount;
        }
        // NEVER write 1620mV VID to 0x80000015 (OC Misc Config)!
        if ((cmd & 0xffu) == 0x15u) {
            assert((eax & 0xfffu) != 0x67au && (eax & 0xfffu) != 0x67bu);
        }
    }
    assert(nvlVlimCount == 9u); // domains 0..8

    // Site 3: IntelHedtWindowTool::applyRatioSkew
    bus.resetTraces();
    bus.ocmbByCmd.clear();
    bus.ocmbByCmd[0x80000014u] = OcmbScriptReply(0u, 0u, 0x00000001u, false);
    std::vector<CoreDescriptor> cores(2);
    cores[0].cpuIndex = 0u; cores[0].fusedVidMv = 1000.0;
    cores[1].cpuIndex = 1u; cores[1].fusedVidMv = 1100.0;
    assert(IntelHedtWindowTool::applyRatioSkew(bus, cores, 50u, 50).status.error == 0);
    assertSawPerCoreOverride14_15(bus.ocmbWrites, 0x00000009u);

    // 2. D08-BUG-2 on ArlXocController::init (domains 0..7)
    bus.resetTraces();
    bus.ocmbByCmd.clear();
    bus.ocmbByCmd[0x80000026u] = OcmbScriptReply(0u, 0u, 6u, false);
    for (unsigned dom = 0u; dom <= 7u; ++dom) {
        bus.ocmbByCmd[0x80000028u | (dom << 8)] = OcmbScriptReply(0u, 0u, 0x55000099u, false);
    }
    ArlXocController arl;
    assert(arl.init(bus, vrm).error == 0);
    unsigned arlVlimCount = 0u;
    for (std::size_t i = 0u; i < bus.ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(bus.ocmbWrites[i].value >> 32);
        const std::uint32_t eax = static_cast<std::uint32_t>(bus.ocmbWrites[i].value & 0xffffffffu);
        if ((cmd & 0xffu) == 0x29u) {
            assert(eax == 0x5500067au);
            ++arlVlimCount;
        }
        assert((cmd & 0xffu) != 0x15u);
    }
    assert(arlVlimCount == 8u); // domains 0..7
}

void testR10Wave2Regressions() {
    // 1. BUG-LS-CPU-05: decodeOcmbVid uses exact ELF cvttsd2si truncation (NOT std::llround)
    assert(decodeOcmbVid(1000u) == 976);  // 1000 * 1000 / 1024 = 976.5625 -> 976 (not 977)
    assert(decodeOcmbVid(1382u) == 1349); // 1382 * 1000 / 1024 = 1349.609 -> 1349
    assert(decodeOcmbVid(0x1000u | 1000u) == 976); // masked to 12 bits

    // 2. SA-05: PerfMetricThreadSample & PerfMetricSnapshot POD arrays are zero-initialized
    {
        PerfMetricThreadSample ts;
        PerfMetricSnapshot snap;
        for (std::size_t i = 0; i < 8u; ++i) {
            assert(ts.rawBytes[i] == 0u);
            assert(ts.normalizedPct[i] == 0.0);
            assert(snap.overallValues[i] == 0.0);
            assert(snap.minValues[i] == 0.0);
            assert(snap.maxValues[i] == 0.0);
        }
    }

    // 3. SA-06: LP64 parseReplayInt saturates 64-bit overflow/underflow cleanly
    {
        MockBus bus;
        MockVrm vrm;
        MockSmbus smbus;
        std::vector<CoreDescriptor> cores(1);
        cores[0].cpuIndex = 0u; cores[0].physId = 2u; cores[0].isPCore = true;
        NvlXocController nvl;
        NvlXocVoltageInputs vin;
        vin.vcoreIn = "99999999999999999999"; // overflows both 32-bit int and 64-bit long
        assert(nvl.applyVoltages(bus, vrm, smbus, cores, vin, 1u, ExecutionMode::FaithfulElfReplay).error == 0);
        assert(nvl.state().vcoreMv == NvlXocController::kMaxVcoreMv); // INT_MAX clamped to 2400 (never negative wrap!)
    }

    // 4. R10-D0708-13: AdlXocController::loadProfile applies P-ratio, E-ratio, Ring ratio to HW
    //    and RMWs MSR 0x620 preserving upper 48 bits!
    {
        MockBus bus;
        MockVrm vrm6926;
        MockVrm vrm2940;
        MockProfileStore store;
        AdlXocController adl;

        std::vector<CoreDescriptor> cores(2);
        cores[0].cpuIndex = 0u; cores[0].isPCore = true;
        cores[1].cpuIndex = 2u; cores[1].isPCore = false;

        const std::uint64_t upper620 = 0xdeadbeef12340000ULL;
        bus.setMsr(0u, kMsrUncoreRatioLimit, upper620 | 0x2020ULL);
        const std::string adlSav = "1380\n1820\n1210\n1170\n57\n45\n47\n";
        store.files["adl_r10.sav"] = std::vector<std::uint8_t>(adlSav.begin(), adlSav.end());

        ActionStatus st = adl.loadProfile(store, "adl_r10.sav", &bus, &vrm6926, &vrm2940,
                                          ExecutionMode::SafeHardwareWrite, &cores, 25);
        assert(st.error == 0);
        assert(bus.getMsr(0u, kMsrTurboRatioLimit) == fillEightBytes(57u));
        assert(bus.getMsr(0u, kMsrAtomTurboLimit) == fillEightBytes(45u));
        assert(bus.getMsr(0u, kMsrUncoreRatioLimit) == (upper620 | (47ULL << 8) | 47ULL));
        bool sawP1d = false;
        bool sawE1d = false;
        bool sawAvx1b = false;
        for (std::size_t i = 0; i < bus.ocmbWrites.size(); ++i) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(bus.ocmbWrites[i].value >> 32);
            const std::uint32_t eax = static_cast<std::uint32_t>(bus.ocmbWrites[i].value & 0xffffffffu);
            if (cmd == 0x8000001du && bus.ocmbWrites[i].cpu == 0u && (eax & 0xffu) == 57u) sawP1d = true;
            if (cmd == 0x8000001du && bus.ocmbWrites[i].cpu == 2u && (eax & 0xffu) == 45u) sawE1d = true;
            if (cmd == 0x8000001bu && eax == 0x00000400u) sawAvx1b = true;
        }
        assert(sawP1d && sawE1d && sawAvx1b);
    }

    // 5. R10-D0708-14: ARL & NVL loadProfile float parsing, percoreoverride_en, granular minus & wrratio
    {
        MockBus bus;
        MockVrm vrm;
        MockSmbus smbus;
        MockProfileStore store;
        std::vector<CoreDescriptor> cores(2);
        cores[0].cpuIndex = 0u; cores[0].physId = 0x10u; cores[0].isPCore = true;  cores[0].ccd = 0u; cores[0].fusedRatio = 54u;
        cores[1].cpuIndex = 1u; cores[1].physId = 0x22u; cores[1].isPCore = false; cores[1].ccd = 1u; cores[1].fusedRatio = 44u;

        bus.ocmbByCmd[0x80000014u] = OcmbScriptReply(0u, 0u, 0x00000001u, false);
        bus.ocmbByCmd[0x80000026u] = OcmbScriptReply(0u, 0u, 6u, false); // 16.67 MHz
        const std::uint64_t upper620 = 0xabcd000011110000ULL;
        bus.setMsr(0u, kMsrUncoreRatioLimit, upper620 | 0x2828ULL);

        // Floating-point lines 0..4 and 7 (ELF uses QString::toDouble()) + fractional ratios 55.33 / 44.50
        const std::string arlSav = "1310.0\n1340.0\n1160.0\n1200.0\n1820.0\n55.33\n44.50\n41.0\n";
        store.files["arl_float.sav"] = std::vector<std::uint8_t>(arlSav.begin(), arlSav.end());

        ArlXocController arl;
        assert(arl.loadProfile(store, "arl_float.sav").error == 0);
        assert(arl.state().vcoreMv == 1310 && arl.state().ringRatio == 41);

        bus.resetTraces();
        smbus.byteWrites.clear();
        ActionStatus ast = arl.loadProfile(store, "arl_float.sav", bus, vrm, smbus, cores);
        assert(ast.error == 0);
        assert(vrm.regs[kVrmRegVcoreMv] == 1310u);
        assert(smbus.byteWrites.size() == 1u && smbus.byteWrites[0].val == 0x02u); // +20 mV
        assert(bus.getMsr(0u, kMsrTurboRatioLimit) == fillEightBytes(56u)); // ceil(55.33)
        assert(bus.getMsr(0u, kMsrAtomTurboLimit) == fillEightBytes(45u));  // ceil(44.50)
        assert(bus.getMsr(0u, kMsrUncoreRatioLimit) == (upper620 | (41ULL << 8) | 41ULL));

        bool sawOverride15 = false;
        bool sawGran27P = false;
        bool sawGran27E = false;
        bool sawWr1dP = false;
        bool sawWr1dE = false;
        bool sawECore11 = false;
        for (std::size_t i = 0; i < bus.ocmbWrites.size(); ++i) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(bus.ocmbWrites[i].value >> 32);
            const std::uint32_t eax = static_cast<std::uint32_t>(bus.ocmbWrites[i].value & 0xffffffffu);
            if (cmd == 0x80000015u && eax == 0x00000009u) sawOverride15 = true;
            if (cmd == 0x80000027u && bus.ocmbWrites[i].cpu == 0u) sawGran27P = true;
            if (cmd == 0x80000027u && bus.ocmbWrites[i].cpu == 1u) sawGran27E = true;
            if (cmd == 0x8000001du && bus.ocmbWrites[i].cpu == 0u && (eax & 0xffu) == 56u) sawWr1dP = true;
            if (cmd == 0x8000001du && bus.ocmbWrites[i].cpu == 1u && (eax & 0xffu) == 45u) sawWr1dE = true;
            if (cmd == 0x80000011u && bus.ocmbWrites[i].cpu == 1u) sawECore11 = true;
        }
        assert(sawOverride15 && sawGran27P && sawGran27E && sawWr1dP && sawWr1dE && sawECore11);

        // NVL loadProfile with float lines + percoreoverride_en + wrratio + tile-routed ring
        MockMemCfg memCfg;
        NvlXocController nvl;
        bus.resetTraces();
        bus.ocmbByCmd[0x80000026u | (0x10u << 13)] = OcmbScriptReply(0u, 0u, 6u, false);
        bus.ocmbByCmd[0x80000026u | (0x22u << 13)] = OcmbScriptReply(0u, 0u, 6u, false);
        ActionStatus nst = nvl.loadProfile(store, "arl_float.sav", bus, vrm, smbus, memCfg, cores, 2u);
        assert(nst.error == 0);
        bool sawNvlOverride15 = false;
        bool sawNvlWr1dP = false;
        bool sawNvlWr1dE = false;
        bool sawNvlRingCcd0 = false;
        bool sawNvlRingCcd1 = false;
        for (std::size_t i = 0; i < bus.ocmbWrites.size(); ++i) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(bus.ocmbWrites[i].value >> 32);
            const std::uint32_t eax = static_cast<std::uint32_t>(bus.ocmbWrites[i].value & 0xffffffffu);
            if (cmd == 0x80000015u && eax == 0x00000009u) sawNvlOverride15 = true;
            if (cmd == (0x8000001du | (0x10u << 13)) && (eax & 0xffu) == 56u) sawNvlWr1dP = true;
            if (cmd == (0x8000001du | (0x22u << 13)) && (eax & 0xffu) == 45u) sawNvlWr1dE = true;
            if (cmd == (0x80000211u | (0x10u << 13))) sawNvlRingCcd0 = true;
            if (cmd == (0x80000211u | (0x22u << 13))) sawNvlRingCcd1 = true;
        }
        assert(sawNvlOverride15 && sawNvlWr1dP && sawNvlWr1dE && sawNvlRingCcd0 && sawNvlRingCcd1);
    }

    // 6. R10-D0708-15 + SA-03: GNR R23 pre-drop 0x23, max(fused+1, target), wrratio 0x1c/1d,
    //    MSR 0x774 RMW preserving [63:16], multi-CPU MSR 0x199, and bounded maxFreqMhz!
    {
        MockBus bus;
        GnrXocController gnr;
        std::vector<CoreDescriptor> cores(2);
        cores[0].cpuIndex = 0u; cores[0].fusedRatio = 55u; cores[0].fusedVidMv = 1150.0;
        cores[1].cpuIndex = 4u; cores[1].fusedRatio = 46u; cores[1].fusedVidMv = 1100.0;

        // SA-03: INT_MAX maxFreqMhz rejected cleanly in SafeHardwareWrite with 0 writes!
        GnrXocR23Config dosCfg;
        dosCfg.minFreqMhz = 5000;
        dosCfg.maxFreqMhz = std::numeric_limits<int>::max();
        dosCfg.maxVoltageMv = 1300;
        bus.resetTraces();
        assert(gnr.applyMinus110CR23Config(bus, cores, dosCfg, ExecutionMode::SafeHardwareWrite).status.error == -EINVAL);
        assert(bus.writes.empty());

        // SA-03: Even in FaithfulElfReplay, huge maxFreqMhz terminates cleanly without DoS!
        const GnrXocR23Result repDos =
            gnr.applyMinus110CR23Config(bus, cores, dosCfg, ExecutionMode::FaithfulElfReplay);
        assert(repDos.status.error == 0);

        // R10-D0708-15 full sequence verification
        const std::uint64_t hwpUpper0 = 0x1234567880220000ULL; // EPP=0x80, desired=0x22
        const std::uint64_t hwpUpper4 = 0xfedcba9840110000ULL; // EPP=0x40, desired=0x11
        bus.setMsr(0u, kMsrHwpRequest, hwpUpper0 | 0x3020ULL);
        bus.setMsr(4u, kMsrHwpRequest, hwpUpper4 | 0x3020ULL);
        bus.resetTraces();

        GnrXocR23Config cfg;
        cfg.minFreqMhz = 5000;
        cfg.maxFreqMhz = 5200; // <= core0 fusedRatio (55) -> OCMB must clamp to fused+1 = 56!
        cfg.maxVoltageMv = 1250;
        const GnrXocR23Result r23 = gnr.applyMinus110CR23Config(bus, cores, cfg);
        assert(r23.status.error == 0);

        // First MSR write MUST be Wr1AD(0x23) pre-drop, and last 0x1AD write MUST be final maxSelectedRatio
        assert(!bus.writes.empty());
        assert(bus.writes[0].reg == kMsrTurboRatioLimit && bus.writes[0].value == fillEightBytes(0x23u));
        const int maxR = std::max(r23.selections[0].selectedRatio, r23.selections[1].selectedRatio);
        assert(bus.getMsr(0u, kMsrTurboRatioLimit) == fillEightBytes(static_cast<std::uint8_t>(maxR)));

        // Core 0 fusedRatio=55, target<=52 -> ocmbRatio MUST be 56 in both 0x80000011 and 0x8000001d!
        bool sawC0_11_56 = false;
        bool sawC0_1d_56 = false;
        bool sawC4_1d = false;
        for (std::size_t i = 0; i < bus.ocmbWrites.size(); ++i) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(bus.ocmbWrites[i].value >> 32);
            const std::uint32_t eax = static_cast<std::uint32_t>(bus.ocmbWrites[i].value & 0xffffffffu);
            if (cmd == 0x80000011u && bus.ocmbWrites[i].cpu == 0u && (eax & 0xffu) == 56u) sawC0_11_56 = true;
            if (cmd == 0x8000001du && bus.ocmbWrites[i].cpu == 0u && (eax & 0xffu) == 56u) sawC0_1d_56 = true;
            if (cmd == 0x8000001du && bus.ocmbWrites[i].cpu == 4u) sawC4_1d = true;
        }
        assert(sawC0_11_56 && sawC0_1d_56 && sawC4_1d);

        // MSR 0x774 preserved upper 48 bits [63:16] on BOTH cores!
        const std::uint64_t r0 = static_cast<std::uint64_t>(r23.selections[0].selectedRatio & 0xff);
        const std::uint64_t r4 = static_cast<std::uint64_t>(r23.selections[1].selectedRatio & 0xff);
        assert(bus.getMsr(0u, kMsrHwpRequest) == (hwpUpper0 | r0 | (r0 << 8)));
        assert(bus.getMsr(4u, kMsrHwpRequest) == (hwpUpper4 | r4 | (r4 << 8)));

        // Multi-CPU MSR 0x199 written to EVERY core (CPU 0 AND CPU 4)!
        const std::uint64_t expected199 = static_cast<std::uint64_t>(maxR & 0xff) << 8;
        assert(bus.getMsr(0u, kMsrPerfCtl) == expected199);
        assert(bus.getMsr(4u, kMsrPerfCtl) == expected199);
    }

    // 7. R10-D0708-16: NVL Ring (physId & 0x1fff) << 13 routing, bit-20 preservation,
    //    raw VID -10 stepdown on status 0x01/0x04/0x12, dual-CCD stepRingRatio, & full refresh
    {
        MockBus bus;
        MockVrm vrm;
        MockSmbus smbus;
        MockMemCfg memCfg;
        NvlXocController nvl;

        std::vector<CoreDescriptor> cores(2);
        cores[0].cpuIndex = 0u; cores[0].physId = 0x14u; cores[0].isPCore = true;  cores[0].ccd = 0u; cores[0].fusedRatio = 55u;
        cores[1].cpuIndex = 6u; cores[1].physId = 0x2au; cores[1].isPCore = false; cores[1].ccd = 1u; cores[1].fusedRatio = 44u;

        // Ring CCD0 GET has bit20=0, SET #1 returns status 0x01 -> raw VID -10 retry -> OK!
        // Ring CCD1 GET has bit20=1 (0x00100028), SET #1 returns status 0x04 -> raw VID -10 retry -> OK!
        bus.ocmbQueue.push_back(OcmbScriptReply(0u, 0x00u, 0x00000028u, false)); // CCD0 GET (bit20=0)
        bus.ocmbQueue.push_back(OcmbScriptReply(0u, 0x01u, 0x00000000u, false)); // CCD0 SET #1 (status 0x01)
        bus.ocmbQueue.push_back(OcmbScriptReply(0u, 0x00u, 0x00000000u, false)); // CCD0 SET #2 (OK)
        bus.ocmbQueue.push_back(OcmbScriptReply(0u, 0x00u, 0x00100028u, false)); // CCD1 GET (bit20=1)
        bus.ocmbQueue.push_back(OcmbScriptReply(0u, 0x04u, 0x00000000u, false)); // CCD1 SET #1 (status 0x04)
        bus.ocmbQueue.push_back(OcmbScriptReply(0u, 0x00u, 0x00000000u, false)); // CCD1 SET #2 (OK)

        NvlXocVoltageInputs vin;
        vin.ringV = "1200"; // encodeOcmbVid(1200) = 1228; retry drops raw VID by exact 10 -> 1218!
        assert(nvl.applyVoltages(bus, vrm, smbus, cores, vin, 2u).error == 0);
        assert(nvl.lastStepdownRetries() == 2u);

        std::vector<std::uint32_t> ccd0Payloads;
        std::vector<std::uint32_t> ccd1Payloads;
        for (std::size_t i = 0; i < bus.ocmbWrites.size(); ++i) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(bus.ocmbWrites[i].value >> 32);
            const std::uint32_t eax = static_cast<std::uint32_t>(bus.ocmbWrites[i].value & 0xffffffffu);
            // NEVER route Ring with ccd << 13 (0 << 13 or 1 << 13)!
            assert(cmd != 0x80000211u && cmd != (0x80000211u | (1u << 13)));
            if (cmd == (0x80000211u | (0x14u << 13))) ccd0Payloads.push_back(eax);
            if (cmd == (0x80000211u | (0x2au << 13))) ccd1Payloads.push_back(eax);
        }
        assert(ccd0Payloads.size() == 2u && ccd1Payloads.size() == 2u);
        // Bit 20 preserved (0 on CCD0, 1 on CCD1) and exact raw VID delta == 10!
        assert((ccd0Payloads[0] & 0x00100000u) == 0u);
        assert((ccd1Payloads[0] & 0x00100000u) != 0u);
        assert(((ccd0Payloads[0] >> 8) & 0xfffu) == 1228u);
        assert(((ccd0Payloads[1] >> 8) & 0xfffu) == 1218u);
        assert(((ccd1Payloads[0] >> 8) & 0xfffu) == 1228u);
        assert(((ccd1Payloads[1] >> 8) & 0xfffu) == 1218u);

        // stepRingRatio routes BOTH CCD0 (0x14<<13) and CCD1 (0x2a<<13)!
        NvlXocProfile np = nvl.state();
        np.ringRatio = 40;
        nvl.setState(np);
        bus.resetTraces();
        assert(nvl.stepRingRatio(bus, memCfg, +2, 2u, ExecutionMode::SafeHardwareWrite, &cores).error == 0);
        bool sawStepCcd0 = false;
        bool sawStepCcd1 = false;
        for (std::size_t i = 0; i < bus.ocmbWrites.size(); ++i) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(bus.ocmbWrites[i].value >> 32);
            const std::uint32_t eax = static_cast<std::uint32_t>(bus.ocmbWrites[i].value & 0xffffffffu);
            if (cmd == (0x80000211u | (0x14u << 13)) && (eax & 0xffu) == 42u) sawStepCcd0 = true;
            if (cmd == (0x80000211u | (0x2au << 13)) && (eax & 0xffu) == 42u) sawStepCcd1 = true;
        }
        assert(sawStepCcd0 && sawStepCcd1);

        // Full refresh overload reads VCore, EC 1.8V, P/E ratios & VIDs, Ring ratio & VID
        vrm.regs[kVrmRegVcoreMv] = 1320u;
        smbus.byteRegs[std::make_pair(kEcSmbus1p8Addr, kEcSmbus1p8Cmd)] = 0x03u; // 1830 mV
        bus.setMsr(0u, kMsrTurboRatioLimit, fillEightBytes(56u));
        bus.setMsr(0u, kMsrAtomTurboLimit, fillEightBytes(45u));
        bus.setMsr(0u, kMsrUncoreRatioLimit, (43ULL << 8) | 43ULL);
        bus.ocmbByCmd[0x80000010u | (0x14u << 13)] = OcmbScriptReply(0u, 0u, (1228u << 8) | 56u, false);
        bus.ocmbByCmd[0x80000010u | (0x2au << 13)] = OcmbScriptReply(0u, 0u, (1126u << 8) | 45u, false);
        bus.ocmbByCmd[0x80000210u | (0x14u << 13)] = OcmbScriptReply(0u, 0u, (1177u << 8) | 43u, false);
        bus.ocmbByCmd[0x80000026u | (0x14u << 13)] = OcmbScriptReply(0u, 0u, 6u, false);
        bus.ocmbByCmd[0x80000026u | (0x2au << 13)] = OcmbScriptReply(0u, 0u, 6u, false);
        assert(nvl.refresh(bus, vrm, smbus, cores, 2u).error == 0);
        assert(nvl.state().vcoreMv == 1320);
        assert(nvl.state().ec1p8Mv == 1830);
        assert(approxEq(nvl.state().pRatio, 56.0));
        assert(approxEq(nvl.state().eRatio, 45.0));
        assert(nvl.state().ringRatio == 43 && nvl.label14Text() == "43");
        assert(nvl.state().pcoreMv == decodeOcmbVid(1228u));
        assert(nvl.state().ecoreMv == decodeOcmbVid(1126u));
        assert(nvl.state().ringMv == decodeOcmbVid(1177u));
    }

    // 8. R10-D0708-17: Shared writeUfsMinMaxRatioMsr & writeNvlOcTurboRatioLimitsOcmb (0x8000002b + Q11)
    {
        MockBus bus;
        const std::uint64_t upper620 = 0x55aa112233440000ULL;
        bus.setMsr(3u, kMsrUncoreRatioLimit, upper620 | 0x1010ULL);
        assert(writeUfsMinMaxRatioMsr(bus, 3u, 42u, 44u) == 0);
        assert(bus.getMsr(3u, kMsrUncoreRatioLimit) == (upper620 | (42ULL << 8) | 44ULL));

        bus.resetTraces();
        const std::vector<std::uint8_t> ratios = {56u, 56u, 55u, 55u, 54u, 54u, 53u, 53u};
        assert(writeNvlOcTurboRatioLimitsOcmb(bus, true, 1u, ratios) == 0);
        assert(bus.ocmbWrites.size() == 8u);
        for (unsigned i = 0u; i < 8u; ++i) {
            const std::uint32_t expectedCmd =
                0x8000002bu | ((i == 7u) ? (1u << 28) : 0u) | (1u << 26) | (1u << 21) | (i << 8);
            const std::uint32_t expectedData = static_cast<std::uint32_t>(ratios[i]) | ((i + 1u) << 8);
            assert(static_cast<std::uint32_t>(bus.ocmbWrites[i].value >> 32) == expectedCmd);
            assert(static_cast<std::uint32_t>(bus.ocmbWrites[i].value & 0xffffffffu) == expectedData);
        }
        // Q11 bounded poll timeout on stalled 0x8000002b
        bus.resetTraces();
        bus.ocmbByCmd[0x8000002bu] = OcmbScriptReply(0u, 0u, 0u, true);
        assert(writeNvlOcTurboRatioLimitsOcmb(bus, false, 0u, ratios,
                                              ExecutionMode::SafeHardwareWrite, 12u) == -ETIMEDOUT);
        assert(bus.ocmbReads == 12u);
        bus.ocmbByCmd.erase(0x8000002bu);
    }

    // 9. R10-D0708-18: Asymmetric PerfMetric Replay (cols 0..3 SUM, cols 4..7 truncated AVG)
    {
        MockBus bus;
        IntelPerfMetricTool pm;
        const std::uint64_t cpu0Val = 100ULL | (20ULL << 8) | (101ULL << 32) | (51ULL << 56);
        const std::uint64_t cpu1Val = 50ULL  | (30ULL << 8) | (100ULL << 32) | (50ULL << 56);
        bus.setMsr(0u, kMsrPerfMetrics, cpu0Val);
        bus.setMsr(1u, kMsrPerfMetrics, cpu1Val);
        const PerfMetricSnapshot rep = pm.sample(bus, {0u, 1u}, ExecutionMode::FaithfulElfReplay);
        assert(rep.status.error == 0);
        assert(approxEq(rep.overallValues[0], 150.0)); // 100 + 50 (SUM)
        assert(approxEq(rep.overallValues[1], 50.0));  // 20 + 30  (SUM)
        assert(approxEq(rep.overallValues[4], 100.0)); // int(201 / 2) = 100 (truncated AVG)
        assert(approxEq(rep.overallValues[7], 50.0));  // int(101 / 2) = 50  (truncated AVG)

        // SafeHardwareWrite untouched: averages all 8 cols normalized to 0..100%
        pm.clearStats(ExecutionMode::SafeHardwareWrite);
        const PerfMetricSnapshot safe = pm.sample(bus, {0u, 1u}, ExecutionMode::SafeHardwareWrite);
        assert(safe.status.error == 0);
        assert(approxEq(safe.overallValues[0], 75.0 * (100.0 / 255.0), 1e-4));
        assert(approxEq(safe.overallValues[4], 100.5 * (100.0 / 255.0), 1e-4));
    }

    // 10. SA-04: IntelHedtWindowTool::applyVoltageSkew ConservativeMidSkew FP division (no int-div loss)
    {
        MockBus bus;
        std::vector<CoreDescriptor> cores(2);
        cores[0].cpuIndex = 0u; cores[0].fusedVidMv = 1000.0;
        cores[1].cpuIndex = 1u; cores[1].fusedVidMv = 1005.0; // maxVid = 1005 -> core0 lin=1000, diff=5.0
        const HedtVoltageSkewResult safeRes = IntelHedtWindowTool::applyVoltageSkew(
            bus, cores, 1005.0, HedtVoltageSkewMode::ConservativeMidSkew,
            ExecutionMode::SafeHardwareWrite);
        assert(safeRes.status.error == 0);
        assert(approxEq(safeRes.computedVoltagesMv[0], 1002.5, 1e-6)); // exact 5.0 / 2.0!

        const HedtVoltageSkewResult repRes = IntelHedtWindowTool::applyVoltageSkew(
            bus, cores, 1005.0, HedtVoltageSkewMode::ConservativeMidSkew,
            ExecutionMode::FaithfulElfReplay);
        assert(repRes.status.error == 0);
        assert(approxEq(repRes.computedVoltagesMv[0], 1002.0, 1e-6)); // exact ELF floor(5/2)
    }

    // 11. R15 Intel-only live -ENODEV guards on AuthenticAMD CPUID (ZERO MSR/MMIO/PCI/EC/SMBus/VRM ops!)
    {
        MockBus amdBus;
        amdBus.setAmdCpuid();
        amdBus.setMsr(0u, kMsrSpecCtrl, 0x55ULL); // Canary: AMD IA32_SPEC_CTRL MUST NEVER be touched!
        amdBus.setMsr(1u, kMsrSpecCtrl, 0x55ULL);
        MockVrm vrm1;
        MockVrm vrm2;
        vrm1.regs[kVrmRegVcoreMv] = 1650u;
        MockSmbus smbus;
        MockMemCfg memCfg;
        MockPlatformEnv env;
        env.mobo = "ROG MAXIMUS VZEDC HERO";
        MockProfileStore store;
        const std::string adlSav = "1380\n1820\n1210\n1170\n57\n45\n47\n";
        store.files["adl.sav"] = std::vector<std::uint8_t>(adlSav.begin(), adlSav.end());
        const std::string arlSav = "1310\n1340\n1160\n1200\n1820\n55.0\n44.0\n41\n";
        store.files["arl.sav"] = std::vector<std::uint8_t>(arlSav.begin(), arlSav.end());

        std::vector<CoreDescriptor> cores(2);
        cores[0].cpuIndex = 0u; cores[0].physId = 1u; cores[0].isPCore = true;  cores[0].ccd = 0u; cores[0].fusedRatio = 55u; cores[0].fusedVidMv = 1050.0;
        cores[1].cpuIndex = 1u; cores[1].physId = 2u; cores[1].isPCore = false; cores[1].ccd = 1u; cores[1].fusedRatio = 44u; cores[1].fusedVidMv = 1150.0;
        const std::vector<unsigned> cpus = {0u, 1u};

        amdBus.resetTraces();
        std::string vendor;
        assert(r8RequireIntelCpu(amdBus, &vendor) == -ENODEV);
        assert(vendor == "AuthenticAMD");

        // Shared helpers
        {
            OcmbMailbox mb(amdBus);
            assert(mb.transact(0u, 0x80000026u, 0u).error == -ENODEV);
            assert(writeUfsMinMaxRatioMsr(amdBus, 0u, 40u, 40u) == -ENODEV);
            assert(writeNvlOcTurboRatioLimitsOcmb(amdBus, false, 0u, {50u}) == -ENODEV);
            double f = 0.0; int v = 0;
            assert(rdCorePllRatioVoltageNew(amdBus, 0u, f, v) == -ENODEV);
            assert(setGranularFrequencyMinus(amdBus, 0u, false, 0u, 16.67).error == -ENODEV);
            double gm = 0.0;
            assert(readGranularFrequencyMinus(amdBus, 0u, false, 0u, gm) == -ENODEV);
        }

        // P0 PerfBias (MSR 0x48 IA32_SPEC_CTRL hazard!)
        {
            bool en = false;
            assert(IntelPerfBiasTool::isEnabled(amdBus, 0u, en) == -ENODEV);
            assert(IntelPerfBiasTool::apply(amdBus, cpus, true).error == -ENODEV);
            assert(amdBus.getMsr(0u, kMsrSpecCtrl) == 0x55ULL);
            assert(amdBus.getMsr(1u, kMsrSpecCtrl) == 0x55ULL);
            assert(ArlPerfBiasTool::apply(amdBus, cores, ArlPerfBiasPreset::GbBias).error == -ENODEV);
            bool flushCalled = false;
            assert(GnrSpPerfBiasTool::apply(
                amdBus, cpus, GnrSpPerfBiasPreset::GbBias,
                [&]() { flushCalled = true; return 0; }).error == -ENODEV);
            assert(!flushCalled);
        }

        // HGS & PerfMetrics
        {
            bool sup = true;
            assert(IntelHgsTool::probeSupport(amdBus, -1, sup).error == -ENODEV && !sup);
            HgsRowValue rowVal;
            assert(IntelHgsTool::readRow(amdBus, 0u, 0u, rowVal).error == -ENODEV);
            HgsRowWrite rowWr;
            rowWr.row = 0u; rowWr.cls = 0u; rowWr.perfValue = 10u; rowWr.eeValue = 20u;
            assert(IntelHgsTool::writeRow(amdBus, rowWr).error == -ENODEV);

            bool avail = true;
            assert(IntelPerfMetricTool::isAvailable(amdBus, avail) == -ENODEV && !avail);
            IntelPerfMetricTool pm;
            assert(pm.enableCounters(amdBus, cpus).error == -ENODEV);
            assert(pm.disableCounters(amdBus, cpus).error == -ENODEV);
            assert(pm.sample(amdBus, cpus).status.error == -ENODEV);
            assert(pm.sampleCount() == 0u);
        }

        // Group D: ADL / ARL / GNR / NVL XOC
        {
            AdlXocController adl;
            adl.setXocRiskyChecked(true);
            AdlXocProfile ap; ap.pRatio = 55; ap.eRatio = 42; ap.ringRatio = 45;
            adl.setState(ap);
            assert(adl.patchitIn(amdBus, vrm1, 0).error == -ENODEV);
            assert(adl.patchitOut(amdBus, vrm1).error == -ENODEV);
            assert(adl.stepBigCoreRatio(amdBus, vrm1, +1, 0).error == -ENODEV);
            assert(adl.stepSmallCoreRatio(amdBus, +1).error == -ENODEV);
            assert(adl.stepRingRatio(amdBus, +1).error == -ENODEV);
            AdlXocVoltages av; av.vcoreMv = 1350; av.applyVcore = true; av.applyIvrSa = true; av.ivrSaMv = 1200;
            assert(adl.applyVoltages(amdBus, vrm1, vrm2, av).error == -ENODEV);
            assert(adl.loadProfile(store, "adl.sav", &amdBus, &vrm1, &vrm2).error == -ENODEV);
            // Offline loadProfile (bus==nullptr) still succeeds!
            assert(adl.loadProfile(store, "adl.sav", nullptr, nullptr, nullptr).error == 0);

            ArlXocController arl;
            ArlXocProfile arlp; arlp.pRatio = 55.0; arlp.eRatio = 44.0; arlp.ringRatio = 40;
            arl.setState(arlp);
            assert(arl.init(amdBus, vrm1).error == -ENODEV);
            assert(arl.stepBigCoreRatio(amdBus, cores, +1).error == -ENODEV);
            assert(arl.stepSmallCoreRatio(amdBus, +1).error == -ENODEV);
            assert(arl.stepRingRatio(amdBus, +1).error == -ENODEV);
            ArlXocVoltageInputs arlVin; arlVin.vcoreIn = "1320"; arlVin.pcoreV = "1350"; arlVin.v1p8Cpu = "1850";
            assert(arl.applyVoltages(amdBus, vrm1, smbus, cores, arlVin).error == -ENODEV);
            assert(arl.loadProfile(store, "arl.sav", amdBus, vrm1, smbus, cores).error == -ENODEV);

            GnrXocController gnr;
            assert(gnr.init(amdBus, vrm1).error == -ENODEV);
            assert(gnr.stepCoreRatio(amdBus, cores, +1).error == -ENODEV);
            assert(gnr.stepRingRatio(amdBus, memCfg, +1, 2u).error == -ENODEV);
            GnrXocManualVoltages gv; gv.vcoreMv = 1300; gv.applyVcore = true;
            assert(gnr.applyManualVoltages(amdBus, vrm1, cores, gv).error == -ENODEV);
            GnrXocR23Config gcfg;
            assert(gnr.applyMinus110CR23Config(amdBus, cores, gcfg).status.error == -ENODEV);

            NvlXocController nvl;
            NvlXocProfile np; np.pRatio = 54.0; np.eRatio = 44.0; np.ringRatio = 40;
            nvl.setState(np);
            assert(nvl.init(amdBus, vrm1, memCfg, 0x16).error == -ENODEV);
            assert(nvl.refresh(amdBus, vrm1, smbus, cores, 2u).error == -ENODEV);
            assert(nvl.stepPCoreRatio(amdBus, memCfg, cores, +1, 2u).error == -ENODEV);
            assert(nvl.stepECoreRatio(amdBus, memCfg, cores, +1, 2u).error == -ENODEV);
            assert(nvl.stepRingRatio(amdBus, memCfg, +1, 2u, ExecutionMode::SafeHardwareWrite, &cores).error == -ENODEV);
            NvlXocVoltageInputs nvlVin; nvlVin.vcoreIn = "1350"; nvlVin.pcoreV = "1300"; nvlVin.v1p8Cpu = "1850";
            assert(nvl.applyVoltages(amdBus, vrm1, smbus, cores, nvlVin, 2u).error == -ENODEV);
            assert(nvl.loadProfile(store, "arl.sav", amdBus, vrm1, smbus, memCfg, cores, 2u).error == -ENODEV);
        }

        // Group E: PM0 / PM2 / PM3
        {
            IntelPm0Monitor pm0;
            IntelPm0StaticSnapshot pm0Snap;
            assert(pm0.init(amdBus, false, pm0Snap).error == -ENODEV && !pm0.timerActive());
            assert(pm0.tick(amdBus, cores, 100.0, 100, 0.0625, 0, 0).error == -ENODEV);

            IntelPm2Worker2 pm2w2;
            IntelPm2Monitor pm2;
            Pm1DoneEvent ev;
            assert(pm2w2.runOnce(amdBus, cores, 100.0, 100).error == -ENODEV);
            const Pm2DoneResult pm2Done = pm2.onPm2Done(amdBus, cores, ev);
            assert(pm2Done.status.error == -ENODEV && !pm2Done.workerRestarted);

            IntelPm3Worker2 pm3w2;
            IntelPm3Monitor pm3;
            assert(pm3.init(amdBus, cores, env, true).status.error == -ENODEV);
            assert(pm3w2.runOnce(amdBus, cores, 100.0, 100, &memCfg, true).error == -ENODEV);
            const Pm3DoneResult pm3Done = pm3.onPm2Done(amdBus, cores, ev, &memCfg, 2u);
            assert(pm3Done.status.error == -ENODEV && !pm3Done.workerRestarted);
        }

        // Group F: HEDT Skew, FreqValid, Launch Audit
        {
            assert(IntelHedtWindowTool::applyVoltageSkew(
                amdBus, cores, 1200.0, HedtVoltageSkewMode::NormalLinearSkew).status.error == -ENODEV);
            assert(IntelHedtWindowTool::applyRatioSkew(amdBus, cores, 50u, 25).status.error == -ENODEV);

            FreqValidTool fv;
            assert(fv.init(amdBus, cpus).error == -ENODEV && !fv.initialized());
            FreqValidRequest fvReq;
            fvReq.targetCpuIndex = 0u; fvReq.baseRatio = 30u; fvReq.validationRatio = 60u;
            assert(fv.applyValidation(amdBus, env, fvReq).error == -ENODEV);

            S04bLaunchContext baseCtx; // isAmd == false -> auto-detected from AMD CPUID!
            assert(evaluateS04bMainWindowLaunch(baseCtx, "HGS", &amdBus).error == -ENODEV);
            assert(evaluateS04bMainWindowLaunch(baseCtx, "Perf_Metrics", &amdBus).error == -ENODEV);
            assert(evaluateS04bMainWindowLaunch(baseCtx, "Monitoring", &amdBus).error == -ENODEV);
            assert(evaluateS04bMainWindowLaunch(baseCtx, "Intel_Perf_Bais", &amdBus).error == -ENODEV);
            assert(evaluateS04bMainWindowLaunch(baseCtx, "Freq_Validation", &amdBus).error == -ENODEV);
            assert(evaluateS04bMainWindowLaunch(baseCtx, "ARC_OC", &amdBus).allowed);
        }

        // Strict ZERO hardware I/O assertion across EVERY call above!
        assert(amdBus.totalNonCpuidOps() == 0u);
        assert(amdBus.msrReads == 0u);
        assert(amdBus.writes.empty());
        assert(amdBus.ocmbReads == 0u);
        assert(amdBus.ocmbWrites.empty());
        assert(amdBus.clk.delays.empty());
        assert(vrm1.readCount == 0u && vrm1.writeHistory.empty());
        assert(vrm2.readCount == 0u && vrm2.writeHistory.empty());
        assert(smbus.readCount == 0u && smbus.byteWrites.empty());
        assert(memCfg.maxOutCalls == 0u && memCfg.ufsCalls.empty() && memCfg.trlCalls.empty());

        // Exempt ArcOcTool still works cleanly (discrete Intel Arc GPUs run on AMD hosts!)
        {
            MockWorkingIgcl igcl;
            ArcOcTool arc;
            assert(arc.init(igcl).error == 0 && arc.initialized());
            std::string summary;
            assert(arc.refresh(igcl, summary).error == 0);
            ArcOcApplyRequest req;
            req.freqOffsetMhz = 100.0; req.powerLimitW = 200.0; req.tempLimitC = 85.0;
            assert(arc.apply(igcl, req).error == 0 && igcl.applyCount == 1u);
            arc.close(igcl);
            assert(igcl.closed);
        }

        // Positive GenuineIntel CPUID sanity check
        {
            MockBus intelBus;
            intelBus.setIntelCpuid();
            intelBus.setMsr(0u, kMsrSpecCtrl, 0x05ULL);
            intelBus.setMsr(0u, kMsrPerfCapabilities, 1ULL << 15);
            intelBus.ocmbByCmd[0x80000026u] = OcmbScriptReply(0u, 0u, 0u, false);
            bool sup = false;
            assert(IntelHgsTool::probeSupport(intelBus, -1, sup).error == 0 && sup);
            bool avail = false;
            assert(IntelPerfMetricTool::isAvailable(intelBus, avail) == 0 && avail);
            assert(IntelPerfBiasTool::apply(intelBus, {0u}, true).error == 0);
            assert(intelBus.getMsr(0u, kMsrSpecCtrl) == 0x07ULL);
        }
    }
}

void testR16Pm0LiveRaplAndIntelGenGuards() {
    // 1. Live RAPL MSR 0x606 + measured dtSec + 32-bit rollover + mock safety
    {
        MockBus bus;
        bus.setIntelCpuidLeaf1(0x000806F8u); // SPR-WS 06_8F: PM0 works on all Intel gens!
        bus.setMsr(0u, kMsrUcodeRev, 0x000002B0ULL << 32);
        bus.setMsr(0u, kMsrRaplPowerUnit, 0x00000000000a0e03ULL); // ESU = 14 -> 2^-14 J
        bus.setMsr(0u, kMsrPkgEnergyStatus, 0x00000000e59730dbULL);
        bus.setMsr(0u, kMsrPerfStatus, (10240ULL << 32) | (48ULL << 8));
        bus.setMsr(0u, kMsrThermStatus, 35ULL << 16);

        std::vector<CoreDescriptor> cores(1);
        cores[0].cpuIndex = 0u;
        cores[0].fusedRatio = 48u;

        IntelPm0Monitor pm0;
        IntelPm0StaticSnapshot snap;
        assert(pm0.init(bus, false, snap).error == 0);
        assert(snap.hasRaplEnergyUnit);
        assert(snap.raplEnergyStatusUnits == 14u);
        assert(approxEq(snap.raplEnergyUnitJoules, 1.0 / 16384.0, 1e-12));

        // Exact live Xeon w7-2595X golden vector: 271.773 ms -> 474.77 W
        assert(bus.clk.delayUs(271773u) == 0);
        bus.setMsr(0u, kMsrPkgEnergyStatus, 0x00000000e5b772cfULL);
        const IntelPm0TickOutput t1 = pm0.tick(bus, cores, 100.0, 100, 0.0, 0, 0);
        assert(t1.error == 0);
        assert(t1.energyDeltaRaw == 2114036u);
        assert(approxEq(t1.measuredDtSec, 0.271773, 1e-6));
        assert(approxEq(t1.energyUnitUsedJoules, 1.0 / 16384.0, 1e-12));
        assert(approxEq(t1.packagePowerW, 474.7731, 0.1));

        // 32-bit wrap-around: 0xfffff000 -> 0x00001000 (delta = 0x2000 = 8192) over 100 ms -> 5.0 W
        bus.setMsr(0u, kMsrPkgEnergyStatus, 0x00000000fffff000ULL);
        assert(pm0.init(bus, false, snap).error == 0);
        assert(bus.clk.delayUs(100000u) == 0);
        bus.setMsr(0u, kMsrPkgEnergyStatus, 0x0000000000001000ULL);
        const IntelPm0TickOutput tWrap = pm0.tick(bus, cores, 100.0, 100, 0.0, 0, 0);
        assert(tWrap.error == 0);
        assert(tWrap.energyDeltaRaw == 8192u);
        assert(approxEq(tWrap.measuredDtSec, 0.1, 1e-6));
        assert(approxEq(tWrap.packagePowerW, 5.0, 1e-4));

        // Explicit positive energyUnitJoules overrides MSR 0x606
        assert(bus.clk.delayUs(500000u) == 0);
        bus.setMsr(0u, kMsrPkgEnergyStatus, 0x00000000000013e8ULL); // +1000 counts over 0.5 s
        const IntelPm0TickOutput tOverride = pm0.tick(bus, cores, 100.0, 100, 0.001, 0, 0);
        assert(tOverride.error == 0);
        assert(tOverride.energyDeltaRaw == 1000u);
        assert(approxEq(tOverride.energyUnitUsedJoules, 0.001, 1e-12));
        assert(approxEq(tOverride.packagePowerW, 2.0, 1e-4));

        // Mock safety: MSR 0x606 == 0 or ESU == 0 -> hasRaplEnergyUnit == false, fallback 2^-14 & dtSec == 1.0
        MockBus mockZero;
        mockZero.setMsr(0u, kMsrRaplPowerUnit, 0x00000000000a0003ULL); // ESU bits [12:8] == 0
        mockZero.setMsr(0u, kMsrPkgEnergyStatus, 1000ULL);
        mockZero.setMsr(0u, kMsrPerfStatus, (10240ULL << 32) | (48ULL << 8));
        mockZero.setMsr(0u, kMsrThermStatus, 35ULL << 16);
        IntelPm0Monitor pm0Mock;
        IntelPm0StaticSnapshot snapZero;
        assert(pm0Mock.init(mockZero, false, snapZero).error == 0);
        assert(!snapZero.hasRaplEnergyUnit && snapZero.raplEnergyStatusUnits == 0u);
        mockZero.setMsr(0u, kMsrPkgEnergyStatus, 2600ULL); // static MockClock (dtUs == 0 -> dtSec == 1.0)
        const IntelPm0TickOutput tMock = pm0Mock.tick(mockZero, cores, 100.0, 100, 0.0625, 0, 0);
        assert(tMock.error == 0);
        assert(approxEq(tMock.measuredDtSec, 1.0, 1e-9));
        assert(approxEq(tMock.packagePowerW, 100.0, 1e-4));
    }

    // 2. D08 Intel Generation Guards on SPR-WS (06_8F = 0x000806F8) -> -ENODEV with 0 HW ops!
    {
        MockBus sprBus;
        sprBus.setIntelCpuidLeaf1(0x000806F8u);
        sprBus.setMsr(0u, kMsrCorePllRatioVolt, (500ULL << 16) | 330ULL); // Canary: MUST NOT be read!
        sprBus.setMsr(0u, kMsrPerfStatus, (10240ULL << 32) | (52ULL << 8));
        sprBus.setMsr(0u, kMsrThermStatus, 35ULL << 16);
        sprBus.setMsr(0u, kMsrSpecCtrl, 0x05ULL);

        MockVrm vrm1, vrm2;
        MockSmbus smbus;
        MockMemCfg memCfg;
        MockProfileStore store;
        store.files["adl.sav"] = {'1','3','0','0','\n','1','1','0','0','\n','1','1','5','0','\n',
                                  '1','1','8','0','\n','5','2','\n','4','2','\n','4','4','\n'};
        store.files["arl.sav"] = {'1','3','0','0','\n','1','2','5','0','\n','1','1','0','0','\n',
                                  '1','1','5','0','\n','1','8','0','0','\n','5','5','\n','4','4','\n','4','0','\n'};
        std::vector<CoreDescriptor> cores(2);
        cores[0].cpuIndex = 0u; cores[0].physId = 1u; cores[0].isPCore = true;  cores[0].fusedRatio = 50u;
        cores[1].cpuIndex = 1u; cores[1].physId = 2u; cores[1].isPCore = false; cores[1].fusedRatio = 40u;

        // rdCorePllRatioVoltageNew refused on SPR-WS with 0 MSR ops
        double pllF = 0.0;
        int pllV = 0;
        assert(rdCorePllRatioVoltageNew(sprBus, 0u, pllF, pllV) == -ENODEV);
        assert(sprBus.totalNonCpuidOps() == 0u);

        // GnrSpPerfBiasTool refused on SPR-WS with 0 MSR writes
        assert(GnrSpPerfBiasTool::apply(sprBus, {0u, 1u}, GnrSpPerfBiasPreset::GbBias).error == -ENODEV);
        assert(sprBus.totalNonCpuidOps() == 0u);

        // AdlXocController refused on SPR-WS with 0 HW ops (offline save/load stay exempt!)
        {
            AdlXocController adl;
            AdlXocProfile p; p.pRatio = 50; p.eRatio = 40; p.ringRatio = 42;
            adl.setState(p);
            adl.setXocRiskyChecked(true);
            AdlXocVoltages av; av.vcoreMv = 1350; av.applyVcore = true;
            assert(adl.patchitIn(sprBus, vrm1, 0).error == -ENODEV);
            assert(adl.patchitOut(sprBus, vrm1).error == -ENODEV);
            assert(adl.stepBigCoreRatio(sprBus, vrm1, 1, 25).error == -ENODEV);
            assert(adl.stepSmallCoreRatio(sprBus, 1).error == -ENODEV);
            assert(adl.stepRingRatio(sprBus, 1).error == -ENODEV);
            assert(adl.applyVoltages(sprBus, vrm1, vrm2, av).error == -ENODEV);
            assert(adl.loadProfile(store, "adl.sav", &sprBus, &vrm1, &vrm2).error == -ENODEV);
            assert(adl.saveProfile(store, "adl_out.sav").error == 0);
            assert(adl.loadProfile(store, "adl.sav", nullptr, nullptr, nullptr).error == 0);
        }

        // ArlXocController refused on SPR-WS with 0 HW ops (offline save/load stay exempt!)
        {
            ArlXocController arl;
            ArlXocProfile p; p.pRatio = 55.0; p.eRatio = 44.0; p.ringRatio = 40;
            arl.setState(p);
            ArlXocVoltageInputs vin; vin.vcoreIn = "1300";
            assert(arl.init(sprBus, vrm1).error == -ENODEV);
            assert(arl.stepBigCoreRatio(sprBus, cores, 1).error == -ENODEV);
            assert(arl.stepSmallCoreRatio(sprBus, 1).error == -ENODEV);
            assert(arl.stepRingRatio(sprBus, 1).error == -ENODEV);
            assert(arl.applyVoltages(sprBus, vrm1, smbus, cores, vin).error == -ENODEV);
            assert(arl.loadProfile(store, "arl.sav", sprBus, vrm1, smbus, cores).error == -ENODEV);
            assert(arl.saveProfile(store, "arl_out.sav").error == 0);
            assert(arl.loadProfile(store, "arl.sav").error == 0);
        }

        // GnrXocController refused on SPR-WS with 0 HW ops (offline predictMinus110CR23Voltage stays exempt!)
        {
            GnrXocController gnr;
            GnrXocManualVoltages gv; gv.vcoreMv = 1300; gv.applyVcore = true;
            GnrXocR23Config r23;
            assert(gnr.init(sprBus, vrm1).error == -ENODEV);
            assert(gnr.stepCoreRatio(sprBus, cores, 1).error == -ENODEV);
            assert(gnr.stepRingRatio(sprBus, memCfg, 1, 1u).error == -ENODEV);
            assert(gnr.applyManualVoltages(sprBus, vrm1, cores, gv).error == -ENODEV);
            assert(gnr.applyMinus110CR23Config(sprBus, cores, r23).status.error == -ENODEV);
            int br = 0, perr = 0; bool q08 = false;
            const double mv = GnrXocController::predictMinus110CR23Voltage(
                5500.0, 48.0, 1050.0, 100.0, 5500.0, 5800.0, ExecutionMode::SafeHardwareWrite, br, perr, q08);
            assert(perr == 0 && mv > 0.0);
        }

        // NvlXocController + writeNvlOcTurboRatioLimitsOcmb refused on SPR-WS with 0 HW ops
        {
            NvlXocController nvl;
            NvlXocProfile p; p.pRatio = 55.0; p.eRatio = 44.0; p.ringRatio = 40;
            nvl.setState(p);
            NvlXocVoltageInputs vin; vin.vcoreIn = "1350";
            assert(nvl.init(sprBus, vrm1, memCfg, 0).error == -ENODEV);
            assert(nvl.refresh(sprBus, vrm1, smbus, cores, 2u).error == -ENODEV);
            assert(nvl.stepPCoreRatio(sprBus, memCfg, cores, 1, 2u).error == -ENODEV);
            assert(nvl.stepECoreRatio(sprBus, memCfg, cores, 1, 2u).error == -ENODEV);
            assert(nvl.stepRingRatio(sprBus, memCfg, 1, 2u, ExecutionMode::SafeHardwareWrite, &cores).error == -ENODEV);
            assert(nvl.applyVoltages(sprBus, vrm1, smbus, cores, vin, 2u).error == -ENODEV);
            assert(nvl.loadProfile(store, "arl.sav", sprBus, vrm1, smbus, memCfg, cores, 2u).error == -ENODEV);
            assert(writeNvlOcTurboRatioLimitsOcmb(sprBus, false, 0u, {50u}) == -ENODEV);
            assert(nvl.saveProfile(store, "nvl_out.sav").error == 0);
        }

        // ZERO HW ops across ALL SPR-WS refusals!
        assert(sprBus.totalNonCpuidOps() == 0u);
        assert(vrm1.readCount == 0u && vrm1.writeHistory.empty());
        assert(vrm2.readCount == 0u && vrm2.writeHistory.empty());
        assert(smbus.readCount == 0u && smbus.byteWrites.empty());
        assert(memCfg.maxOutCalls == 0u && memCfg.ufsCalls.empty() && memCfg.trlCalls.empty());

        // pm3 gracefully falls back to MSR 0x198 on SPR-WS WITHOUT ever touching MSR 0x196!
        {
            MockPlatformEnv env;
            IntelPm3Monitor pm3;
            const Pm3InitResult p3Init = pm3.init(sprBus, cores, env, false);
            assert(p3Init.status.error == 0);
            assert(p3Init.pllFastPathFlag == 0u && !pm3.usesMsr196FastPath());
            IntelPm3Worker2 pm3w2;
            const PmCoreSampleBatch b3 = pm3w2.runOnce(sprBus, {cores[0]}, 100.0, 100, nullptr, false);
            assert(b3.error == 0 && b3.cores.size() == 1u);
            assert(!b3.cores[0].usedMsr196);
            assert(b3.cores[0].freqMhz == 5200);
            for (std::size_t i = 0; i < sprBus.msrReadRegs.size(); ++i) {
                assert(sprBus.msrReadRegs[i] != kMsrCorePllRatioVolt);
            }
        }

        // Intel & ARL PerfBias remain EXEMPT on SPR-WS!
        assert(IntelPerfBiasTool::apply(sprBus, {0u}, true).error == 0);
        assert(ArlPerfBiasTool::apply(sprBus, cores, ArlPerfBiasPreset::Default).error == 0);
    }

    // 3. Positive matching generation matrix (ADL / ARL / GNR / NVL)
    {
        MockVrm vrm;
        MockMemCfg memCfg;
        std::vector<CoreDescriptor> cores(1);
        cores[0].cpuIndex = 0u; cores[0].isPCore = true;

        // ADL/RPL (06_B7)
        MockBus adlBus;
        adlBus.setIntelCpuidLeaf1(0x000B0671u);
        AdlXocController adl;
        AdlXocProfile ap; ap.eRatio = 40; adl.setState(ap);
        assert(adl.stepSmallCoreRatio(adlBus, 1).error == 0);
        ArlXocController arl;
        assert(arl.init(adlBus, vrm).error == -ENODEV);
        assert(GnrSpPerfBiasTool::apply(adlBus, {0u}, GnrSpPerfBiasPreset::Default).error == -ENODEV);
        double f = 0.0; int v = 0;
        assert(rdCorePllRatioVoltageNew(adlBus, 0u, f, v) == -ENODEV);

        // ARL (06_C6)
        MockBus arlBus;
        arlBus.setIntelCpuidLeaf1(0x000C0662u);
        ArlXocProfile arlp; arlp.eRatio = 40.0; arl.setState(arlp);
        assert(arl.stepSmallCoreRatio(arlBus, 1).error == 0);
        assert(adl.stepSmallCoreRatio(arlBus, 1).error == -ENODEV);
        assert(rdCorePllRatioVoltageNew(arlBus, 0u, f, v) == -ENODEV);

        // GNR (06_AD)
        MockBus gnrBus;
        gnrBus.setIntelCpuidLeaf1(0x000A06D1u);
        gnrBus.setMsr(0u, kMsrCorePllRatioVolt, (480ULL << 16) | 300ULL);
        GnrXocController gnr;
        assert(gnr.init(gnrBus, vrm).error == 0);
        assert(GnrSpPerfBiasTool::apply(gnrBus, {0u}, GnrSpPerfBiasPreset::Default).error == 0);
        assert(rdCorePllRatioVoltageNew(gnrBus, 0u, f, v) == 0 && f > 4900.0 && v == 1200);
        assert(adl.stepSmallCoreRatio(gnrBus, 1).error == -ENODEV);
        NvlXocController nvl;
        assert(nvl.init(gnrBus, vrm, memCfg, 0).error == -ENODEV);

        // NVL (future Fam 6 Model 0xD7)
        MockBus nvlBus;
        nvlBus.setIntelCpuidLeaf1(0x000D0670u);
        nvlBus.setMsr(0u, kMsrCorePllRatioVolt, (500ULL << 16) | 330ULL);
        assert(nvl.init(nvlBus, vrm, memCfg, 0).error == 0);
        assert(writeNvlOcTurboRatioLimitsOcmb(nvlBus, false, 0u, {50u}) == 0);
        assert(rdCorePllRatioVoltageNew(nvlBus, 0u, f, v) == 0 && f > 5400.0 && v == 1250);
        assert(gnr.init(nvlBus, vrm).error == -ENODEV);
        assert(GnrSpPerfBiasTool::apply(nvlBus, {0u}, GnrSpPerfBiasPreset::Default).error == -ENODEV);
    }
}

} // namespace

int main() {
    testCatalogAndActionRegistry();
    testMainWindowLaunchGuards();
    testSharedCodecsAndGranularHelper();
    testAdlXoc();
    testArlXocAndQ04Fix();
    testGnrXocAndQ08Fix();
    testNvlXocAll7R8Diffs();
    testIntelPm0Pm2Pm3AndQ11Fix();
    testPerfBiasToolsAllPresets();
    testHgsPerfMetricHedtFreqValidReportArcOc();
    testExtendedStepAndBoundaryPaths();
    testDeepReaD08Regressions();
    testR10Wave2Regressions();
    testR16Pm0LiveRaplAndIntelGenGuards();

    std::cout << "r84_s04b_core_test: 14 scenario groups passed (20 classes, 16 actions, Q01/Q02/Q04/Q08/Q09/Q11 + D08-BUG-1..3 + R10-Wave2 + R16 RAPL/GenGuards verified)\n";
    return 0;
}
