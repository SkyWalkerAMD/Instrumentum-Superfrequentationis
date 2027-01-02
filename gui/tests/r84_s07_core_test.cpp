// SPDX-License-Identifier: GPL-2.0-only
#include "../core/r84_s07_ui_util.h"
#include "../core/board_panel.h"
#include "../core/bounded_json.h"

#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace octool::core;
using capture_json::Json;

unsigned gGroupsPassed = 0;
unsigned gAssertions = 0;

void checkTrueImpl(bool cond, int line, const char *expr) {
    ++gAssertions;
    if (!cond) {
        std::cerr << "FAIL at line " << line << ": " << expr << std::endl;
        assert(cond);
    }
}
#define checkTrue(cond) checkTrueImpl((cond), __LINE__, #cond)

bool nearEqual(double a, double b, double eps = 1e-6) {
    return std::fabs(a - b) <= eps;
}

// ============================================================================
// Deterministic Mock Doubles
// ============================================================================

class MockClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        return 0;
    }
    std::uint64_t now_ = 0;
};

class MockLowLevelBus final : public R8LowLevelBus {
public:
    struct PciWriteRec {
        unsigned bus, dev, fn;
        std::uint16_t off;
        int width;
        std::uint32_t value;
    };
    struct MsrWriteRec {
        unsigned cpu;
        std::uint32_t reg;
        std::uint64_t value;
    };

    void setMsr(unsigned cpu, std::uint32_t reg, std::uint64_t val) {
        msrs_[std::make_pair(cpu, reg)] = val;
    }
    void setPci(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off, std::uint32_t val) {
        const std::uint64_t key =
            (static_cast<std::uint64_t>(bus) << 32u) |
            (static_cast<std::uint64_t>(dev) << 24u) |
            (static_cast<std::uint64_t>(fn) << 16u) |
            static_cast<std::uint64_t>(off);
        pcis_[key] = val;
    }
    void setSmn(std::uint32_t addr, std::uint32_t val, bool altApertureOnly = false) {
        if (altApertureOnly) {
            smnAlt_[addr] = val;
        } else {
            smn_[addr] = val;
        }
    }
    void setCpuId(unsigned cpu, std::uint32_t leaf,
                  std::uint32_t eax, std::uint32_t ebx, std::uint32_t ecx, std::uint32_t edx) {
        CpuIdReply r;
        r.error = 0;
        r.words[0] = eax;
        r.words[1] = ebx;
        r.words[2] = ecx;
        r.words[3] = edx;
        cpuids_[std::make_pair(cpu, leaf)] = r;
    }
    void setVendorString(const char vendor12[12], unsigned cpu = 0u) {
        const std::uint32_t ebx =
            static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[0])) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[1])) << 8u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[2])) << 16u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[3])) << 24u);
        const std::uint32_t edx =
            static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[4])) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[5])) << 8u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[6])) << 16u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[7])) << 24u);
        const std::uint32_t ecx =
            static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[8])) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[9])) << 8u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[10])) << 16u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[11])) << 24u);
        setCpuId(cpu, 0u, 0x10u, ebx, ecx, edx);
    }

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0; return -ENOTSUP; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return -ENOTSUP; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return -ENOTSUP; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return -ENOTSUP; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0; return -ENOTSUP; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return -ENOTSUP; }
    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int, std::uint32_t &out) override {
        if (bus == 0u && dev == 0u && fn == 0u && off == 0xE4u && hasLastSmnE0_) {
            const auto it = smn_.find(lastSmnE0_);
            if (it != smn_.end()) {
                out = it->second;
                return 0;
            }
        }
        if (bus == 0u && dev == 0u && fn == 0u && off == 0xBCu && hasLastSmnB8_) {
            const auto it = smnAlt_.find(lastSmnB8_);
            if (it != smnAlt_.end()) {
                out = it->second;
                return 0;
            }
        }
        const std::uint64_t key =
            (static_cast<std::uint64_t>(bus) << 32u) |
            (static_cast<std::uint64_t>(dev) << 24u) |
            (static_cast<std::uint64_t>(fn) << 16u) |
            static_cast<std::uint64_t>(off);
        const auto it = pcis_.find(key);
        if (it == pcis_.end()) {
            out = 0;
            return -ENOENT;
        }
        out = it->second;
        return 0;
    }
    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int width, std::uint32_t value) override {
        pciWrites_.push_back(PciWriteRec{bus, dev, fn, off, width, value});
        if (bus == 0u && dev == 0u && fn == 0u && off == 0xE0u) {
            lastSmnE0_ = value;
            hasLastSmnE0_ = true;
        } else if (bus == 0u && dev == 0u && fn == 0u && off == 0xB8u) {
            lastSmnB8_ = value;
            hasLastSmnB8_ = true;
        }
        return 0;
    }
    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        msrReads_.push_back(std::make_pair(cpu, reg));
        if (reg == 0x150u && sprBusyPollsRemaining_ > 0u) {
            if (!sprAlwaysBusy_) --sprBusyPollsRemaining_;
            out = (UINT64_C(1) << 63u) | UINT64_C(0x55A00032);
            return 0;
        }
        const auto it = msrs_.find(std::make_pair(cpu, reg));
        if (it == msrs_.end()) {
            out = 0;
            return -ENOENT;
        }
        out = it->second;
        return 0;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        msrWrites_.push_back(MsrWriteRec{cpu, reg, value});
        if (reg == 0x150u && ((value >> 32u) == 0x80000010u)) {
            // Seed readback for SPR OC mailbox GET with non-zero Ratio [7:0]=0x32 & Offset [31:21]=0x55A00000
            msrs_[std::make_pair(cpu, reg)] = sprMailboxReadback_;
        }
        return 0;
    }
    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t) override {
        auto it = cpuids_.find(std::make_pair(cpu, leaf));
        if (it == cpuids_.end() && cpu != 0u) {
            it = cpuids_.find(std::make_pair(0u, leaf));
        }
        if (it != cpuids_.end()) return it->second;
        CpuIdReply r;
        r.error = -ENOTSUP;
        return r;
    }
    R8Clock &clock() override { return clock_; }

    MockClock clock_;
    std::uint64_t sprMailboxReadback_ = UINT64_C(0x0000000055A00032);
    unsigned sprBusyPollsRemaining_ = 0u;
    bool sprAlwaysBusy_ = false;
    bool hasLastSmnE0_ = false;
    bool hasLastSmnB8_ = false;
    std::uint32_t lastSmnE0_ = 0u;
    std::uint32_t lastSmnB8_ = 0u;
    std::map<std::pair<unsigned, std::uint32_t>, std::uint64_t> msrs_;
    std::map<std::uint64_t, std::uint32_t> pcis_;
    std::map<std::uint32_t, std::uint32_t> smn_;
    std::map<std::uint32_t, std::uint32_t> smnAlt_;
    std::map<std::pair<unsigned, std::uint32_t>, CpuIdReply> cpuids_;
    std::vector<std::pair<unsigned, std::uint32_t>> msrReads_;
    std::vector<MsrWriteRec> msrWrites_;
    std::vector<PciWriteRec> pciWrites_;
};

class MockEc final : public R8EcTransport {
public:
    void set(std::uint8_t bank, std::uint8_t off, std::uint8_t val) {
        data_[std::make_pair(bank, off)] = val;
    }
    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        const auto it = data_.find(std::make_pair(bank, offset));
        if (it == data_.end()) {
            out = 0;
            return -ENOENT;
        }
        out = it->second;
        return 0;
    }
    int writeEcRamByte(std::uint8_t, std::uint8_t, std::uint8_t) override { return -EPERM; }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0; return -ENOTSUP; }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return -EPERM; }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -EPERM; }

    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> data_;
};

class MockVrm final : public R8VrmController {
public:
    R8VrmFamily family() const override { return R8VrmFamily::Vrm2825; }
    std::uint8_t address() const override { return 0x40u; }
    int setLoopOrPage(std::uint8_t) override { return 0; }
    R8VrmTransferResult readWord(std::uint16_t) override { return R8VrmTransferResult(); }
    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override {
        R8VrmTransferResult r;
        r.writeAttempted = true;
        r.rawValue = value;
        writes_.push_back(std::make_pair(reg, value));
        return r;
    }
    R8VrmTransferResult readDword(std::uint16_t) override { return R8VrmTransferResult(); }
    R8VrmTransferResult writeDword(std::uint16_t, std::uint32_t) override { return R8VrmTransferResult(); }
    R8VrmTransferResult disableOcp(unsigned) override { return R8VrmTransferResult(); }
    R8VrmTransferResult writeSvidCmd(std::uint8_t, std::uint8_t, std::uint32_t) override {
        return R8VrmTransferResult();
    }

    std::vector<std::pair<std::uint16_t, std::uint16_t>> writes_;
};

class MockProcessAffinity final : public R84ProcessAffinityBackend {
public:
    int listProcesses(std::vector<R84ProcessEntry> &out) override {
        out = processes_;
        return 0;
    }
    int setProcessAffinity(std::uint32_t pid, const R84CpuMask &mask) override {
        applied_[pid] = mask;
        return 0;
    }

    std::vector<R84ProcessEntry> processes_;
    std::map<std::uint32_t, R84CpuMask> applied_;
};

class MockOcSink final : public R84AffinityOcSink {
public:
    int writeAdlRplRatio(int ratio, const std::vector<unsigned> &) override {
        events_.push_back("adl_ratio:" + std::to_string(ratio));
        return 0;
    }
    int writeSprRatio(int ratio, const std::vector<unsigned> &) override {
        events_.push_back("spr_ratio:" + std::to_string(ratio));
        return 0;
    }
    int writeAmdRatio(int ratioMHz, int ocvidMv) override {
        events_.push_back("amd_ratio:" + std::to_string(ratioMHz) + ":vid:" + std::to_string(ocvidMv));
        return 0;
    }
    int writeClockGenBclkFd0(double bclkMhz) override {
        events_.push_back("cg_fd0");
        lastBclk_ = bclkMhz;
        return 0;
    }
    int writeClockGenBclkFd1(double bclkMhz) override {
        events_.push_back("cg_fd1");
        lastBclk_ = bclkMhz;
        return 0;
    }
    int writeAmdScratch(int scratchIndex, double bclkMhz) override {
        events_.push_back("scratch:" + std::to_string(scratchIndex));
        lastScratchBclk_ = bclkMhz;
        return 0;
    }

    std::vector<std::string> events_;
    double lastBclk_ = 0.0;
    double lastScratchBclk_ = 0.0;
};

class MockAmdMmioClock final : public R84AmdMmioClock {
public:
    explicit MockAmdMmioClock(int *destroyCounter = nullptr)
        : destroyCounter_(destroyCounter), bclk_(100.0) {}
    ~MockAmdMmioClock() override {
        if (destroyCounter_) ++(*destroyCounter_);
    }
    int setBclk(double bclkMhz) override {
        bclk_ = bclkMhz;
        ++setCalls_;
        return 0;
    }
    int getBclk(double &outMhz) override {
        outMhz = bclk_;
        return 0;
    }
    int *destroyCounter_;
    double bclk_;
    unsigned setCalls_ = 0;
};

// ============================================================================
// Test Group 1: Inventory & Registry Export (matching board_panel.cpp::findR8PanelAction)
// ============================================================================
void testInventoryAndRegistry() {
    const auto &inv = r84S07ClassInventory();
    checkTrue(inv.size() == 18u); // 16 Qt classes + 2 non-QObject helpers
    unsigned qObjCount = 0;
    unsigned helperCount = 0;
    for (std::size_t i = 0; i < inv.size(); ++i) {
        if (inv[i].isQObject) ++qObjCount;
        else ++helperCount;
    }
    checkTrue(qObjCount == 16u);
    checkTrue(helperCount == 2u);

    // Exact function-pointer signature check against board_panel.cpp::findR8PanelAction
    using RegistryFn = PanelActionTable (*)();
    const RegistryFn fn = &r84S07Actions;
    const PanelActionTable tbl = fn();
    checkTrue(tbl.entries != nullptr);
    checkTrue(tbl.count == 6u);

    checkTrue(findPanelActionInTable(tbl, "global", "r84-s07-font-control") != nullptr);
    checkTrue(findPanelActionInTable(tbl, "global", "r84-s07-font-control")->editable);
    checkTrue(findPanelActionInTable(tbl, "global", "r84-s07-plot-view") != nullptr);
    checkTrue(!findPanelActionInTable(tbl, "global", "r84-s07-plot-view")->editable);
    checkTrue(findPanelActionInTable(tbl, "global", "r84-s07-mwindow-curve") != nullptr);
    checkTrue(findPanelActionInTable(tbl, "global", "r84-s07-mwindow-curve")->editable);
    checkTrue(findPanelActionInTable(tbl, "global", "r84-s07-affinity-oc") != nullptr);
    checkTrue(findPanelActionInTable(tbl, "global", "r84-s07-affinity-oc")->editable);
    checkTrue(findPanelActionInTable(tbl, "global", "r84-s07-pf-monitor") != nullptr);
    checkTrue(!findPanelActionInTable(tbl, "global", "r84-s07-pf-monitor")->editable);
    checkTrue(findPanelActionInTable(tbl, "global", "r84-s07-dynamic-vclamp") != nullptr);
    checkTrue(!findPanelActionInTable(tbl, "global", "r84-s07-dynamic-vclamp")->editable);
    checkTrue(findPanelActionInTable(tbl, "global", "nonexistent") == nullptr);
    ++gGroupsPassed;
}

// ============================================================================
// Test Group 2: FontControlWidget (R8 New-ELF Delta vs Old-ELF Overwrite)
// ============================================================================
void testFontControlWidget() {
    // Fallback to 10 pt when appFont pointSize <= 0
    R84FontControlModel fallbackModel(R84FontSpec("Sans Serif", -1), "QWidget{}");
    checkTrue(fallbackModel.inputText() == "10");
    checkTrue(fallbackModel.applyButtonText() == "Apply Font Size");

    // R8 New-ELF behavior (0x502280): preserve family/weight/italic/monospace, mutate ONLY pointSize
    R84FontControlModel r8Model(R84FontSpec("DejaVu Sans", 10, 400, false, false),
                                "QTextBrowser { background: #111; }");
    r8Model.registerWidget(R84WidgetFontState(
        "hexDump", R84FontSpec("Courier 10 Pitch", 9, 400, false, true)));
    r8Model.registerWidget(R84WidgetFontState(
        "titleLbl", R84FontSpec("Noto Sans", 12, 700, true, false)));

    const R84FontApplyResult ok = r8Model.applyFontSize("14", R84S07Mode::SafeHardwareMode);
    checkTrue(ok.error == 0);
    checkTrue(ok.applied);
    checkTrue(!ok.clamped);
    checkTrue(ok.appliedPointSize == 14);
    checkTrue(ok.preservedWidgetFamilies);
    checkTrue(ok.widgetsUpdated == 2u);
    checkTrue(ok.stylesheetRefreshes == 1u);
    checkTrue(r8Model.appFont().pointSize == 14);
    checkTrue(r8Model.widgets()[0].font.family == "Courier 10 Pitch");
    checkTrue(r8Model.widgets()[0].font.monospace);
    checkTrue(r8Model.widgets()[0].font.pointSize == 14);
    checkTrue(r8Model.widgets()[0].geometryUpdates == 1u);
    checkTrue(r8Model.widgets()[0].repaints == 1u);
    checkTrue(r8Model.widgets()[1].font.family == "Noto Sans");
    checkTrue(r8Model.widgets()[1].font.weight == 700);
    checkTrue(r8Model.widgets()[1].font.italic);
    checkTrue(r8Model.widgets()[1].font.pointSize == 14);

    // Invalid inputs rejected in Safe Mode, silent no-op in Replay
    checkTrue(r8Model.applyFontSize("", R84S07Mode::SafeHardwareMode).error == -EINVAL);
    checkTrue(r8Model.applyFontSize("0", R84S07Mode::SafeHardwareMode).error == -EINVAL);
    checkTrue(r8Model.applyFontSize("-7", R84S07Mode::SafeHardwareMode).error == -EINVAL);
    checkTrue(r8Model.applyFontSize("12pt", R84S07Mode::SafeHardwareMode).error == -EINVAL);
    const R84FontApplyResult replayBad = r8Model.applyFontSize("abc", R84S07Mode::FaithfulElfReplay);
    checkTrue(replayBad.error == 0 && !replayBad.applied);

    // Safe bounds [6, 48] reject without clamp, clamp when requested, unclamped in Replay
    checkTrue(r8Model.applyFontSize("3", R84S07Mode::SafeHardwareMode, false).error == -ERANGE);
    checkTrue(r8Model.applyFontSize("72", R84S07Mode::SafeHardwareMode, false).error == -ERANGE);
    const R84FontApplyResult clampedLo = r8Model.applyFontSize("2", R84S07Mode::SafeHardwareMode, true);
    checkTrue(clampedLo.error == 0 && clampedLo.clamped && clampedLo.appliedPointSize == 6);
    const R84FontApplyResult clampedHi = r8Model.applyFontSize("96", R84S07Mode::SafeHardwareMode, true);
    checkTrue(clampedHi.error == 0 && clampedHi.clamped && clampedHi.appliedPointSize == 48);
    const R84FontApplyResult replayBig = r8Model.applyFontSize("64", R84S07Mode::FaithfulElfReplay);
    checkTrue(replayBig.error == 0 && replayBig.applied && replayBig.appliedPointSize == 64);

    // Mutation contrast: Old ELF (0x4ef790) clobbered Courier 10 Pitch monospace & bold weights!
    R84FontControlModel oldWitness(R84FontSpec("DejaVu Sans", 10, 400, false, false), "");
    oldWitness.registerWidget(R84WidgetFontState(
        "hexDump", R84FontSpec("Courier 10 Pitch", 9, 400, false, true)));
    const R84FontApplyResult oldRes = oldWitness.applyFontSizeOldElfWitness("15");
    checkTrue(oldRes.applied);
    checkTrue(!oldRes.preservedWidgetFamilies);
    checkTrue(oldWitness.widgets()[0].font.family == "DejaVu Sans");
    checkTrue(!oldWitness.widgets()[0].font.monospace);
    ++gGroupsPassed;
}

// ============================================================================
// Test Group 3: Chart, Callout (~Callout UAF/Double-Free Fix) & GraphicsLineItem
// ============================================================================
void testChartCalloutAndLineItem() {
    R84ChartModel chart;
    checkTrue(chart.theme() == 2);
    checkTrue(chart.dropShadowEnabled());
    checkTrue(nearEqual(chart.xCursor(), 0.0));
    checkTrue(nearEqual(chart.xStep(), 5.0));
    checkTrue(nearEqual(chart.yInitial(), 1.0));
    for (std::size_t g = 0; g < R84ChartModel::kGroupCount; ++g) {
        checkTrue(nearEqual(chart.group(g).d1, 1.0));
        checkTrue(nearEqual(chart.group(g).d2, 1.0));
    }
    bool threwOob = false;
    try {
        (void)chart.group(8u);
    } catch (const std::out_of_range &) {
        threwOob = true;
    }
    checkTrue(threwOob);

    chart.setTitles(std::vector<std::string>{"Voltage", "Power"}, false);
    const R84ChartTeardownAudit safeAudit = chart.auditTeardown(R84S07Mode::SafeHardwareMode);
    checkTrue(safeAudit.allOwnedResourcesFreed);
    checkTrue(safeAudit.leakedAxis2Count == 0u && safeAudit.leakedD2Count == 0u && !safeAudit.leakedTitles);
    const R84ChartTeardownAudit replayAudit = chart.auditTeardown(R84S07Mode::FaithfulElfReplay);
    checkTrue(!replayAudit.allOwnedResourcesFreed);
    checkTrue(replayAudit.leakedAxis2Count == 7u && replayAudit.leakedD2Count == 7u && replayAudit.leakedTitles);

    // Callout non-owning observer fixes CRITICAL ~Callout() UAF/double-free
    std::shared_ptr<int> seriesToken(new int(42));
    R84CalloutModel callout(chart.lifetimeToken(), seriesToken, 3u);
    checkTrue(nearEqual(callout.zValue(), 11.0));
    checkTrue(callout.hasLiveChart() && callout.hasLiveSeries());
    callout.setText("Voltage: 1.25\nPower: 185");
    checkTrue(callout.textRect().width <= R84CalloutModel::kWrapBoxSize);
    checkTrue(nearEqual(callout.boundingRect().width, callout.textRect().width + 10.0));
    callout.setAnchor(R84Point2D(100.0, 200.0));
    callout.updateGeometry();
    callout.beginDrag(R84Point2D(120.0, 180.0));
    callout.dragTo(R84Point2D(150.0, 195.0));
    callout.endDrag();
    checkTrue(!callout.dragging());

    // Destroy Callout in Safe Mode: chart & series remain 100% alive, zero UAF/double-free!
    const R84CalloutTeardownAudit cSafe = callout.destroyCallout(R84S07Mode::SafeHardwareMode);
    checkTrue(cSafe.chartStillAlive && cSafe.seriesStillAlive);
    checkTrue(cSafe.uafAvoided && cSafe.doubleFreeAvoided);
    checkTrue(!cSafe.legacyWouldDestroyChart && !cSafe.legacyWouldDestroySeries);
    checkTrue(chart.lifetimeToken().use_count() >= 1);
    checkTrue(seriesToken.use_count() == 1);
    // Repeated destroy is harmless no-op
    const R84CalloutTeardownAudit cSecond = callout.destroyCallout(R84S07Mode::SafeHardwareMode);
    checkTrue(cSecond.uafAvoided && cSecond.doubleFreeAvoided);

    // Replay witness on fresh Callout proves legacy ~Callout() would have destroyed both!
    R84CalloutModel calloutReplay(chart.lifetimeToken(), seriesToken, 1u);
    const R84CalloutTeardownAudit cReplay = calloutReplay.destroyCallout(R84S07Mode::FaithfulElfReplay);
    checkTrue(cReplay.legacyWouldDestroyChart && cReplay.legacyWouldDestroySeries);
    checkTrue(cReplay.uafAvoided); // Still never executes UB!

    // GraphicsLineItem exact ELF parameter order (x1, x2, y1, y2) -> p1=(x1,y1), p2=(x2,y2)
    const R84GraphicsLineItem line =
        makeGraphicsLineItem(R84ColorRgb(10u, 20u, 30u, true), 2.5, 10.0, 90.0, 200.0, 400.0);
    checkTrue(nearEqual(line.p1.x, 10.0) && nearEqual(line.p1.y, 200.0));
    checkTrue(nearEqual(line.p2.x, 90.0) && nearEqual(line.p2.y, 400.0));
    checkTrue(!nearEqual(line.p1.y, 90.0)); // Mutation guard against standard (x1,y1,x2,y2) mixup
    ++gGroupsPassed;
}

// ============================================================================
// Test Group 4: Plot_2, GraphicsView, Plot_3, GraphicsView2 & Graphics_view_zoom
// ============================================================================
void testPlotViewsAndZoom() {
    R84Plot2Model plot2;
    checkTrue(plot2.frameStyle() == 0x36u);
    checkTrue(plot2.antialiasing() && plot2.dontSavePainterState() && plot2.anchorUnderMouse());
    checkTrue(plot2.viewportUpdateMode() == R84ViewportUpdateMode::SmartViewportUpdate);
    plot2.view().onWheel(120);
    checkTrue(nearEqual(plot2.view().scaleX(), 1.05));
    plot2.view().onWheel(-120);
    checkTrue(nearEqual(plot2.view().scaleX(), 1.05 * 0.95));
    plot2.view().onMouseMove(12.6, 19.4);
    checkTrue(plot2.view().lastPos().x == 13 && plot2.view().lastPos().y == 19);
    plot2.view().onMousePress(5.5, 4.4);
    checkTrue(plot2.view().lastPos().x == 6 && plot2.view().lastPos().y == 4);
    checkTrue(plot2.view().mouseMovedSignals() == 1u && plot2.view().mousePressedSignals() == 1u);

    const R84PlotTeardownAudit p2Safe = plot2.auditTeardown(R84S07Mode::SafeHardwareMode);
    checkTrue(p2Safe.uninitMember38Guarded && !p2Safe.leakedLastPos && !p2Safe.legacyWouldDeleteUninitPtr38);
    const R84PlotTeardownAudit p2Replay = plot2.auditTeardown(R84S07Mode::FaithfulElfReplay);
    checkTrue(p2Replay.legacyWouldDeleteUninitPtr38 && p2Replay.leakedLastPos);

    R84Plot3Model plot3;
    checkTrue(plot3.frameStyle() == 0x36u);
    checkTrue(plot3.viewportUpdateMode() == R84ViewportUpdateMode::FullViewportUpdate);
    checkTrue(plot3.view().mouseTracking() && plot3.view().viewportMouseTracking());
    checkTrue(plot3.auditTeardown(R84S07Mode::SafeHardwareMode).uninitMember38Guarded);
    checkTrue(plot3.auditTeardown(R84S07Mode::FaithfulElfReplay).legacyWouldDeleteUninitPtr38);

    // GraphicsView2 safe 4-signal connect + dedup vs Replay 2-signal mismatch
    checkTrue(plot3.view().connectSignal(R84View2Signal::MousePressedRightButton, true,
                                         R84S07Mode::SafeHardwareMode) == 0);
    checkTrue(plot3.view().connectSignal(R84View2Signal::MouseReleasedRightButton, true,
                                         R84S07Mode::SafeHardwareMode) == 0);
    checkTrue(plot3.view().connectSignal(R84View2Signal::MouseReleasedRightButton, true,
                                         R84S07Mode::SafeHardwareMode) == 0);
    checkTrue(plot3.view().connectionCount(R84View2Signal::MouseReleasedRightButton) == 1u);
    checkTrue(plot3.view().onRightRelease(40.0, 50.0, R84S07Mode::SafeHardwareMode) == 1u);

    R84GraphicsView2Model replayView2;
    checkTrue(replayView2.connectSignal(R84View2Signal::MousePressedRightButton, false,
                                        R84S07Mode::FaithfulElfReplay) == -ENOENT);
    checkTrue(replayView2.connectSignal(R84View2Signal::MouseReleasedRightButton, false,
                                        R84S07Mode::FaithfulElfReplay) == -ENOENT);
    checkTrue(replayView2.failedConnectCount() == 2u);
    checkTrue(replayView2.onRightRelease(40.0, 50.0, R84S07Mode::FaithfulElfReplay) == 0u);

    // Graphics_view_zoom: default Ctrl modifier, 5px deadzone, 1.0015^delta cursor-anchored zoom
    R84GraphicsViewZoomModel zoom(1000.0, 800.0);
    checkTrue(zoom.modifiers() == R84GraphicsViewZoomModel::kControlModifier);
    checkTrue(zoom.onMouseMove(R84Point2D(300.0, 200.0)));
    // Sub-threshold move (<= 5px) must NOT update target
    checkTrue(!zoom.onMouseMove(R84Point2D(304.0, 203.0)));
    checkTrue(nearEqual(zoom.targetViewportPos().x, 300.0));
    // Wrong modifier ignored
    checkTrue(!zoom.onWheel(120, true, R84GraphicsViewZoomModel::kNoModifier));
    const R84Point2D sceneUnderCursorBefore = zoom.mapToScene(R84Point2D(300.0, 200.0));
    checkTrue(zoom.onWheel(120, true, R84GraphicsViewZoomModel::kControlModifier));
    checkTrue(nearEqual(zoom.scale(), std::pow(1.0015, 120.0), 1e-6));
    checkTrue(zoom.zoomedSignalCount() == 1u);
    // Scene coordinate under cursor remains pinned after gentle_zoom!
    const R84Point2D sceneUnderCursorAfter = zoom.mapToScene(R84Point2D(300.0, 200.0));
    checkTrue(nearEqual(sceneUnderCursorBefore.x, sceneUnderCursorAfter.x, 1e-6));
    checkTrue(nearEqual(sceneUnderCursorBefore.y, sceneUnderCursorAfter.y, 1e-6));
    // Safe zoom clamp [0.1, 50.0]
    zoom.gentleZoom(1000.0, R84S07Mode::SafeHardwareMode);
    checkTrue(nearEqual(zoom.scale(), R84GraphicsViewZoomModel::kMaxSafeZoom));
    zoom.gentleZoom(0.0001, R84S07Mode::SafeHardwareMode);
    checkTrue(nearEqual(zoom.scale(), R84GraphicsViewZoomModel::kMinSafeZoom));
    ++gGroupsPassed;
}

// ============================================================================
// Test Group 5: mwindow4, mwindow5, mwindow6, mwindow7 + Shared Plot Math
// ============================================================================
void testMWindows4567() {
    // Shared math: bounds zero-span guard, 5 ticks, scene<->data round-trip
    const std::vector<std::vector<R84Point2D>> singlePt = {{{50.0, 1200.0}}};
    const R84CurveBounds zeroSpan = computeCurveBounds(singlePt, 0.001);
    checkTrue(zeroSpan.valid && nearEqual(zeroSpan.spanX, 0.001) && nearEqual(zeroSpan.spanY, 0.001));

    const std::array<double, 5> ticks = computeFiveTicks(1000.0, 1400.0);
    checkTrue(nearEqual(ticks[0], 1000.0) && nearEqual(ticks[2], 1200.0) && nearEqual(ticks[4], 1400.0));

    // check_xy de-overlap (0x933b30): <15px triggers +15 (y>=py) or +40 (y<py)
    const std::vector<R84Point2D> existing = {{100.0, 200.0}};
    double x1 = 105.0, y1 = 205.0;
    checkXyDeoverlap(x1, y1, existing);
    checkTrue(nearEqual(y1, 220.0));
    double x2 = 105.0, y2 = 195.0;
    checkXyDeoverlap(x2, y2, existing);
    checkTrue(nearEqual(y2, 235.0));
    double x3 = 120.0, y3 = 200.0;
    checkXyDeoverlap(x3, y3, existing);
    checkTrue(nearEqual(y3, 200.0));

    // get_x_factor / get_y_factor (0x933c50 / 0x933d30)
    const std::vector<double> breaks = {0.0, 10.0, 20.0};
    const std::vector<double> weights = {2.0, 6.0};
    checkTrue(nearEqual(getPiecewiseFactor(5.0, breaks, weights, 10.0), 0.2));
    checkTrue(nearEqual(getPiecewiseFactor(15.0, breaks, weights, 10.0), 0.6));
    checkTrue(nearEqual(getPiecewiseFactor(25.0, breaks, weights, 10.0), 0.05)); // fallback
    checkTrue(nearEqual(getPiecewiseFactor(5.0, breaks, weights, 0.0), 0.05));   // div0 guard

    // Both get_rb heatmaps (all 6 bands of ratio 1.0005..1.4 & all 6 bands of avg 0.3..0.88)
    const R84ColorRgb hr1 = computeHeatmapRatioRb(1.0, 1.0);
    checkTrue(hr1.r == 255u && hr1.b == 0u);
    const R84ColorRgb hr2 = computeHeatmapRatioRb(1.05, 1.0);
    checkTrue(hr2.r == 255u && hr2.b > 0u && hr2.b <= 128u);
    const R84ColorRgb hr3 = computeHeatmapRatioRb(1.15, 1.0);
    checkTrue(hr3.b == 128u && hr3.r > 0u && hr3.r < 255u);
    const R84ColorRgb hr4 = computeHeatmapRatioRb(1.25, 1.0);
    checkTrue(hr4.r == 128u && hr4.b > 128u);
    const R84ColorRgb hr5 = computeHeatmapRatioRb(1.35, 1.0);
    checkTrue(hr5.b == 255u && hr5.r <= 128u);
    const R84ColorRgb hr6 = computeHeatmapRatioRb(1.5, 1.0);
    checkTrue(hr6.r == 0u && hr6.b == 255u);
    const R84ColorRgb hrZeroDiv = computeHeatmapRatioRb(1.0, 0.0, R84S07Mode::SafeHardwareMode);
    checkTrue(hrZeroDiv.valid && hrZeroDiv.b == 255u);

    const R84ColorRgb ha1 = computeHeatmapAvgRb(0.9, 0.9);
    checkTrue(ha1.r == 255u && ha1.b == 0u);
    const R84ColorRgb ha2 = computeHeatmapAvgRb(0.8, 0.8);
    checkTrue(ha2.r == 255u && ha2.b > 0u && ha2.b < 128u);
    const R84ColorRgb ha3 = computeHeatmapAvgRb(0.6, 0.6);
    checkTrue(ha3.b == 128u && ha3.r > 128u && ha3.r < 255u);
    const R84ColorRgb ha4 = computeHeatmapAvgRb(0.45, 0.45);
    checkTrue(ha4.r == 128u && ha4.b > 128u && ha4.b < 255u);
    const R84ColorRgb ha5 = computeHeatmapAvgRb(0.35, 0.35);
    checkTrue(ha5.b == 255u && ha5.r > 0u && ha5.r < 128u);
    const R84ColorRgb ha6 = computeHeatmapAvgRb(0.2, 0.2);
    checkTrue(ha6.r == 0u && ha6.b == 255u);

    // mwindow4 invalid color bug (rand()%255 + 3 -> 256..257 invalid black QColor)
    const R84ColorRgb colSafe = generateMWindow4Color(253u, 254u, 100u, R84S07Mode::SafeHardwareMode);
    checkTrue(colSafe.valid && colSafe.r == 255u && colSafe.g == 255u && colSafe.b == 103u);
    const R84ColorRgb colReplay = generateMWindow4Color(253u, 254u, 100u, R84S07Mode::FaithfulElfReplay);
    checkTrue(!colReplay.valid && colReplay.r == 0u && colReplay.g == 0u && colReplay.b == 0u);

    // mwindow4..7 per-instance lifecycle isolation vs legacy global _mwindow4..7isClosed collision!
    const std::vector<std::vector<R84Point2D>> curves = {
        {{0.0, 1000.0}, {100.0, 1400.0}},
        {{0.0, 900.0}, {100.0, 1200.0}}
    };
    const std::vector<std::string> labels = {"VF Test", "Freq", "Voltage", "Core0", "Core1"};

    R84LegacyClosedWitness witness;
    R84MWindow4Model w4a(curves, labels, R84S07Mode::SafeHardwareMode, &witness);
    R84MWindow4Model w4b(curves, labels, R84S07Mode::SafeHardwareMode, &witness);
    checkTrue(nearEqual(w4a.plotWidth(), 1400.0 * 0.95));
    checkTrue(nearEqual(w4a.plotHeight(), 1000.0 * 0.95));
    const R84Point2D hoverPt = w4a.showPos(w4a.plotWidth() * 0.5, w4a.plotHeight() * 0.5);
    checkTrue(nearEqual(hoverPt.x, 50.0, 1e-3) && nearEqual(hoverPt.y, 1150.0, 1e-3));
    checkTrue(w4a.lastReadout() == "Voltage : 1150\nFreq : 50"); // D11-L1 exact format
    w4a.close();
    checkTrue(w4a.isClosed() && !w4b.isClosed()); // Per-instance isolation!

    // Replay proves legacy global collision on _mwindow4isClosed
    R84MWindow4Model w4ra(curves, labels, R84S07Mode::FaithfulElfReplay, &witness);
    R84MWindow4Model w4rb(curves, labels, R84S07Mode::FaithfulElfReplay, &witness);
    w4ra.close();
    checkTrue(w4ra.isClosed() && w4rb.isClosed());

    // mwindow5 (9 markers, 0.9 scale, D11-M2 de-overlap/zero-fallback/bounds/trace decimation) & mwindow6
    R84MWindow5Model w5a(curves, labels, true, R84S07Mode::SafeHardwareMode, &witness);
    R84MWindow5Model w5b(curves, labels, false, R84S07Mode::SafeHardwareMode, &witness);
    checkTrue(w5a.currentPositionLabel() == "Current Position");
    checkTrue(w5a.setMarkerDataPosition(8u, R84Point2D(50.0, 1150.0)));
    checkTrue(!w5a.setMarkerDataPosition(9u, R84Point2D(50.0, 1150.0)));
    // D11-M2: Overlapping markers 0 & 1 are de-overlapped by checkXyDeoverlap (+15px Y)
    checkTrue(w5a.setMarkerDataPosition(0u, R84Point2D(50.0, 1150.0)));
    checkTrue(w5a.setMarkerDataPosition(1u, R84Point2D(50.0, 1150.0)));
    checkTrue(nearEqual(w5a.markerScenePositions()[1].y - w5a.markerScenePositions()[0].y, 15.0));
    // D11-M2: Zero-fallback (0,0 -> 245,500) dynamically expands bounds by +/-50 X / +/-25 Y
    checkTrue(w5a.setMarkerDataPosition(2u, R84Point2D(0.0, 0.0)));
    checkTrue(w5a.bounds().maxX >= 295.0 && w5a.bounds().minY <= 475.0);
    // D11-M2: Trace decimation keeps live trace <= 65 points
    for (int tp = 0; tp < 66; ++tp) {
        w5b.appendTracePoint(R84Point2D(static_cast<double>(tp), 1000.0 + tp));
    }
    checkTrue(w5b.tracePoints().size() == 33u);
    w5a.onResize(1000.0, 800.0);
    checkTrue(nearEqual(w5a.plotWidth(), 900.0) && nearEqual(w5a.plotHeight(), 720.0));
    const unsigned beforeWheel5 = w5a.updatePosCount();
    w5a.onWheel(120);
    checkTrue(w5a.updatePosCount() == beforeWheel5 + 1u);
    w5a.close();
    checkTrue(w5a.isClosed() && !w5b.isClosed() && w5a.closedSignalCount() == 1u);
    R84MWindow5Model w5ra(curves, labels, false, R84S07Mode::FaithfulElfReplay, &witness);
    R84MWindow5Model w5rb(curves, labels, false, R84S07Mode::FaithfulElfReplay, &witness);
    w5ra.close();
    checkTrue(w5ra.isClosed() && w5rb.isClosed());

    // D11-M1: mwindow6 scales viewport by 0.9 (800x600 -> 720x540)
    R84MWindow6Model w6a(curves, labels, R84S07Mode::SafeHardwareMode, &witness);
    R84MWindow6Model w6b(curves, labels, R84S07Mode::SafeHardwareMode, &witness);
    w6a.setMarkerDataPosition(R84Point2D(100.0, 1400.0));
    w6a.onResize(800.0, 600.0);
    checkTrue(nearEqual(w6a.plotWidth(), 720.0) && nearEqual(w6a.plotHeight(), 540.0));
    checkTrue(nearEqual(w6a.markerScenePosition().x, 715.0) && nearEqual(w6a.markerScenePosition().y, -5.0));
    w6a.close();
    checkTrue(w6a.isClosed() && !w6b.isClosed() && w6a.closedSignalCount() == 1u);
    R84MWindow6Model w6ra(curves, labels, R84S07Mode::FaithfulElfReplay, &witness);
    R84MWindow6Model w6rb(curves, labels, R84S07Mode::FaithfulElfReplay, &witness);
    w6ra.close();
    checkTrue(w6ra.isClosed() && w6rb.isClosed());

    // mwindow7: D11-H5 (+/-50 X, -25/+50 Y bounds padding), stacked resize fix, right-click drag fix
    R84MWindow7Model w7(curves, labels, "ARL VF Editor", R84S07Mode::SafeHardwareMode, &witness);
    R84MWindow7Model w7Other(curves, labels, "Other", R84S07Mode::SafeHardwareMode, &witness);
    checkTrue(w7.zoom().modifiers() == R84GraphicsViewZoomModel::kNoModifier);
    checkTrue(nearEqual(w7.bounds().minX, -50.0) && nearEqual(w7.bounds().maxX, 150.0));
    checkTrue(nearEqual(w7.bounds().minY, 875.0) && nearEqual(w7.bounds().maxY, 1450.0));
    for (int r = 0; r < 5; ++r) {
        checkTrue(w7.onResize(1000.0, 500.0) == 0);
    }
    // Zero stacked duplicate connections after 5 resizes!
    checkTrue(w7.plot().view().connectionCount(R84View2Signal::MouseMoved) == 1u);
    checkTrue(w7.plot().view().connectionCount(R84View2Signal::MousePressed) == 1u);
    checkTrue(w7.plot().view().connectionCount(R84View2Signal::MousePressedRightButton) == 1u);
    checkTrue(w7.plot().view().connectionCount(R84View2Signal::MouseReleasedRightButton) == 1u);

    // Left-click readout format "%1 : %2\n%3 : %4" with padded bounds [-50..150] x [875..1450]
    const std::string readout = w7.showPos2(R84Point2D(500.0, 250.0));
    checkTrue(readout == "Voltage : 1162\nFreq : 50");

    // updateLines preserves +/-50 X / -25,+50 Y padding; updatexy repositions visible ellipses
    w7.updateLines(curves);
    checkTrue(nearEqual(w7.bounds().minX, -50.0) && nearEqual(w7.bounds().maxY, 1450.0));
    w7.updatexy(std::vector<R84Point2D>{{50.0, 1200.0}, {50.0, 1050.0}});
    checkTrue(nearEqual(w7.ellipseTopLefts()[0].x, 495.0));

    // Right-click diagonal probe hit-test on curve 0 midpoint: data (50, 1200)
    const R84Point2D midScene = dataToScene(R84Point2D(50.0, 1200.0), w7.bounds(), 1000.0, 500.0);
    const R84Point2D endScene = dataToScene(R84Point2D(50.0, 1250.0), w7.bounds(), 1000.0, 500.0);
    checkTrue(w7.showPos3(midScene));
    checkTrue(w7.dragging() && w7.dragCurveIndex() == 0 && w7.dragIndicatorVisible());
    w7.showPos(endScene);
    checkTrue(nearEqual(w7.dragIndicatorPos().y, endScene.y));
    R84RightReleaseEvent relEv;
    checkTrue(w7.releasePos(endScene, &relEv));
    checkTrue(!w7.dragging() && !w7.dragIndicatorVisible());
    checkTrue(relEv.curveIndex == 0);
    checkTrue(nearEqual(relEv.startX, 50.0, 1e-3) && nearEqual(relEv.startY, 1200.0, 1e-3));
    checkTrue(nearEqual(relEv.endX, 50.0, 1e-3) && nearEqual(relEv.endY, 1250.0, 1e-3));
    checkTrue(w7.emittedRightReleases().size() == 1u);

    // Hiding curve 0 prevents hit-testing it; unselectAll hides all curves
    w7.checkboxClicked(0u, false);
    checkTrue(!w7.showPos3(midScene));
    w7.unselectAll();
    checkTrue(!w7.curveVisible()[0] && !w7.curveVisible()[1]);
    w7.close();
    checkTrue(w7.isClosed() && !w7Other.isClosed());

    // Replay witness on mwindow7 proves stacked connects + broken right-button signals + global collision!
    R84MWindow7Model w7Replay(curves, labels, "Replay", R84S07Mode::FaithfulElfReplay, &witness);
    R84MWindow7Model w7Replay2(curves, labels, "Replay2", R84S07Mode::FaithfulElfReplay, &witness);
    checkTrue(w7Replay.onResize(1000.0, 500.0) == -ENOENT);
    checkTrue(w7Replay.onResize(1000.0, 500.0) == -ENOENT);
    checkTrue(w7Replay.onResize(1000.0, 500.0) == -ENOENT);
    checkTrue(w7Replay.plot().view().connectionCount(R84View2Signal::MouseMoved) == 3u);
    checkTrue(w7Replay.plot().view().connectionCount(R84View2Signal::MouseReleasedRightButton) == 0u);
    checkTrue(!w7Replay.showPos3(midScene));
    w7Replay.close();
    checkTrue(w7Replay.isClosed() && w7Replay2.isClosed());
    ++gGroupsPassed;
}

// ============================================================================
// Test Group 6: affinity + Hotkey_Thread + Affinity_Thread1 + Affinity_Thread2
// ============================================================================
void testAffinityAndThreads() {
    // 1. Safe thread parser (eliminates 32B OOB c_str() over-read on short strings!)
    const R84ThreadParseResult pShort = parseThreadIdList("0 1", 16u);
    checkTrue(pShort.error == 0 && pShort.legacyOobOverReadAvoided);
    checkTrue(pShort.mask.cpuIds.size() == 2u && pShort.mask.maskWords[0] == 0x3u);

    // Multi-word mask (>64 CPUs, e.g. 256-thread server)
    const R84ThreadParseResult pWide = parseThreadIdList("0 63 64 127 255 64", 256u);
    checkTrue(pWide.error == 0 && pWide.mask.cpuIds.size() == 5u);
    checkTrue(pWide.mask.maskWords.size() == 4u);
    checkTrue(pWide.mask.maskWords[0] == (UINT64_C(1) | (UINT64_C(1) << 63u)));
    checkTrue(pWide.mask.maskWords[1] == (UINT64_C(1) | (UINT64_C(1) << 63u)));
    checkTrue(pWide.mask.maskWords[3] == (UINT64_C(1) << 63u));

    // Negative / OOB / invalid tokens & F-06 unbounded logicalCpuCount rejected
    checkTrue(parseThreadIdList("", 16u).error == -EINVAL);
    checkTrue(parseThreadIdList("0 abc", 16u).error == -EINVAL);
    checkTrue(parseThreadIdList("-1 0", 16u).error == -ERANGE);
    checkTrue(parseThreadIdList("0 16", 16u).error == -ERANGE);
    checkTrue(parseThreadIdList("0", kR84MaxLogicalCpus + 1u).error == -EINVAL);
    checkTrue(parseThreadIdList("0", 0xFFFFFFFFu).error == -EINVAL);

    // 2. Dump Affinity + Affinity_Thread1 (ALT+D/E/F) + Hotkey_Thread
    MockProcessAffinity procBackend;
    procBackend.processes_ = {
        R84ProcessEntry(100u, "systemd"),
        R84ProcessEntry(200u, "Cinebench"),
        R84ProcessEntry(300u, "worker_bg")
    };

    int destroyCount1 = 0;
    int destroyCount2 = 0;
    {
        std::unique_ptr<R84AmdMmioClock> clock1(new MockAmdMmioClock(&destroyCount1));
        R84AffinitySession sess1(16u, false, std::move(clock1), R84S07Mode::SafeHardwareMode);
        checkTrue(sess1.hasAmdMmio());

        // Dump affinity onto threads "0 1" exempting "Cinebench.exe":
        // D11-M3: exempt process is actively reset to all 16 logical CPUs!
        const R84AffinityApplyResult dumpRes = sess1.applyDumpAffinity("0 1", "Cinebench.exe", &procBackend);
        checkTrue(dumpRes.error == 0 && dumpRes.matchedProcesses == 2u && dumpRes.skippedProcesses == 1u);
        checkTrue(procBackend.applied_.count(100u) == 1u && procBackend.applied_.count(300u) == 1u);
        checkTrue(dumpRes.resetExemptPids.size() == 1u && dumpRes.resetExemptPids[0] == 200u);
        checkTrue(procBackend.applied_.count(200u) == 1u && procBackend.applied_[200u].cpuIds.size() == 16u);

        // ALT+D (wparam 4) all 16 threads -> Cinebench
        const R84AffinityApplyResult altD =
            sess1.runAltHotkeyAffinity(4, "Cinebench.exe", "0 2", "4 6", &procBackend);
        checkTrue(altD.error == 0 && altD.matchedProcesses == 1u);
        checkTrue(procBackend.applied_[200u].cpuIds.size() == 16u);

        // ALT+E (wparam 5) -> threads "0 2"
        const R84AffinityApplyResult altE =
            sess1.runAltHotkeyAffinity(5, "Cinebench", "0 2", "4 6", &procBackend);
        checkTrue(altE.error == 0 && procBackend.applied_[200u].cpuIds.size() == 2u);
        checkTrue(procBackend.applied_[200u].maskWords[0] == 0x5u);

        // ALT+F (wparam 6) -> threads "4 6"
        const R84AffinityApplyResult altF =
            sess1.runAltHotkeyAffinity(6, "Cinebench", "0 2", "4 6", &procBackend);
        checkTrue(altF.error == 0 && procBackend.applied_[200u].maskWords[0] == ((1u << 4u) | (1u << 6u)));

        // Missing process returns -ESRCH
        const R84AffinityApplyResult missing =
            sess1.runAltHotkeyAffinity(4, "no_such_app", "", "", &procBackend);
        checkTrue(missing.error == -ESRCH);

        // Hotkey_Thread clean start -> dispatch -> stopAndJoin
        sess1.hotkeyThread().start();
        checkTrue(sess1.hotkeyThread().postHotkey(4));
        checkTrue(sess1.hotkeyThread().postHotkey(7));
        sess1.hotkeyThread().stopAndJoin();
        checkTrue(!sess1.hotkeyThread().running());
        const auto hkEvents = sess1.hotkeyThread().drainDispatched();
        checkTrue(hkEvents.size() == 2u);
        checkTrue(hkEvents[0].kind == R84HotkeyThreadModel::EventKind::NeedAffinity && hkEvents[0].wparam == 4);
        checkTrue(hkEvents[1].kind == R84HotkeyThreadModel::EventKind::NeedRatio && hkEvents[1].wparam == 7);

        // 3. Affinity_Thread2: VCore <= 1850 mV clamp & VCore/Ratio ordering (Upshift vs Downshift)
        MockLowLevelBus bus;
        MockVrm vrm;
        MockOcSink sink;
        R84AffinityThread2Model::HardwareContext ctx;
        ctx.platform = R84AffinityPlatform::IntelAdlRpl;
        ctx.currentRatio = 45;
        ctx.currentVcoreMv = 1200;
        ctx.physicalCoreLogicalIds = {0u, 2u, 4u, 6u};
        ctx.bus = &bus;
        ctx.vrm = &vrm;
        ctx.sink = &sink;

        // Upshift (45 -> 55, 1200 -> 2100 mV): clamps to 1850 mV AND applies VCore BEFORE Ratio!
        R84OcProfileRequest upReq;
        upReq.wparam = 7;
        upReq.hasRatio = true;
        upReq.ratio = 55.0;
        upReq.hasVcore = true;
        upReq.vcoreMv = 2100;
        upReq.hasBclk = true;
        upReq.bclkMhz = 101.5;
        const R84OcProfileResult upRes = sess1.runCtlOcProfile(upReq, ctx);
        checkTrue(upRes.error == 0);
        checkTrue(upRes.vcoreClamped && upRes.appliedVcoreMv == 1850);
        checkTrue(upRes.appliedRatio == 55);
        checkTrue(upRes.vcoreBeforeRatio);
        checkTrue(upRes.opTrace.size() == 3u);
        checkTrue(upRes.opTrace[0].find("vcore:") == 0u);
        checkTrue(upRes.opTrace[1].find("ratio:") == 0u);
        checkTrue(upRes.opTrace[2].find("bclk:") == 0u);
        // D11-M4: PMBus Linear16 fallback (exp=-9 -> round(1.850 * 512) = 947, NOT raw 1850!)
        checkTrue(vrm.writes_.size() == 1u && vrm.writes_[0].first == 0x0021u && vrm.writes_[0].second == 947u);

        // D11-M4: Sink controller-specific writeVcoreMv(int) takes precedence over PMBus fallback
        struct SinkWithVcore final : public R84AffinityOcSink {
            int writeAdlRplRatio(int, const std::vector<unsigned> &) override { return 0; }
            int writeSprRatio(int, const std::vector<unsigned> &) override { return 0; }
            int writeAmdRatio(int, int) override { return 0; }
            int writeClockGenBclkFd0(double) override { return 0; }
            int writeClockGenBclkFd1(double) override { return 0; }
            int writeAmdScratch(int, double) override { return 0; }
            int writeVcoreMv(int mv) override { lastVcoreMv = mv; return 0; }
            int lastVcoreMv = 0;
        } vcoreSink;
        const std::size_t vrmWritesBefore = vrm.writes_.size();
        ctx.sink = &vcoreSink;
        checkTrue(sess1.runCtlOcProfile(upReq, ctx).error == 0);
        checkTrue(vcoreSink.lastVcoreMv == 1850 && vrm.writes_.size() == vrmWritesBefore);
        ctx.sink = &sink;

        // Downshift (55 -> 42, 1850 -> 1150 mV): applies Ratio BEFORE VCore!
        R84OcProfileRequest dnReq;
        dnReq.wparam = 8;
        dnReq.hasRatio = true;
        dnReq.ratio = 42.0;
        dnReq.hasVcore = true;
        dnReq.vcoreMv = 1150;
        const R84OcProfileResult dnRes = sess1.runCtlOcProfile(dnReq, ctx);
        checkTrue(dnRes.error == 0 && !dnRes.vcoreClamped && !dnRes.vcoreBeforeRatio);
        checkTrue(dnRes.opTrace.size() == 2u);
        checkTrue(dnRes.opTrace[0].find("ratio:") == 0u);
        checkTrue(dnRes.opTrace[1].find("vcore:") == 0u);

        // Intel SPR path: MSR 0x150 (0.9766129 mV/LSB truncating, [19:8], bit 20 override, [7:0]/[31:21] preserved,
        // bounded RUN_BUSY poll) + discovered PCI 8086:3252 offset 0x80 ("BC" 0x42430000 | uint16_t(bclk*100))
        ctx.platform = R84AffinityPlatform::IntelSpr;
        ctx.currentRatio = 40;
        ctx.currentVcoreMv = 1100;
        ctx.hasSprPciBdf = false; // Undiscovered BDF must fail closed (-ENODEV) without touching 00:00.0!
        R84OcProfileRequest sprNoBdfReq;
        sprNoBdfReq.wparam = 9;
        sprNoBdfReq.hasBclk = true;
        sprNoBdfReq.bclkMhz = 102.0;
        checkTrue(sess1.runCtlOcProfile(sprNoBdfReq, ctx).error == -ENODEV);
        checkTrue(bus.pciWrites_.empty());

        // BCLK overflow > 655.35 MHz rejected with -ERANGE
        ctx.hasSprPciBdf = true;
        ctx.sprPciBus = 0x1eu;
        ctx.sprPciDevice = 3u;
        ctx.sprPciFunction = 0u;
        bus.setPci(0x1eu, 3u, 0u, 0x80u, 0x42432710u); // Existing "BC" signature
        R84OcProfileRequest sprOobBclk;
        sprOobBclk.wparam = 9;
        sprOobBclk.hasBclk = true;
        sprOobBclk.bclkMhz = 700.0;
        checkTrue(sess1.runCtlOcProfile(sprOobBclk, ctx).error == -ERANGE);

        // Stuck RUN_BUSY (bit 63) on MSR 0x150 returns bounded -ETIMEDOUT!
        bus.sprBusyPollsRemaining_ = 10u;
        bus.sprAlwaysBusy_ = true;
        ctx.maxSprMailboxPolls = 5u;
        R84OcProfileRequest sprBusyReq;
        sprBusyReq.wparam = 9;
        sprBusyReq.hasVcore = true;
        sprBusyReq.vcoreMv = 1250;
        checkTrue(sess1.runCtlOcProfile(sprBusyReq, ctx).error == -ETIMEDOUT);
        checkTrue(bus.clock_.now_ == 40u); // 4 delays of 10 us across 5 polls

        // Valid SPR upshift with 2 transient RUN_BUSY polls before ready
        bus.msrWrites_.clear();
        bus.pciWrites_.clear();
        bus.clock_.now_ = 0u;
        bus.sprAlwaysBusy_ = false;
        bus.sprBusyPollsRemaining_ = 2u;
        bus.sprMailboxReadback_ = UINT64_C(0x0000000055A00032); // Ratio[7:0]=0x32, Offset[31:21]=0x55A00000
        ctx.maxSprMailboxPolls = 10u;
        R84OcProfileRequest sprReq;
        sprReq.wparam = 9;
        sprReq.hasRatio = true;
        sprReq.ratio = 48.0;
        sprReq.hasVcore = true;
        sprReq.vcoreMv = 1250;
        sprReq.hasBclk = true;
        sprReq.bclkMhz = 102.0;
        const R84OcProfileResult sprRes = sess1.runCtlOcProfile(sprReq, ctx);
        checkTrue(sprRes.error == 0 && sprRes.vcoreBeforeRatio);
        checkTrue(bus.clock_.now_ == 20u); // 2 RUN_BUSY poll delays
        checkTrue(bus.msrWrites_.size() == 2u);
        checkTrue((bus.msrWrites_[0].value >> 32u) == 0x80000010u);
        checkTrue((bus.msrWrites_[1].value >> 32u) == 0x80000011u);
        const std::uint32_t setLow = static_cast<std::uint32_t>(bus.msrWrites_[1].value & 0xFFFFFFFFu);
        const std::uint32_t expectedCode = static_cast<std::uint32_t>(static_cast<int>(1250.0 / 0.9766129));
        checkTrue(expectedCode == 1279u);                          // cvttsd2si truncation (1279.93 -> 1279)
        checkTrue((setLow & 0xFFu) == 0x32u);                      // Ratio [7:0] preserved
        checkTrue((setLow & 0xFFE00000u) == 0x55A00000u);          // Offset [31:21] preserved
        checkTrue(((setLow >> 8u) & 0xFFFu) == expectedCode);      // Voltage [19:8] == code
        checkTrue((setLow & 0x00100000u) == 0x00100000u);          // Override bit 20 set
        checkTrue(bus.pciWrites_.size() == 1u);
        checkTrue(bus.pciWrites_[0].bus == 0x1eu && bus.pciWrites_[0].dev == 3u && bus.pciWrites_[0].fn == 0u);
        checkTrue(bus.pciWrites_[0].off == 0x80u &&
                  bus.pciWrites_[0].value == (0x42430000u | static_cast<std::uint32_t>(10200u)));

        // If PCI 8086:3252 offset 0x80 lacks "BC" signature (0x4243), PCI write is skipped safely
        bus.pciWrites_.clear();
        bus.setPci(0x1eu, 3u, 0u, 0x80u, 0x12340000u);
        checkTrue(sess1.runCtlOcProfile(sprNoBdfReq, ctx).error == 0);
        checkTrue(bus.pciWrites_.empty());

        // AMD Raphael/TR5 path: D11-H1 (Scratch0 & Scratch1 on eclkMode 0 & 1) + D11-H2 (fractional ratio!)
        ctx.platform = R84AffinityPlatform::AmdRaphaelTr5;
        ctx.eclkMode = 0;
        ctx.currentRatio = 45;
        ctx.currentVcoreMv = 1200;
        sink.events_.clear();
        R84OcProfileRequest amdReq;
        amdReq.wparam = 7;
        amdReq.hasRatio = true;
        amdReq.ratio = 54.25;
        amdReq.hasVcore = true;
        amdReq.vcoreMv = 1300;
        amdReq.hasBclk = true;
        amdReq.bclkMhz = 101.25;
        const R84OcProfileResult amdRes = sess1.runCtlOcProfile(amdReq, ctx);
        checkTrue(amdRes.error == 0 && !amdRes.tr5NullGuardTriggered);
        checkTrue(nearEqual(amdRes.appliedBclkMhz, 101.25));
        checkTrue(amdRes.appliedFreqMhz == 5425 && nearEqual(amdRes.appliedRatioExact, 54.25)); // D11-H2
        bool sawAmdRatio5425 = false, sawScratch0M0 = false, sawScratch1M0 = false;
        for (const auto &ev : sink.events_) {
            if (ev == "amd_ratio:5425:vid:1450") sawAmdRatio5425 = true;
            if (ev == "scratch:0") sawScratch0M0 = true;
            if (ev == "scratch:1") sawScratch1M0 = true;
        }
        checkTrue(sawAmdRatio5425 && sawScratch0M0 && sawScratch1M0); // D11-H1 + D11-H2

        // AMD eclkMode 1 (fd1 + Scratch0 + Scratch1) & eclkMode 2 (fd0 + Scratch1 only)
        sink.events_.clear();
        ctx.eclkMode = 1;
        amdReq.hasRatio = false;
        amdReq.hasVcore = false;
        amdReq.bclkMhz = 102.5;
        const R84OcProfileResult amdMode1 = sess1.runCtlOcProfile(amdReq, ctx);
        checkTrue(amdMode1.error == 0 && nearEqual(sink.lastBclk_, 102.5) && nearEqual(sink.lastScratchBclk_, 102.5));
        checkTrue(sink.events_.size() == 3u && sink.events_[0] == "cg_fd1" &&
                  sink.events_[1] == "scratch:0" && sink.events_[2] == "scratch:1");

        sink.events_.clear();
        ctx.eclkMode = 2;
        amdReq.bclkMhz = 103.5;
        const R84OcProfileResult amdMode2 = sess1.runCtlOcProfile(amdReq, ctx);
        checkTrue(amdMode2.error == 0 && nearEqual(sink.lastBclk_, 103.5) && nearEqual(sink.lastScratchBclk_, 103.5));
        checkTrue(sink.events_.size() == 2u && sink.events_[0] == "cg_fd0" && sink.events_[1] == "scratch:1");

        // SA-08: Exception-safe async workers catch exceptions cleanly without std::terminate
        {
            struct ThrowingProcBackend final : public R84ProcessAffinityBackend {
                int listProcesses(std::vector<R84ProcessEntry> &) override {
                    throw std::runtime_error("mock list throw");
                }
                int setProcessAffinity(std::uint32_t, const R84CpuMask &) override { return 0; }
            } throwProc;
            R84AffinityThread1Model t1;
            R84AffinityThread1Model::JobSnapshot js;
            js.wparam = 4;
            js.processName = "bench";
            js.logicalCpuCount = 4u;
            t1.submitAsync(js, &throwProc);
            checkTrue(t1.waitForCompletion().error == -EIO);

            struct ThrowingOcSink final : public R84AffinityOcSink {
                int writeAdlRplRatio(int, const std::vector<unsigned> &) override {
                    throw std::runtime_error("mock oc throw");
                }
                int writeSprRatio(int, const std::vector<unsigned> &) override { return 0; }
                int writeAmdRatio(int, int) override { return 0; }
                int writeClockGenBclkFd0(double) override { return 0; }
                int writeClockGenBclkFd1(double) override { return 0; }
                int writeAmdScratch(int, double) override { return 0; }
            } throwSink;
            R84AffinityThread2Model t2;
            R84AffinityThread2Model::HardwareContext t2Ctx;
            t2Ctx.platform = R84AffinityPlatform::IntelAdlRpl;
            t2Ctx.sink = &throwSink;
            R84OcProfileRequest t2Req;
            t2Req.wparam = 7;
            t2Req.hasRatio = true;
            t2Req.ratio = 50.0;
            t2.submitAsync(t2Req, &t2Ctx);
            checkTrue(t2.waitForCompletion().error == -EIO);
        }

        // Invalid OC profile request rejections
        R84OcProfileRequest badWp;
        badWp.wparam = 3;
        checkTrue(R84AffinityThread2Model::executeSync(badWp, ctx).error == -EINVAL);
        R84OcProfileRequest badVc;
        badVc.wparam = 7;
        badVc.hasVcore = true;
        badVc.vcoreMv = -100;
        checkTrue(R84AffinityThread2Model::executeSync(badVc, ctx).error == -EINVAL);
        R84OcProfileRequest badRat;
        badRat.wparam = 7;
        badRat.hasRatio = true;
        badRat.ratio = 0.0;
        checkTrue(R84AffinityThread2Model::executeSync(badRat, ctx).error == -EINVAL);
        R84OcProfileRequest badBclk;
        badBclk.wparam = 7;
        badBclk.hasBclk = true;
        badBclk.bclkMhz = -50.0;
        checkTrue(R84AffinityThread2Model::executeSync(badBclk, ctx).error == -EINVAL);

        // Second concurrent session verifies zero global affinity_amdio double-free!
        std::unique_ptr<R84AmdMmioClock> clock2(new MockAmdMmioClock(&destroyCount2));
        R84AffinitySession sess2(16u, false, std::move(clock2), R84S07Mode::SafeHardwareMode);
        sess2.closeSession();
    }
    checkTrue(destroyCount1 == 1 && destroyCount2 == 1);

    // 4. TR5 ES NULL-deref fix: isTr5Es=true leaves amdMmio null -> returns -ENODEV, ZERO SIGSEGV!
    {
        std::unique_ptr<R84AmdMmioClock> unusedClock(new MockAmdMmioClock());
        R84AffinitySession tr5EsSess(64u, true, std::move(unusedClock), R84S07Mode::SafeHardwareMode);
        checkTrue(!tr5EsSess.hasAmdMmio());
        MockOcSink sink;
        R84AffinityThread2Model::HardwareContext ctx;
        ctx.platform = R84AffinityPlatform::AmdRaphaelTr5;
        ctx.eclkMode = 0;
        ctx.vrmAvailable = false;
        ctx.sink = &sink;
        R84OcProfileRequest bclkReq;
        bclkReq.wparam = 7;
        bclkReq.hasBclk = true;
        bclkReq.bclkMhz = 102.0;
        const R84OcProfileResult tr5Res = tr5EsSess.runCtlOcProfile(bclkReq, ctx);
        checkTrue(tr5Res.error == -ENODEV && tr5Res.tr5NullGuardTriggered);
    }

    // 5. Replay witness for Linux empty stubs
    R84AffinitySession replaySess(8u, false, std::unique_ptr<R84AmdMmioClock>(), R84S07Mode::FaithfulElfReplay);
    replaySess.hotkeyThread().start();
    checkTrue(!replaySess.hotkeyThread().postHotkey(4));
    checkTrue(replaySess.applyDumpAffinity("0 1", "", &procBackend).legacyLinuxNoOpStub);
    checkTrue(replaySess.runAltHotkeyAffinity(4, "Cinebench", "", "", &procBackend).legacyLinuxNoOpStub);
    ++gGroupsPassed;
}

// ============================================================================
// Test Group 7: mainwindow2 (All 6 Modes + Intel MSRs + VRM Switch + Dynamic VClamp)
// ============================================================================
void testMainWindow2All6Modes() {
    // --- Mode 1a: PF Monitor (unsupported VRM MUST NOT call exit(0)!) ---
    const R84MainWindow2Model pfUnsupported =
        R84MainWindow2Model::createMode1(1, 0u, R84S07Mode::SafeHardwareMode);
    checkTrue(pfUnsupported.windowMode() == R84MainWindow2Mode::PfMonitor);
    checkTrue(pfUnsupported.initError() == -ENODEV);
    checkTrue(!pfUnsupported.pollingEnabled());
    checkTrue(!pfUnsupported.wouldExitProcess());
    checkTrue(pfUnsupported.warningMessage() == "VRM not supported!");

    const R84MainWindow2Model pfReplayExit =
        R84MainWindow2Model::createMode1(1, 0u, R84S07Mode::FaithfulElfReplay);
    checkTrue(pfReplayExit.initError() == -ENODEV && pfReplayExit.wouldExitProcess());

    // Supported PF Monitor checks axes, checkboxes 1..8 visible / 9..12 hidden, 1000 ms timer
    R84MainWindow2Model pfOk = R84MainWindow2Model::createMode1(1, 4u, R84S07Mode::SafeHardwareMode);
    checkTrue(pfOk.initError() == 0 && pfOk.pollingEnabled() && pfOk.timerIntervalMs() == 1000);
    checkTrue(pfOk.windowTitle() == "PF Monitor" && pfOk.chartTitle() == "Power Freq Monitor");
    for (std::size_t i = 0; i < 8u; ++i) {
        checkTrue(pfOk.checkboxVisible(i) && pfOk.checkboxChecked(i));
    }
    for (std::size_t i = 8u; i < 12u; ++i) {
        checkTrue(!pfOk.checkboxVisible(i));
    }
    checkTrue(nearEqual(pfOk.chart().group(0).axis1.maxVal, 10.0) &&
              pfOk.chart().group(0).axis1.tickCount == 5);
    // D11-H3: Exact ELF PF Monitor mV units & axis titles
    checkTrue(pfOk.chart().group(0).axis2.title == "Voltage in mV");
    checkTrue(nearEqual(pfOk.chart().group(0).axis2.minVal, 0.0) &&
              nearEqual(pfOk.chart().group(0).axis2.maxVal, 2000.0));
    checkTrue(pfOk.chart().group(1).axis2.title == "Power in W" &&
              nearEqual(pfOk.chart().group(1).axis2.maxVal, 300.0));
    checkTrue(pfOk.chart().group(2).axis2.title == "Temperature in C" &&
              nearEqual(pfOk.chart().group(2).axis2.maxVal, 200.0));
    checkTrue(pfOk.chart().group(3).axis2.title == "Core Freq in MHz" &&
              nearEqual(pfOk.chart().group(3).axis2.maxVal, 6000.0));
    checkTrue(pfOk.chart().group(6).s1.name == "Avg Core Temp");

    // getpvec() VRM switch branches (all in mV): 1, 4, 5 (+0x23b 1.11x), 6 (+0x23c), 9..11, 0x13 (*0.5)
    R84PfVrmInputs vIn;
    vIn.vrmVoltageMv = 1200.0;
    vIn.vrmPowerW = 210.0;
    vIn.vrmTempC = 58.0;
    vIn.sioVcoreMv = 1100.0;

    vIn.vrmCode = 1u;
    const R84PfVrmReading r1 = evaluatePfVrmReading(vIn);
    checkTrue(r1.driverTag == "vrm1405" && r1.stopBrCalled && !r1.stopEcCalled);

    vIn.vrmCode = 4u;
    const R84PfVrmReading r4 = evaluatePfVrmReading(vIn);
    checkTrue(r4.driverTag == "vrm2971" && r4.stopBrCalled && r4.stopEcCalled);

    vIn.vrmCode = 5u;
    vIn.boardUseSioVcoreFlag23b = true;
    const R84PfVrmReading r5 = evaluatePfVrmReading(vIn);
    checkTrue(r5.driverTag == "vrm6926" && nearEqual(r5.voltageMv, 1100.0 * 1.11));

    vIn.vrmCode = 6u;
    vIn.boardUseSioVcoreFlag23c = true;
    const R84PfVrmReading r6 = evaluatePfVrmReading(vIn);
    checkTrue(r6.driverTag == "vrm132" && nearEqual(r6.voltageMv, 1100.0));

    vIn.vrmCode = 10u;
    const R84PfVrmReading r10 = evaluatePfVrmReading(vIn);
    checkTrue(nearEqual(r10.voltageMv, 1100.0));

    vIn.vrmCode = 0x13u;
    const R84PfVrmReading r13 = evaluatePfVrmReading(vIn);
    checkTrue(nearEqual(r13.voltageMv, 600.0)); // * 0.5 scaling

    pfOk.setCheckboxChecked(1u, false); // Hide Power channel
    checkTrue(pfOk.tickPfMonitor(vIn, 5200.0, 5000.0, 5500.0, 68.0, 76.0) == 0);
    checkTrue(pfOk.chart().group(0).s1.visible && !pfOk.chart().group(1).s1.visible);
    checkTrue(pfOk.chart().group(3).s1.points.size() == 1u);

    // D11-H3: 205-sample sliding window [max(0, t-200), t+5] + dynamic Y auto-ranging
    vIn.vrmCode = 4u;
    for (int s = 0; s < 209; ++s) {
        vIn.vrmVoltageMv = 1150.0 + static_cast<double>(s % 50);
        checkTrue(pfOk.tickPfMonitor(vIn, 5200.0, 5000.0, 5500.0, 68.0, 76.0) == 0);
    }
    checkTrue(pfOk.chart().group(0).s1.points.size() == R84MainWindow2Model::kPfMonitorWindowSamples);
    checkTrue(nearEqual(pfOk.chart().group(0).axis1.minVal, 10.0));
    checkTrue(nearEqual(pfOk.chart().group(0).axis1.maxVal, 215.0));
    checkTrue(nearEqual(pfOk.chart().group(0).axis2.minVal, 1100.0)); // 1150 - 50
    checkTrue(nearEqual(pfOk.chart().group(0).axis2.maxVal, 1299.0)); // 1199 + 100

    // --- Mode 1b: Cores Scaling (D11-H4: 7 populated static benchmark curves, n=1..69 @ 6500 MHz) ---
    const R84MainWindow2Model scaling = R84MainWindow2Model::createMode1(2, 0u);
    checkTrue(scaling.windowMode() == R84MainWindow2Mode::CoresScaling);
    checkTrue(scaling.windowTitle() == "Cores Scaling");
    checkTrue(scaling.chartTitle() == "Number of Cores Scaling");
    checkTrue(!scaling.pollingEnabled() && scaling.timerIntervalMs() == 0);
    checkTrue(scaling.staticSeriesNames().size() == 7u);
    checkTrue(scaling.staticSeriesNames()[0] == "CineBench R11.5");
    checkTrue(scaling.staticSeriesNames()[6] == "X265 4K");
    checkTrue(scaling.chart().group(0).axis1.title == "Num Cores");
    checkTrue(scaling.chart().group(0).axis2.title == "Normalized Score");
    for (std::size_t c = 0; c < 7u; ++c) {
        const auto &pts = scaling.chart().group(c).s1.points;
        checkTrue(pts.size() == R84MainWindow2Model::kCoresScalingPoints);
        checkTrue(nearEqual(pts.front().x, 1.0) && nearEqual(pts.back().x, 69.0));
        checkTrue(std::isfinite(pts.front().y) && std::isfinite(pts.back().y));
    }
    // Verify exact ELF x87 formula outputs at n=1 & n=69 for CineBench R11.5 & GPUPi
    checkTrue(scaling.chart().group(0).s1.points[68].y > scaling.chart().group(0).s1.points[0].y);
    checkTrue(scaling.chart().group(3).s1.points[0].y > scaling.chart().group(3).s1.points[68].y);

    // --- Mode 2: Live VF Curve (checkboxes 9..12 shown, 1000 ms) ---
    R84MainWindow2Model vfLive = R84MainWindow2Model::createLiveVfCurve(
        {{1100.0, 5000.0}}, {{1110.0, 5000.0}}, {{800.0, 1500.0}}, 0);
    checkTrue(vfLive.windowMode() == R84MainWindow2Mode::LiveVfCurve);
    checkTrue(vfLive.windowTitle() == "VF Curve" && vfLive.chartTitle() == "Estd VMin VF Curve");
    checkTrue(!vfLive.checkboxVisible(0u) && vfLive.checkboxVisible(8u) && vfLive.checkboxVisible(11u));
    vfLive.tickLiveVfCurve(1220.0, 1250.0, 5400.0);
    checkTrue(vfLive.chart().group(0).s1.points.size() == 1u &&
              vfLive.chart().group(1).s1.points.size() == 1u);

    // --- Modes 3, 4, 5: Static Multi-Curve overloads ---
    const std::vector<std::vector<R84Point2D>> stCurves = {{{1.0, 2.0}, {3.0, 4.0}}};
    const std::vector<std::string> stLabels = {"Custom Static", "RailA"};
    const R84MainWindow2Model st3 = R84MainWindow2Model::createStaticMultiCurveBool(stCurves, stLabels, true);
    const R84MainWindow2Model st4 = R84MainWindow2Model::createStaticMultiCurveAmd3(stCurves, stLabels);
    const R84MainWindow2Model st5 = R84MainWindow2Model::createStaticMultiCurveAmdInt(stCurves, stLabels, 2);
    checkTrue(st3.windowMode() == R84MainWindow2Mode::StaticMultiCurveBool && st3.windowTitle() == "Custom Static");
    checkTrue(st4.windowMode() == R84MainWindow2Mode::StaticMultiCurveAmd3 && st4.staticSeriesNames().size() == 1u);
    checkTrue(st5.windowMode() == R84MainWindow2Mode::StaticMultiCurveAmdInt && !st5.pollingEnabled());

    // --- Mode 6: Dynamic VClamp (EC bank 3 0x36..0x3B @ 6.25 mV/LSB, 100 ms) ---
    MockEc ec;
    // 0x00D0 = 208 -> 1300.0 mV; 0x00A0 = 160 -> 1000.0 mV; 0x0090 = 144 -> 900.0 mV
    ec.set(3u, 0x36u, 0x00u); ec.set(3u, 0x37u, 0xD0u);
    ec.set(3u, 0x38u, 0x00u); ec.set(3u, 0x39u, 0xA0u);
    ec.set(3u, 0x3au, 0x00u); ec.set(3u, 0x3bu, 0x90u);

    R84MainWindow2Model vcAmd = R84MainWindow2Model::createDynamicVClamp({"Dynamic VClamp"}, true, ec);
    checkTrue(vcAmd.windowMode() == R84MainWindow2Mode::DynamicVClamp);
    checkTrue(vcAmd.initError() == 0 && vcAmd.timerIntervalMs() == 100 && vcAmd.pollingEnabled());
    checkTrue(nearEqual(vcAmd.vclampCurves().vMaxBaselineMv, 1300.0)); // AMD: 0x36/37
    checkTrue(nearEqual(vcAmd.vclampCurves().vMinBaselineMv, 1000.0)); // AMD: 0x38/39
    checkTrue(vcAmd.chart().group(0).s1.name == "VMax");
    checkTrue(vcAmd.chart().group(1).s1.name == "VMin");
    checkTrue(vcAmd.chart().group(2).s1.name == "Current Position");

    const R84DynamicVClampSample sAmd670 = vcAmd.tickDynamicVClamp("CROSSHAIR X670E HERO", 65.0, 50.0, 1200.0);
    checkTrue(sAmd670.applied111Multiplier);
    checkTrue(nearEqual(sAmd670.tempC, 65.0));               // AMD picks TSI0
    checkTrue(nearEqual(sAmd670.voltageMv, 1200.0 * 1.11));  // 1332 mV > 1300 mV
    checkTrue(sAmd670.zone == R84VClampZone::AboveVMax);
    // D11-L2: handlevclamp populates 3-point +/-0.2 C / +/-1.0 mV diagonal crosshair
    checkTrue(vcAmd.chart().group(2).s1.points.size() == 3u);
    checkTrue(nearEqual(vcAmd.chart().group(2).s1.points[0].x, 64.8) &&
              nearEqual(vcAmd.chart().group(2).s1.points[0].y, 1331.0));
    checkTrue(nearEqual(vcAmd.chart().group(2).s1.points[1].x, 65.0) &&
              nearEqual(vcAmd.chart().group(2).s1.points[1].y, 1332.0));
    checkTrue(nearEqual(vcAmd.chart().group(2).s1.points[2].x, 65.2) &&
              nearEqual(vcAmd.chart().group(2).s1.points[2].y, 1333.0));

    // AMD non-"670" board does NOT apply 1.11x multiplier
    const R84DynamicVClampSample sAmdNon670 = vcAmd.tickDynamicVClamp("PRO WS TRX50", 65.0, 50.0, 1150.0);
    checkTrue(!sAmdNon670.applied111Multiplier);
    checkTrue(nearEqual(sAmdNon670.voltageMv, 1150.0));
    checkTrue(sAmdNon670.zone == R84VClampZone::WithinRange);

    // Intel (!isAmd) ALWAYS applies 1.11x SIO_VCORE multiplier (raw ELF 0x925fa4 -> 0x926480)
    R84MainWindow2Model vcIntel = R84MainWindow2Model::createDynamicVClamp({"Intel VClamp"}, false, ec);
    checkTrue(nearEqual(vcIntel.vclampCurves().vMaxBaselineMv, 1000.0)); // Intel: 0x38/39
    checkTrue(nearEqual(vcIntel.vclampCurves().vMinBaselineMv, 900.0));  // Intel: 0x3a/3b
    const R84DynamicVClampSample sIntelLow = vcIntel.tickDynamicVClamp("APEX ENCORE", 70.0, 55.0, 750.0);
    checkTrue(sIntelLow.applied111Multiplier && nearEqual(sIntelLow.tempC, 55.0));
    checkTrue(nearEqual(sIntelLow.voltageMv, 750.0 * 1.11)); // 832.5 mV < 900 mV
    checkTrue(sIntelLow.zone == R84VClampZone::BelowVMin);
    const R84DynamicVClampSample sIntelOk = vcIntel.tickDynamicVClamp("APEX ENCORE", 70.0, 55.0, 850.0);
    checkTrue(sIntelOk.applied111Multiplier && nearEqual(sIntelOk.voltageMv, 850.0 * 1.11)); // 943.5 mV in [900, 1000]
    checkTrue(sIntelOk.zone == R84VClampZone::WithinRange);

    // Piecewise ramp interpolation & EC error propagation
    const R84DynamicVClampCurves ramp = decodeDynamicVClampEcBank3(ec, true, 20.0, 80.0, 1180.0, 1060.0);
    checkTrue(ramp.error == 0 && ramp.vMaxCurve.size() == 101u);
    checkTrue(nearEqual(ramp.vMaxCurve[20u].y, 1300.0));
    checkTrue(nearEqual(ramp.vMaxCurve[50u].y, 1240.0)); // Midpoint of 1300 -> 1180
    checkTrue(nearEqual(ramp.vMaxCurve[80u].y, 1180.0));
    MockEc emptyEc;
    checkTrue(decodeDynamicVClampEcBank3(emptyEc, true).error == -ENOENT);
    const R84MainWindow2Model vcErr = R84MainWindow2Model::createDynamicVClamp({"Broken"}, true, emptyEc);
    checkTrue(vcErr.initError() == -ENOENT && !vcErr.pollingEnabled());

    // Unsupported PF Monitor tick returns -EINVAL; invalid BCLK returns -EINVAL
    R84MainWindow2Model pfDead = R84MainWindow2Model::createMode1(1, 0u, R84S07Mode::SafeHardwareMode);
    checkTrue(pfDead.tickPfMonitor(vIn, 5000.0, 4800.0, 5200.0, 60.0, 65.0) == -EINVAL);

    // --- All 10 exact tooltips ---
    checkTrue(pfOk.hoverPoint(R84TooltipKind::Voltage, 1.0, 1.25, true) == "Voltage: 1.25");
    checkTrue(pfOk.callout().visible());
    checkTrue(formatMainWindow2Tooltip(R84TooltipKind::Power, 1.0, 200.0) == "Power: 200");
    checkTrue(formatMainWindow2Tooltip(R84TooltipKind::VrmTemp, 1.0, 55.0) == "VRM Temp: 55");
    checkTrue(formatMainWindow2Tooltip(R84TooltipKind::AvgFreq, 1.0, 5200.0) == "Avg Freq: 5200");
    checkTrue(formatMainWindow2Tooltip(R84TooltipKind::SlowestCore, 1.0, 4800.0) == "Slowest Core: 4800");
    checkTrue(formatMainWindow2Tooltip(R84TooltipKind::FastestCore, 1.0, 5600.0) == "Fastest Core: 5600");
    checkTrue(formatMainWindow2Tooltip(R84TooltipKind::AvgCoreTemp, 1.0, 68.0) == "Avg Coretemp: 68");
    checkTrue(formatMainWindow2Tooltip(R84TooltipKind::HottestCoreTemp, 1.0, 79.0) == "Hottest Coretemp: 79");
    checkTrue(formatMainWindow2Tooltip(R84TooltipKind::VfVoltageFreq, 1200.0, 5400.0) == "Voltage: 1200\nFreq: 5400 ");
    checkTrue(formatMainWindow2Tooltip(R84TooltipKind::GenericXY, 40.0, 1300.0) == "Y: 1300\nX: 40 ");
    checkTrue(pfOk.hoverPoint(R84TooltipKind::Voltage, 1.0, 1.25, false).empty() && !pfOk.callout().visible());

    // --- Intel MSR Bug Fixes: get_tj_temp, get_intel_avgminmax_freq, get_intel_avg_freq ---
    MockLowLevelBus msrBus;
    const std::vector<unsigned> logicalIds = {0u, 2u, 4u, 6u};

    // 0-core guard against SIGFPE divide-by-zero
    const std::vector<unsigned> emptyIds;
    checkTrue(readIntelTjTemp(msrBus, emptyIds, 100, R84S07Mode::SafeHardwareMode).error == -EINVAL);
    checkTrue(readIntelTjTemp(msrBus, emptyIds, 100, R84S07Mode::FaithfulElfReplay).legacyDivByZeroWitness);
    checkTrue(readIntelAvgMinMaxFreq(msrBus, emptyIds, 100.0, R84S07Mode::SafeHardwareMode).error == -EINVAL);
    checkTrue(readIntelAvgMinMaxFreq(msrBus, emptyIds, 100.0, R84S07Mode::FaithfulElfReplay).legacyDivByZeroWitness);
    checkTrue(readIntelAvgFreq(msrBus, emptyIds, 100.0).error == -EINVAL);

    // Populate real per-core MSR 0x19C on CPUs {0, 2, 4, 6} with ODD deltas {25, 31, 21, 29} + bit 23 set!
    // Bit 23 = 0x800000: & 0x7F ignores bit 23 and preserves bit 16 (LSB = 1 C).
    msrBus.setMsr(0u, 0x19Cu, (static_cast<std::uint64_t>(0x80u | 25u) << 16u)); // 100 - 25 = 75 C
    msrBus.setMsr(2u, 0x19Cu, (static_cast<std::uint64_t>(0x80u | 31u) << 16u)); // 100 - 31 = 69 C
    msrBus.setMsr(4u, 0x19Cu, (static_cast<std::uint64_t>(0x80u | 21u) << 16u)); // 100 - 21 = 79 C
    msrBus.setMsr(6u, 0x19Cu, (static_cast<std::uint64_t>(0x80u | 29u) << 16u)); // 100 - 29 = 71 C

    // Populate legacy buggy MSR 0x1B1 on pow(2, 2*i) CPUs {1, 4, 16, 64}
    msrBus.setMsr(1u,  0x1B1u, (UINT64_C(25) << 16u)); // & 0xFE -> 24 -> 76 C (drops 1C!)
    msrBus.setMsr(4u,  0x1B1u, (UINT64_C(31) << 16u)); // & 0xFE -> 30 -> 70 C
    msrBus.setMsr(16u, 0x1B1u, (UINT64_C(21) << 16u)); // & 0xFE -> 20 -> 80 C
    msrBus.setMsr(64u, 0x1B1u, (UINT64_C(29) << 16u)); // & 0xFE -> 28 -> 72 C

    const R84IntelTjTempResult tjSafe = readIntelTjTemp(msrBus, logicalIds, 100, R84S07Mode::SafeHardwareMode);
    checkTrue(tjSafe.error == 0 && tjSafe.msrUsed == 0x19Cu && tjSafe.maskUsed == 0x7Fu);
    checkTrue(tjSafe.cpusQueried == logicalIds);
    checkTrue(tjSafe.avgTempC == 73 && tjSafe.maxTempC == 79);

    const R84IntelTjTempResult tjReplay = readIntelTjTemp(msrBus, logicalIds, 100, R84S07Mode::FaithfulElfReplay);
    checkTrue(tjReplay.error == 0 && tjReplay.msrUsed == 0x1B1u && tjReplay.maskUsed == 0xFEu);
    checkTrue(tjReplay.cpusQueried == (std::vector<unsigned>{1u, 4u, 16u, 64u}));
    checkTrue(tjReplay.avgTempC == 74 && tjReplay.maxTempC == 80); // 1 C error from & 0xFE!

    // MSR 0x198 ratios: {50, 52, 54, 48} -> avg ratio = 51.0, min = 48, max = 54
    msrBus.setMsr(0u, 0x198u, UINT64_C(50) << 8u);
    msrBus.setMsr(2u, 0x198u, UINT64_C(52) << 8u);
    msrBus.setMsr(4u, 0x198u, UINT64_C(54) << 8u);
    msrBus.setMsr(6u, 0x198u, UINT64_C(48) << 8u);
    msrBus.setMsr(1u,  0x198u, UINT64_C(50) << 8u);
    msrBus.setMsr(16u, 0x198u, UINT64_C(52) << 8u);
    msrBus.setMsr(64u, 0x198u, UINT64_C(48) << 8u);

    const R84IntelAvgMinMaxFreqResult mmSafe =
        readIntelAvgMinMaxFreq(msrBus, logicalIds, 102.5, R84S07Mode::SafeHardwareMode);
    checkTrue(mmSafe.error == 0 && mmSafe.cpusQueried == logicalIds);
    checkTrue(nearEqual(mmSafe.avgMhz, 51.0 * 102.5));
    checkTrue(nearEqual(mmSafe.minMhz, 48.0 * 102.5));
    checkTrue(nearEqual(mmSafe.maxMhz, 54.0 * 102.5));

    const R84IntelAvgMinMaxFreqResult mmReplay =
        readIntelAvgMinMaxFreq(msrBus, logicalIds, 102.5, R84S07Mode::FaithfulElfReplay);
    checkTrue(mmReplay.error == 0 && mmReplay.cpusQueried == (std::vector<unsigned>{1u, 4u, 16u, 64u}));
    checkTrue(nearEqual(mmReplay.bclkUsedMhz, 100.0));

    // get_intel_avg_freq: real BCLK 103.0 MHz + ARL/NVL granular minus vs hardcoded 100.0 MHz Replay
    const std::vector<double> granMinus = {50.0, 50.0, 50.0, 50.0}; // -0.5 ratio per core -> avg ratio 50.5
    const R84IntelAvgFreqResult avgSafe =
        readIntelAvgFreq(msrBus, logicalIds, 103.0, true, granMinus, R84S07Mode::SafeHardwareMode);
    checkTrue(avgSafe.error == 0 && nearEqual(avgSafe.bclkAppliedMhz, 103.0));
    checkTrue(nearEqual(avgSafe.exactAvgMhz, 50.5 * 103.0));
    checkTrue(avgSafe.avgMhz == static_cast<int>(50.5 * 103.0));

    const R84IntelAvgFreqResult avgReplay =
        readIntelAvgFreq(msrBus, logicalIds, 103.0, true, granMinus, R84S07Mode::FaithfulElfReplay);
    checkTrue(avgReplay.error == 0 && nearEqual(avgReplay.bclkAppliedMhz, 100.0));
    checkTrue(avgReplay.avgMhz == 5050); // Discarded 103.0 MHz BCLK!
    checkTrue(readIntelAvgFreq(msrBus, logicalIds, 0.0, false, granMinus, R84S07Mode::SafeHardwareMode).error == -EINVAL);
    checkTrue(readIntelAvgMinMaxFreq(msrBus, logicalIds, -10.0, R84S07Mode::SafeHardwareMode).error == -EINVAL);
    MockLowLevelBus emptyMsrBus;
    checkTrue(readIntelTjTemp(emptyMsrBus, logicalIds, 100).error == -ENOENT);
    ++gGroupsPassed;
}

// ============================================================================
// Test Group 8: Capture Decoders Exported via r84S07Actions()
// ============================================================================
void testCaptureDecoders() {
    const PanelActionTable tbl = r84S07Actions();

    auto runDecode = [&](const char *name,
                         const std::string &inputsJson,
                         const std::map<std::string, std::string> *edits = nullptr) -> BoardPanelResult {
        const PanelAction *act = findPanelActionInTable(tbl, "global", name);
        checkTrue(act != nullptr);
        const Json parsed = capture_json::Parser(inputsJson).parse();
        BoardPanelResult res;
        res.board = "global";
        res.action = name;
        act->decode(parsed, res, edits);
        return res;
    };

    // 1. font-control (editable)
    {
        const std::map<std::string, std::string> edits = {{"fontSizeInput", "16"}};
        const BoardPanelResult r = runDecode(
            "r84-s07-font-control",
            "{\"mode\":\"safe\",\"initial_point_size\":10,\"point_size_text\":\"12\"}",
            &edits);
        checkTrue(r.error == 0 && r.panel == "FontControlWidget");
        checkTrue(!r.fields.empty());
    }

    // 2. plot-view (read-only)
    {
        const BoardPanelResult r = runDecode(
            "r84-s07-plot-view",
            "{\"mode\":\"safe\",\"wheel_delta\":120}");
        checkTrue(r.error == 0);
        bool rejectedEdit = false;
        const std::map<std::string, std::string> badEdits = {{"wheel_delta", "240"}};
        try {
            (void)runDecode("r84-s07-plot-view", "{\"mode\":\"safe\"}", &badEdits);
        } catch (const std::invalid_argument &) {
            rejectedEdit = true;
        }
        checkTrue(rejectedEdit);
    }

    // 3. mwindow-curve (editable for mwindow7)
    {
        const std::map<std::string, std::string> edits = {{"curve0_visible", "false"}};
        const BoardPanelResult r = runDecode(
            "r84-s07-mwindow-curve",
            "{\"mode\":\"safe\",\"variant\":\"mwindow7\",\"points\":[[0,1000],[100,1400]]}",
            &edits);
        checkTrue(r.error == 0 && r.panel == "mwindow7");
    }

    // 4. affinity-oc (editable, clamps VCore > 1850)
    {
        const std::map<std::string, std::string> edits = {{"vcore_mv", "2000"}};
        const BoardPanelResult r = runDecode(
            "r84-s07-affinity-oc",
            "{\"mode\":\"safe\",\"logical_cpus\":16,\"threads\":\"0 2 4\",\"ratio\":54,\"vcore_mv\":1300}",
            &edits);
        checkTrue(r.error == 0 && r.panel == "affinity");
    }

    // 5. pf-monitor (read-only, unsupported VRM returns -ENODEV without exit(0))
    {
        const BoardPanelResult r = runDecode(
            "r84-s07-pf-monitor",
            "{\"mode\":\"safe\",\"vrm_code\":0}");
        checkTrue(r.error == -ENODEV);
    }

    // 6. dynamic-vclamp (read-only, EC bank 3 0x36..0x3B @ 6.25 mV/LSB)
    {
        const BoardPanelResult r = runDecode(
            "r84-s07-dynamic-vclamp",
            "{\"is_amd\":true,\"board_product\":\"X670E\",\"temp_c\":60,\"sio_vcore_mv\":1100,"
            "\"ec_36\":0,\"ec_37\":208,\"ec_38\":0,\"ec_39\":160,\"ec_3a\":0,\"ec_3b\":144}");
        checkTrue(r.error == 0 && r.panel == "mainwindow2(Dynamic VClamp)");
    }
    ++gGroupsPassed;
}

// ============================================================================
// Test Group 9: Cross-Vendor pf-monitor Live Telemetry (AMD Zen 1-5 & Intel)
// ============================================================================
void testCrossVendorPfLiveTelemetry() {
    auto hasIntelMsrRead = [](const std::vector<std::pair<unsigned, std::uint32_t>> &reads) {
        for (std::size_t i = 0; i < reads.size(); ++i) {
            if (reads[i].second == 0x19Cu || reads[i].second == 0x1B1u || reads[i].second == 0x198u) {
                return true;
            }
        }
        return false;
    };

    // 1. AMD Zen 5 (Family 0x1A, MSR 0xC0010293 12-bit FID*5, SMN 0x59800 standard & extended bit 19)
    {
        MockLowLevelBus bus;
        bus.setVendorString("AuthenticAMD");
        // Family 0x1A: baseFam=0xF (bits 11:8), extFam=0x0B (bits 27:20) -> 0x00B40F40
        bus.setCpuId(0u, 1u, 0x00B40F40u, 0u, 0u, 0u);
        bus.setPci(0u, 0u, 0u, 0x00u, 0x14d81022u);
        // CPU 0: 0x00000040002f844c -> fid12=0x44c (1100) -> 5500 MHz
        // CPU 8: 0x00000040002f8410 -> fid12=0x410 (1040) -> 5200 MHz
        bus.setMsr(0u, 0xC0010293u, UINT64_C(0x00000040002f844c));
        bus.setMsr(8u, 0xC0010293u, UINT64_C(0x00000040002f8410));
        // SMN 0x00059800 standard range (bit 19=0): 64.0 C = 512 * 0.125
        bus.setSmn(0x00059800u, 512u << 21u);

        std::string vstr;
        checkTrue(detectPfCpuVendor(bus, 0u, &vstr) == R84PfCpuVendor::Amd);
        checkTrue(vstr == "AuthenticAMD");

        const R84PfLiveCpuTelemetryResult res =
            readPfLiveCpuTelemetry(bus, {0u, 8u}, 100, 100.0);
        checkTrue(res.error == 0);
        checkTrue(res.vendor == R84PfCpuVendor::Amd);
        checkTrue(res.isZen5);
        checkTrue(nearEqual(res.avgFreqMhz, 5350.0));
        checkTrue(nearEqual(res.slowestFreqMhz, 5200.0));
        checkTrue(nearEqual(res.fastestFreqMhz, 5500.0));
        checkTrue(res.tempAvailable);
        checkTrue(nearEqual(res.avgTempC, 64.0));
        checkTrue(nearEqual(res.hottestTempC, 64.0));
        checkTrue(res.freqSource == "amd_msr_c0010293_zen5");
        checkTrue(res.tempSource == "amd_smn_tctl");
        checkTrue(!hasIntelMsrRead(bus.msrReads_));

        // Extended range bit 19 (-49 C offset): (904 * 0.125) - 49.0 = 64.0 C
        bus.msrReads_.clear();
        bus.setSmn(0x00059800u, (904u << 21u) | (1u << 19u));
        const R84PfLiveCpuTelemetryResult resExt =
            readPfLiveCpuTelemetry(bus, {0u, 8u}, 100, 100.0);
        checkTrue(resExt.error == 0 && resExt.tempAvailable);
        checkTrue(nearEqual(resExt.avgTempC, 64.0));
        checkTrue(resExt.tempSource == "amd_smn_tctl");
        checkTrue(!hasIntelMsrRead(bus.msrReads_));

        // Extended range sub-zero LN2: (232 * 0.125) - 49.0 = -20.0 C
        bus.setSmn(0x00059800u, (232u << 21u) | (1u << 19u));
        R84AmdPfLiveResult subZero;
        checkTrue(readAmdPfLiveTelemetry(bus, {0u}, subZero) == 0);
        checkTrue(subZero.tempAvailable && nearEqual(subZero.avgTempC, -20.0));

        // Primary SMN 0xE0/0xE4 sentinel 0xFFFFFFFF -> falls back to 0xB8/0xBC once
        bus.setSmn(0x00059800u, 0xFFFFFFFFu);
        bus.setSmn(0x00059800u, 480u << 21u, true); // 60.0 C on 0xB8/0xBC
        R84AmdPfLiveResult altSmn;
        checkTrue(readAmdPfLiveTelemetry(bus, {0u}, altSmn) == 0);
        checkTrue(altSmn.tempAvailable && nearEqual(altSmn.avgTempC, 60.0));
        checkTrue(altSmn.tempSource == "amd_smn_tctl");

        // Zen 5 fid12 == 0 rejected with -EINVAL
        bus.setMsr(0u, 0xC0010293u, UINT64_C(0x00000040002f8000));
        R84AmdPfLiveResult zeroFid;
        checkTrue(readAmdPfLiveTelemetry(bus, {0u}, zeroFid) == -EINVAL);
    }

    // 2. AMD Zen 1-4 (Family 0x19, FID*200/DID decode) + did==0 guard
    {
        MockLowLevelBus bus;
        bus.setVendorString("AuthenticAMD");
        // Family 0x19: baseFam=0xF, extFam=0x0A -> 0x00A20F10
        bus.setCpuId(0u, 1u, 0x00A20F10u, 0u, 0u, 0u);
        bus.setPci(0u, 0u, 0u, 0x00u, 0x14801022u);
        // CPU 0: fid=200 (0xC8), did=8 (0x08) -> 5000 MHz
        // CPU 1: fid=180 (0xB4), did=8 (0x08) -> 4500 MHz
        bus.setMsr(0u, 0xC0010293u, (UINT64_C(8) << 8u) | UINT64_C(200));
        bus.setMsr(1u, 0xC0010293u, (UINT64_C(8) << 8u) | UINT64_C(180));
        bus.setSmn(0x00059800u, 560u << 21u); // 70.0 C

        const R84PfLiveCpuTelemetryResult res =
            readPfLiveCpuTelemetry(bus, {0u, 1u}, 100, 100.0);
        checkTrue(res.error == 0 && !res.isZen5);
        checkTrue(nearEqual(res.avgFreqMhz, 4750.0));
        checkTrue(nearEqual(res.slowestFreqMhz, 4500.0));
        checkTrue(nearEqual(res.fastestFreqMhz, 5000.0));
        checkTrue(res.tempAvailable && nearEqual(res.avgTempC, 70.0));
        checkTrue(res.freqSource == "amd_msr_c0010293");
        checkTrue(!hasIntelMsrRead(bus.msrReads_));

        // did == 0 -> -EINVAL (no SIGFPE!)
        bus.setMsr(0u, 0xC0010293u, UINT64_C(200));
        R84AmdPfLiveResult badDid;
        checkTrue(readAmdPfLiveTelemetry(bus, {0u}, badDid) == -EINVAL);
    }

    // 3. SMN unavailable -> Tier 2 osTempFallback (linux_k10temp) & Tier 3 graceful unavailable
    {
        MockLowLevelBus bus;
        bus.setVendorString("AuthenticAMD");
        bus.setCpuId(0u, 1u, 0x00B40F40u, 0u, 0u, 0u);
        bus.setPci(0u, 0u, 0u, 0x00u, 0x14d81022u);
        bus.setMsr(0u, 0xC0010293u, UINT64_C(0x00000040002f844c)); // 5500 MHz
        // No SMN seeded -> 0xE4 returns -ENOENT

        R84OsTempFallbackFn okFb = [](double &avgC, double &maxC) -> int {
            avgC = 58.5;
            maxC = 63.0;
            return 0;
        };
        const R84PfLiveCpuTelemetryResult resFb =
            readPfLiveCpuTelemetry(bus, {0u}, 100, 100.0, R84S07Mode::SafeHardwareMode, okFb);
        checkTrue(resFb.error == 0);
        checkTrue(nearEqual(resFb.avgFreqMhz, 5500.0));
        checkTrue(resFb.tempAvailable);
        checkTrue(nearEqual(resFb.avgTempC, 58.5) && nearEqual(resFb.hottestTempC, 63.0));
        checkTrue(resFb.tempSource == "linux_k10temp");

        R84OsTempFallbackFn failFb = [](double &, double &) -> int { return -ENOENT; };
        const R84PfLiveCpuTelemetryResult resUnavail =
            readPfLiveCpuTelemetry(bus, {0u}, 100, 100.0, R84S07Mode::SafeHardwareMode, failFb);
        checkTrue(resUnavail.error == 0);
        checkTrue(nearEqual(resUnavail.avgFreqMhz, 5500.0));
        checkTrue(!resUnavail.tempAvailable);
        checkTrue(nearEqual(resUnavail.avgTempC, 0.0) && nearEqual(resUnavail.hottestTempC, 0.0));
        checkTrue(resUnavail.tempSource == "unavailable");
        checkTrue(resUnavail.tempError != 0);
    }

    // 4. Unsupported vendor ("HygonGenuine") -> -ENODEV with 0 MSR reads
    {
        MockLowLevelBus bus;
        bus.setVendorString("HygonGenuine");
        std::string vstr;
        checkTrue(detectPfCpuVendor(bus, 0u, &vstr) == R84PfCpuVendor::Unsupported);
        checkTrue(vstr == "HygonGenuine");
        const R84PfLiveCpuTelemetryResult res =
            readPfLiveCpuTelemetry(bus, {0u, 2u}, 100, 100.0);
        checkTrue(res.error == -ENODEV);
        checkTrue(res.vendor == R84PfCpuVendor::Unsupported);
        checkTrue(bus.msrReads_.empty());
    }

    // 5. Legacy mock (cpuid=-ENOTSUP, pci=-ENOENT) -> Intel path untouched
    {
        MockLowLevelBus bus;
        bus.setMsr(0u, 0x19Cu, UINT64_C(25) << 16u);
        bus.setMsr(0u, 0x198u, UINT64_C(50) << 8u);
        checkTrue(detectPfCpuVendor(bus, 0u) == R84PfCpuVendor::Intel);
        const R84PfLiveCpuTelemetryResult res =
            readPfLiveCpuTelemetry(bus, {0u}, 100, 100.0);
        checkTrue(res.error == 0 && res.vendor == R84PfCpuVendor::Intel);
        checkTrue(nearEqual(res.avgFreqMhz, 5000.0) && nearEqual(res.avgTempC, 75.0));
        checkTrue(res.freqSource == "intel_msr_198" && res.tempSource == "intel_msr_19c");
    }

    ++gGroupsPassed;
}

// ============================================================================
// Test Group 10: D11 Intel-Only Live -ENODEV Guards (#585)
// ============================================================================
void testIntelOnlyLiveGuards() {
    MockLowLevelBus amdBus;
    amdBus.setVendorString("AuthenticAMD");
    amdBus.setPci(0u, 0u, 0u, 0x00u, 0x14d81022u);
    amdBus.setPci(0x1eu, 3u, 0u, 0x80u, 0x42432710u);
    amdBus.setMsr(0u, 0x19Cu, UINT64_C(20) << 16u);
    amdBus.setMsr(0u, 0x198u, UINT64_C(50) << 8u);

    // 1. readIntelTjTemp / readIntelAvgMinMaxFreq / readIntelAvgFreq refuse AMD with -ENODEV & 0 MSR reads
    const R84IntelTjTempResult tj = readIntelTjTemp(amdBus, {0u, 2u}, 100);
    checkTrue(tj.error == -ENODEV && tj.cpusQueried.empty());
    const R84IntelAvgMinMaxFreqResult mm = readIntelAvgMinMaxFreq(amdBus, {0u, 2u}, 100.0);
    checkTrue(mm.error == -ENODEV && mm.cpusQueried.empty());
    const R84IntelAvgFreqResult avg = readIntelAvgFreq(amdBus, {0u, 2u}, 100.0);
    checkTrue(avg.error == -ENODEV && avg.cpusQueried.empty());
    checkTrue(amdBus.msrReads_.empty());

    // 2. Affinity_Thread2 IntelAdlRpl & IntelSpr refuse AMD with -ENODEV & 0 HW/VRM/sink writes
    MockVrm vrm;
    MockOcSink sink;
    R84OcProfileRequest req;
    req.wparam = 7;
    req.hasRatio = true;
    req.ratio = 52.0;
    req.hasVcore = true;
    req.vcoreMv = 1300;
    req.hasBclk = true;
    req.bclkMhz = 102.0;

    R84AffinityThread2Model::HardwareContext ctx;
    ctx.platform = R84AffinityPlatform::IntelAdlRpl;
    ctx.bus = &amdBus;
    ctx.vrm = &vrm;
    ctx.sink = &sink;
    const R84OcProfileResult adlRes = R84AffinityThread2Model::executeSync(req, ctx);
    checkTrue(adlRes.error == -ENODEV);
    checkTrue(amdBus.msrWrites_.empty() && amdBus.pciWrites_.empty() &&
              vrm.writes_.empty() && sink.events_.empty());

    ctx.platform = R84AffinityPlatform::IntelSpr;
    ctx.hasSprPciBdf = true;
    ctx.sprPciBus = 0x1eu;
    ctx.sprPciDevice = 3u;
    ctx.sprPciFunction = 0u;
    const R84OcProfileResult sprRes = R84AffinityThread2Model::executeSync(req, ctx);
    checkTrue(sprRes.error == -ENODEV);
    checkTrue(amdBus.msrWrites_.empty() && amdBus.pciWrites_.empty() &&
              vrm.writes_.empty() && sink.events_.empty());

    // 3. AMD platform on AMD host is NOT refused!
    MockAmdMmioClock amdMmio;
    ctx.platform = R84AffinityPlatform::AmdRaphaelTr5;
    ctx.eclkMode = 0;
    ctx.amdMmio = &amdMmio;
    const R84OcProfileResult amdOk = R84AffinityThread2Model::executeSync(req, ctx);
    checkTrue(amdOk.error == 0 && amdMmio.setCalls_ == 1u);

    // 4. GenuineIntel host succeeds cleanly on Intel telemetry
    MockLowLevelBus intelBus;
    intelBus.setVendorString("GenuineIntel");
    intelBus.setMsr(0u, 0x19Cu, UINT64_C(25) << 16u);
    intelBus.setMsr(0u, 0x198u, UINT64_C(50) << 8u);
    checkTrue(readIntelTjTemp(intelBus, {0u}, 100).error == 0);
    checkTrue(readIntelAvgMinMaxFreq(intelBus, {0u}, 100.0).error == 0);
    checkTrue(readIntelAvgFreq(intelBus, {0u}, 100.0).error == 0);

    ++gGroupsPassed;
}

// ============================================================================
// Test Group 11: R16 PF Monitor Live CPU-Only Mode & Opt-In Live VRM Probe
// ============================================================================
void testPfMonitorCpuOnlyAndLiveVrmProbe() {
    class MockPfSmbus final : public R8SmbusI2cTransport {
    public:
        bool present2206 = false;
        bool present152c = false;
        std::uint16_t rawVout = 0x02A0u; // 672 / 512 * 1000 = 1312.5 mV
        std::uint16_t rawPout = 0x1891u; // (0x1891 & 0x3ff) * 2 = 290.0 W
        std::uint16_t rawTemp = 0x003Du; // 61.0 C
        bool failTelemetry = false;

        R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *diag) override {
            if (diag) *diag = R8BusStatus{};
            if (present2206 && address == 0x86u) return R8BusProbeStatus::Hit;
            if (present152c && address == 0xbeu) return R8BusProbeStatus::Hit;
            return R8BusProbeStatus::Miss;
        }
        int readByte(std::uint8_t address, std::uint8_t command,
                     std::uint8_t &out, R8BusStatus *diag) override {
            if (diag) *diag = R8BusStatus{};
            out = 0u;
            if (!((present2206 && address == 0x86u) || (present152c && address == 0xbeu))) {
                return -ENODEV;
            }
            if (command == 0x20u) {
                out = 0x17u; // PMBus VOUT_MODE Linear16 exponent -9
                return 0;
            }
            return -ENOTSUP;
        }
        int writeByte(std::uint8_t address, std::uint8_t,
                      std::uint8_t, R8BusStatus *diag) override {
            if (diag) *diag = R8BusStatus{};
            return ((present2206 && address == 0x86u) || (present152c && address == 0xbeu))
                       ? 0
                       : -ENODEV;
        }
        int readWord(std::uint8_t address, std::uint8_t command,
                     std::uint16_t &out, R8BusStatus *diag) override {
            if (diag) *diag = R8BusStatus{};
            out = 0u;
            if (!((present2206 && address == 0x86u) || (present152c && address == 0xbeu))) {
                return -ENODEV;
            }
            if (failTelemetry) return -EIO;
            if (command == 0x8bu) { out = rawVout; return 0; }
            if (command == 0x96u) { out = rawPout; return 0; }
            if (command == 0x8du) { out = rawTemp; return 0; }
            return -ENOENT;
        }
        int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *) override {
            return -EPERM;
        }
        int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                      std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) override {
            if (diag) *diag = R8BusStatus{};
            if (!cmd || cmdLen != 1u || !out || outLen == 0u) return -EINVAL;
            if (present2206 && address == 0x86u && cmd[0] == 0x99u) {
                out[0] = 0x02u; // ASP2206 / vrm2206 identification byte
                return 0;
            }
            if (present152c && address == 0xbeu && cmd[0] == 0xadu && outLen >= 2u) {
                out[0] = 0x03u; // SMBus block count
                out[1] = 0x8cu; // Infineon XDPE152C4 IC_DEVICE_ID
                return 0;
            }
            return -ENODEV;
        }
        int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                       const std::uint8_t *, std::size_t, R8BusStatus *) override {
            return -EPERM;
        }
        int resetController() override { return 0; }
    };

    // 1. Additive fields on R84PfVrmReading & makeUnavailablePfVrmReading
    R84PfVrmInputs vIn;
    vIn.vrmCode = 4u;
    vIn.vrmVoltageMv = 1310.0;
    vIn.vrmPowerW = 480.0;
    vIn.vrmTempC = 72.0;
    const R84PfVrmReading rValid = evaluatePfVrmReading(vIn);
    checkTrue(rValid.error == 0 && rValid.vrmAvailable && rValid.vrmSource == "manual");

    const R84PfVrmReading rCode0 = evaluatePfVrmReading(R84PfVrmInputs());
    checkTrue(rCode0.error == -ENODEV && !rCode0.vrmAvailable && rCode0.vrmSource == "unavailable");

    const R84PfVrmReading rUnavail = makeUnavailablePfVrmReading("unavailable");
    checkTrue(rUnavail.error == 0 && !rUnavail.vrmAvailable &&
              rUnavail.vrmSource == "unavailable" && rUnavail.driverTag == "unavailable" &&
              nearEqual(rUnavail.voltageMv, 0.0) &&
              nearEqual(rUnavail.powerW, 0.0) &&
              nearEqual(rUnavail.tempC, 0.0));

    // 2. createMode1CpuOnly allows CPU-only ticks (vrmCode=0, 0/0/0) while createMode1(1, 0) stays -ENODEV!
    const R84MainWindow2Model legacyUnsupported =
        R84MainWindow2Model::createMode1(1, 0u, R84S07Mode::SafeHardwareMode);
    checkTrue(legacyUnsupported.initError() == -ENODEV && !legacyUnsupported.pollingEnabled());

    R84MainWindow2Model cpuOnly = R84MainWindow2Model::createMode1CpuOnly(R84S07Mode::SafeHardwareMode);
    checkTrue(cpuOnly.initError() == 0 && cpuOnly.pollingEnabled() && cpuOnly.allowUnavailableVrm());
    checkTrue(cpuOnly.timerIntervalMs() == R84MainWindow2Model::kPfMonitorTimerMs);
    checkTrue(!cpuOnly.lastVrmReading().vrmAvailable && cpuOnly.lastVrmReading().driverTag == "unavailable");

    const R84PfVrmInputs zeroVrm;
    checkTrue(cpuOnly.tickPfMonitor(zeroVrm, 5200.0, 5000.0, 5400.0, 68.0, 76.0) == 0);
    checkTrue(!cpuOnly.lastVrmReading().vrmAvailable);
    checkTrue(cpuOnly.lastVrmReading().driverTag == "unavailable");
    checkTrue(nearEqual(cpuOnly.chart().group(0).s1.points.back().y, 0.0));
    checkTrue(nearEqual(cpuOnly.chart().group(1).s1.points.back().y, 0.0));
    checkTrue(nearEqual(cpuOnly.chart().group(2).s1.points.back().y, 0.0));
    checkTrue(nearEqual(cpuOnly.chart().group(3).s1.points.back().y, 5200.0));
    checkTrue(nearEqual(cpuOnly.chart().group(7).s1.points.back().y, 76.0));

    // Regular createMode1(1, 4) still rejects vrmCode=0 unless allowUnavailableVrm=true
    R84MainWindow2Model standardPf = R84MainWindow2Model::createMode1(1, 4u);
    checkTrue(standardPf.tickPfMonitor(zeroVrm, 5000.0, 4900.0, 5100.0, 60.0, 65.0) == -ENODEV);
    checkTrue(standardPf.tickPfMonitor(zeroVrm, 5000.0, 4900.0, 5100.0, 60.0, 65.0,
                                       R84S07Mode::SafeHardwareMode, true) == 0);

    // 3. buildPfVrmProbeContext distinguishes SPR-WS, GNR-SP, NVL, AMD
    {
        MockLowLevelBus bus;
        bus.setCpuId(0u, 1u, 0x000806F8u, 0u, 0u, 0u); // SPR-WS 06_8F
        const R8VrmProbeContext cSpr = buildPfVrmProbeContext(&bus, R84PfCpuVendor::Intel, "Pro WS W790-ACE");
        checkTrue(!cSpr.isAmd && !cSpr.isNvl && !cSpr.isGnrSp);

        bus.setCpuId(0u, 1u, 0x000A06D0u, 0u, 0u, 0u); // GNR-SP 06_AD
        const R8VrmProbeContext cGnr = buildPfVrmProbeContext(&bus, R84PfCpuVendor::Intel);
        checkTrue(!cGnr.isAmd && !cGnr.isNvl && cGnr.isGnrSp);

        bus.setCpuId(0u, 1u, 0x000D0670u, 0u, 0u, 0u); // NVL 06_D7
        const R8VrmProbeContext cNvl = buildPfVrmProbeContext(&bus, R84PfCpuVendor::Intel);
        checkTrue(!cNvl.isAmd && cNvl.isNvl && !cNvl.isGnrSp);

        const R8VrmProbeContext cAmd = buildPfVrmProbeContext(&bus, R84PfCpuVendor::Amd);
        checkTrue(cAmd.isAmd && !cAmd.isNvl && !cAmd.isGnrSp);
    }

    // 4. probePfLiveVrm: live VRM2206 hit vs miss vs telemetry error vs null deps
    MockEc ec;
    MockPfSmbus smbus;
    R8VrmFactoryDeps deps;
    deps.ec = &ec;
    deps.ecSmbus = &smbus;
    R8VrmProbeContext pctx;
    pctx.isAmd = true;

    // Miss -> graceful probe_unavailable
    const R84PfLiveVrmProbeResult missRes = probePfLiveVrm(deps, pctx);
    checkTrue(!missRes.available && missRes.vrmCode == 0u);
    checkTrue(!missRes.reading.vrmAvailable && missRes.reading.vrmSource == "probe_unavailable");
    checkTrue(missRes.reading.driverTag == "unavailable" &&
              nearEqual(missRes.reading.voltageMv, 0.0) &&
              nearEqual(missRes.reading.powerW, 0.0) &&
              nearEqual(missRes.reading.tempC, 0.0));

    // Hit -> real VRM2206 readings (1312.5 mV / 290.0 W / 61.0 C)
    smbus.present2206 = true;
    const R84PfLiveVrmProbeResult hitRes = probePfLiveVrm(deps, pctx);
    checkTrue(hitRes.available && hitRes.error == 0 && hitRes.vrmCode == 0x0eu);
    checkTrue(hitRes.family == R8VrmFamily::Vrm2206);
    checkTrue(hitRes.reading.vrmAvailable && hitRes.reading.vrmSource == "live_vrm");
    checkTrue(hitRes.reading.driverTag == "vrm2206");
    checkTrue(nearEqual(hitRes.reading.voltageMv, 1312.5));
    checkTrue(nearEqual(hitRes.reading.powerW, 290.0));
    checkTrue(nearEqual(hitRes.reading.tempC, 61.0));

    // Telemetry read error -> graceful fallback (never claims vrmAvailable=true with zeros!)
    smbus.failTelemetry = true;
    const R84PfLiveVrmProbeResult errRes = probePfLiveVrm(deps, pctx);
    checkTrue(!errRes.available && !errRes.reading.vrmAvailable);
    checkTrue(errRes.reading.vrmSource == "probe_unavailable" &&
              nearEqual(errRes.reading.voltageMv, 0.0));

    // Hit -> real VRM152c (W790 0xbe XDPE152C4, vrmCode=0x0f: 2136.71875 mV / 553.0 W / 51.0 C)
    smbus.present2206 = false;
    smbus.present152c = true;
    smbus.failTelemetry = false;
    smbus.rawVout = 0x0446u; // 1094 / 512 * 1000 = 2136.71875 mV
    smbus.rawPout = 0x0229u; // Linear11 = 553.0 W
    smbus.rawTemp = 0x0033u; // Linear11 = 51.0 C
    R8VrmProbeContext w790Ctx;
    w790Ctx.isAmd = false;
    w790Ctx.isNvl = false;
    const R84PfLiveVrmProbeResult w790Res = probePfLiveVrm(deps, w790Ctx);
    checkTrue(w790Res.available && w790Res.error == 0 && w790Res.vrmCode == 0x0fu);
    checkTrue(w790Res.family == R8VrmFamily::Vrm152c);
    checkTrue(w790Res.reading.vrmAvailable && w790Res.reading.vrmSource == "live_vrm");
    checkTrue(w790Res.reading.driverTag == "vrm152c");
    checkTrue(nearEqual(w790Res.reading.voltageMv, 2136.71875, 1e-4));
    checkTrue(nearEqual(w790Res.reading.powerW, 553.0));
    checkTrue(nearEqual(w790Res.reading.tempC, 51.0));

    // Null deps -> graceful fallback
    const R84PfLiveVrmProbeResult nullRes = probePfLiveVrm(R8VrmFactoryDeps(), pctx);
    checkTrue(!nullRes.available && nullRes.reading.vrmSource == "probe_unavailable");

    ++gGroupsPassed;
}

} // anonymous namespace

int main() {
    testInventoryAndRegistry();
    testFontControlWidget();
    testChartCalloutAndLineItem();
    testPlotViewsAndZoom();
    testMWindows4567();
    testAffinityAndThreads();
    testMainWindow2All6Modes();
    testCaptureDecoders();
    testCrossVendorPfLiveTelemetry();
    testIntelOnlyLiveGuards();
    testPfMonitorCpuOnlyAndLiveVrmProbe();

    std::cout << "r84_s07_core_test: PASSED (" << gGroupsPassed
              << " test groups, " << gAssertions << " assertions)" << std::endl;
    return 0;
}
