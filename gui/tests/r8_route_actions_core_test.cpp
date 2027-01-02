// SPDX-License-Identifier: GPL-2.0-only
#include "../core/r8_route_actions.h"
#include "../core/board_panel.h"
#include "../core/bounded_json.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {
using namespace octool::core;
using capture_json::Json;

unsigned scenarioGroups = 0;
unsigned assertionsChecked = 0;

bool nearEqual(double a, double b) {
    return std::fabs(a - b) < 1e-9;
}

class MockClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        if (cancelAtDelay_ >= 0 && delayCalls_ == cancelAtDelay_) return -ECANCELED;
        ++delayCalls_;
        now_ += us;
        return 0;
    }
    std::uint64_t now_ = 0;
    int delayCalls_ = 0;
    int cancelAtDelay_ = -1;
};

class ScriptedNpuBus final : public R8LowLevelBus {
public:
    struct WriteOp {
        unsigned cpu;
        std::uint32_t reg;
        std::uint64_t val;
    };
    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0; return -ENOTSUP; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return -ENOTSUP; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return -ENOTSUP; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return -ENOTSUP; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0; return -ENOTSUP; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return -ENOTSUP; }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        out = 0;
        return -ENOTSUP;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { return -ENOTSUP; }
    int msrRead(unsigned, std::uint32_t reg, std::uint64_t &out) override {
        out = 0;
        assert(reg == 0x150u);
        const int idx = readCount_++;
        if (failReadAt_ >= 0 && idx == failReadAt_) return failReadErr_;
        if (phase_ == 1) {
            if (getReplies_.empty()) return -EIO;
            const std::size_t pos = getIdx_ < getReplies_.size() ? getIdx_++ : getReplies_.size() - 1u;
            out = getReplies_[pos];
            return 0;
        }
        if (phase_ == 2) {
            if (setReplies_.empty()) return -EIO;
            const std::size_t pos = setIdx_ < setReplies_.size() ? setIdx_++ : setReplies_.size() - 1u;
            out = setReplies_[pos];
            return 0;
        }
        return -EIO;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        writes_.push_back(WriteOp{cpu, reg, value});
        const int idx = static_cast<int>(writes_.size()) - 1;
        if (failWriteAt_ >= 0 && idx == failWriteAt_) return failWriteErr_;
        const std::uint32_t hi = static_cast<std::uint32_t>(value >> 32u);
        if (hi == 0x80000810u) phase_ = 1;
        else if (hi == 0x80000811u) phase_ = 2;
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override {
        CpuIdReply r;
        r.error = -ENOTSUP;
        return r;
    }
    R8Clock &clock() override { return clock_; }

    MockClock clock_;
    std::vector<std::uint64_t> getReplies_;
    std::vector<std::uint64_t> setReplies_;
    std::vector<WriteOp> writes_;
    std::size_t getIdx_ = 0;
    std::size_t setIdx_ = 0;
    int phase_ = 0;
    int readCount_ = 0;
    int failWriteAt_ = -1;
    int failWriteErr_ = -EIO;
    int failReadAt_ = -1;
    int failReadErr_ = -EIO;
};

class ScriptedSysfs final : public R8SysfsTransport {
public:
    int listPciDevices(std::vector<MockPciSysfsDevice> &out) override {
        if (listErr_ != 0) return listErr_;
        out = devices_;
        return 0;
    }
    int writeSysfs(const std::string &path, const std::string &value) override {
        int rc = 0;
        if (!failPath_.empty() && path == failPath_) rc = failErr_;
        log_.emplace_back(path, value, rc);
        return rc;
    }
    std::vector<MockPciSysfsDevice> devices_;
    std::vector<SysfsWriteRecord> log_;
    int listErr_ = 0;
    std::string failPath_;
    int failErr_ = -EACCES;
};

MenuRouteCapture baseCapture(MenuEdition ed, std::uint16_t vendor, const std::string &product) {
    MenuRouteCapture c(ed, vendor);
    c.baseboard = MenuBaseboard{"ASUSTeK COMPUTER INC.", product};
    c.nvl = false;
    c.gnr = false;
    c.linuxTr5Found = false;
    c.linuxShimada = false;
    c.vrmCode = 1;
    if (ed == MenuEdition::LinuxElfR8) {
        c.linuxStrixHalo = false;
        c.nvlSmbusProbe20 = SmbusProbeOutcome::Miss;
    }
    return c;
}

const BoardPanelField *findField(const BoardPanelResult &r, const std::string &name) {
    for (std::size_t i = 0; i < r.fields.size(); ++i) {
        if (r.fields[i].control == name) return &r.fields[i];
    }
    return nullptr;
}

void expectField(const BoardPanelResult &r, const char *name, const char *expected) {
    const auto *f = findField(r, name);
    assert(f && f->display == expected);
    ++assertionsChecked;
}

void testPlatformDetectors() {
    // 1. Strix Halo & GPT detection (is_strix_halo 0x228bf0 & is_gpt 0x228b80)
    {
        const std::vector<PciIdEntry> strixPci = {PciIdEntry(0x1022, 0x1507)};
        const StrixHaloDetectResult amdStrix = detectStrixHaloAndGpt(true, strixPci);
        assert(amdStrix.isGpt && amdStrix.isStrixHalo && amdStrix.setToGptCalls == 2u);

        // Intel host NEVER invokes is_strix_halo() even if PCI 1022:1507 were spoofed!
        const StrixHaloDetectResult intelSpoof = detectStrixHaloAndGpt(false, strixPci);
        assert(!intelSpoof.isGpt && !intelSpoof.isStrixHalo && intelSpoof.setToGptCalls == 0u);

        // Legacy GPT-only PCI 1022:1122
        const std::vector<PciIdEntry> gptOnly = {PciIdEntry(0x1022, 0x1122)};
        const StrixHaloDetectResult amdGpt = detectStrixHaloAndGpt(true, gptOnly);
        assert(amdGpt.isGpt && !amdGpt.isStrixHalo && amdGpt.setToGptCalls == 1u);

        // Ordinary AMD host
        const StrixHaloDetectResult amdPlain = detectStrixHaloAndGpt(true, {PciIdEntry(0x1022, 0x14e8)});
        assert(!amdPlain.isGpt && !amdPlain.isStrixHalo && amdPlain.setToGptCalls == 0u);
        assertionsChecked += 4;
    }

    // 2. isit_gnr_sp() R8 (0x39b1e0) vs Legacy (0x390410)
    {
        const std::vector<PciIdEntry> empty;
        const std::vector<PciIdEntry> one3258 = {PciIdEntry(0x8086, 0x3258)};
        const std::vector<PciIdEntry> two3258 = {PciIdEntry(0x8086, 0x3258), PciIdEntry(0x8086, 0x3258)};

        // Non-Intel host bridge always returns false in R8 even with 2x 8086:3258 or 0x09a0
        assert(!detectGnrSpR8(0x1022, 0x09a0, two3258));
        assert(detectGnrSpLegacy(two3258));
        assert(!detectGnrSpLegacy(one3258));

        // Intel host with >=2x 8086:3258 -> true regardless of hostBridgeDevice
        assert(detectGnrSpR8(0x8086, 0x4660, two3258));

        // Single-socket GNR/W890 host bridge ID boundary [0x09a0..0x09b0]
        assert(!detectGnrSpR8(0x8086, 0x099f, empty));
        for (std::uint16_t dev = 0x09a0u; dev <= 0x09b0u; ++dev) {
            assert(detectGnrSpR8(0x8086, dev, empty));
            assert(!detectGnrSpLegacy(empty));
            ++assertionsChecked;
        }
        assert(!detectGnrSpR8(0x8086, 0x09b1, empty));
        assert(!detectGnrSpR8(0x8086, 0x099f, one3258));

        // 4-arg CPUID leaf 1 disambiguation for shared 0x09a2 host bridge (SPR/EMR/ICX vs GNR-SP/D)
        assert(!detectGnrSpR8(0x8086, 0x09a2, one3258, 0x000806F8u)); // SPR-WS 06_8F -> false!
        assert(!detectGnrSpR8(0x8086, 0x09a2, two3258, 0x000806F8u)); // Dual-socket SPR 06_8F -> false!
        assert(!detectGnrSpR8(0x8086, 0x09a2, one3258, 0x000C06F2u)); // EMR 06_CF -> false!
        assert(!detectGnrSpR8(0x8086, 0x09a2, empty,   0x000606A6u)); // ICX 06_6A -> false!
        assert(!detectGnrSpR8(0x8086, 0x09a2, empty,   0x000606C1u)); // ICX-D 06_6C -> false!
        assert(detectGnrSpR8(0x8086,  0x09a2, empty,   0x000A06D0u)); // GNR-SP 06_AD -> true!
        assert(detectGnrSpR8(0x8086,  0x4660, empty,   0x000A06E0u)); // GNR-D 06_AE -> true!
        assert(!detectGnrSpR8(0x1022, 0x09a2, two3258, 0x000A06D0u)); // Non-Intel vendor -> always false!
        assert(detectGnrSpR8(0x8086,  0x09a2, empty,   0u));          // 0u -> exact R8 ELF PCI fallback
        assertionsChecked += 15;
    }

    // 3. checkvrm() R8 gates (MANGO/VZEDC exclusion, Strix Halo 0x18 & NVL reg 0x99 -> 0x16/0x17/0x15)
    {
        assert(evaluateCheckVrmR8(true, "Pro WS STRIX HALO", true, false, 0) == 0x18u);
        // Non-"Pro WS" on Strix Halo immediately returns 0 (even if ecsmb42/nvl40 set!)
        assert(evaluateCheckVrmR8(true, "ROG STRIX HALO", true, true, 0x2502u) == 0u);
        assert(evaluateCheckVrmR8(true, "Pro WS STRIX HALO", false, false, 0) == 0u);
        // D00-02 regression: MANGO / VZEDC early-zero exclusion + Strix Halo 0x42 miss fallthrough.
        assert(evaluateCheckVrmR8(false, "ASUS MANGO BOARD", true, true, 0x5254u) == 0u);
        assert(evaluateCheckVrmR8(false, "ROG MAXIMUS Z990 VZEDC", true, true, 0x5254u) == 0u);
        assert(evaluateCheckVrmR8(true, "Pro WS STRIX HALO", false, true, 0x5254u) == 0x17u);

        assert(evaluateCheckVrmR8(false, "ROG MAXIMUS Z990 APEX", false, true, 0x2502u) == 0x16u);
        assert(evaluateCheckVrmR8(false, "ROG MAXIMUS Z990 APEX", false, true, 0x5254u) == 0x17u);
        assert(evaluateCheckVrmR8(false, "ROG MAXIMUS Z990 APEX", false, true, 0x5452u) == 0x17u);
        assert(evaluateCheckVrmR8(false, "ROG MAXIMUS Z990 APEX", false, true, 0x5202u) == 0x17u);
        assert(evaluateCheckVrmR8(false, "ROG MAXIMUS Z990 APEX", false, true, 0x1234u) == 0x15u);
        assertionsChecked += 11;
    }

    // 4. Fail-closed SMBus 0x20 status evaluation vs legacy false-positive quirk
    {
        // Silent 0x00 (/dev/mem EACCES / unmapped MMIO) & 0x01 (HOST_BUSY timeout)
        assert(evaluateSmbus20Status(true, true, false, 0x00u) == SmbusProbeOutcome::BusError);
        assert(evaluateLegacySmbus20Quirk(0x00u) == true); // Proves original false positive!
        assert(evaluateSmbus20Status(true, true, false, 0x01u) == SmbusProbeOutcome::BusError);
        assert(evaluateLegacySmbus20Quirk(0x01u) == true); // Proves original busy-hang false positive!

        // Driver/BAR/timeout failures fail closed even if statusByte == 0x02
        assert(evaluateSmbus20Status(false, true, false, 0x02u) == SmbusProbeOutcome::BusError);
        assert(evaluateSmbus20Status(true, false, false, 0x02u) == SmbusProbeOutcome::BusError);
        assert(evaluateSmbus20Status(true, true, true, 0x02u) == SmbusProbeOutcome::BusError);

        // Explicit bus error bits & floating 0xff
        assert(evaluateSmbus20Status(true, true, false, 0x08u) == SmbusProbeOutcome::BusError);
        assert(evaluateSmbus20Status(true, true, false, 0x10u) == SmbusProbeOutcome::BusError);
        assert(evaluateSmbus20Status(true, true, false, 0x0au) == SmbusProbeOutcome::BusError);
        assert(evaluateSmbus20Status(true, true, false, 0xffu) == SmbusProbeOutcome::BusError);

        // Clean DEV_ERR NACK -> Miss; clean INTR -> Hit
        assert(evaluateSmbus20Status(true, true, false, 0x04u) == SmbusProbeOutcome::Miss);
        assert(evaluateSmbus20Status(true, true, false, 0x06u) == SmbusProbeOutcome::Miss);
        assert(evaluateSmbus20Status(true, true, false, 0x02u) == SmbusProbeOutcome::Hit);
        assert(evaluateSmbus20Status(true, true, false, 0x03u) == SmbusProbeOutcome::BusError);
        assertionsChecked += 15;
    }

    ++scenarioGroups;
}

void testRawVrmPlansAndScaling() {
    // 1. Strix Halo 7-rail plan + exact fractional scaling + read-only write-reject
    {
        auto c = baseCapture(MenuEdition::LinuxElfR8, 0x1022, "Pro WS STRIX HALO");
        c.vrmCode = 0x18;
        c.linuxStrixHalo = true;
        const RawVrmPlan plan = resolveRawVrmPlan(c);
        assert(plan.boundary == MenuBoundary::WindowsShown);
        assert(plan.widgetClass == "vrmread_free");
        assert(!plan.editable);
        assert(plan.usesThread2);
        assert(plan.columnCount == 7u);
        assert(plan.rails.size() == 7u);
        // Controllers {0xb09 x3, 0xb55 x4}
        for (std::size_t i = 0; i < 3u; ++i) {
            assert(plan.rails[i].controllerId == 0xb09u);
            assert(plan.rails[i].driverName == "vrm2825");
            assert(plan.rails[i].loopIndex == i);
        }
        for (std::size_t i = 3u; i < 7u; ++i) {
            assert(plan.rails[i].controllerId == 0xb55u);
            assert(plan.rails[i].address == 0x48u);
            assert(plan.rails[i].driverName == "vrm2901@0x48");
            assert(plan.rails[i].loopIndex == (i - 3u));
        }
        // Apply fractional scaling to raw rows: [VOut, IOut, POut, Temp, VIn, IIn, Pin]
        const std::array<double, 7> rawRow = {{1000.0, 80.0, 120.0, 55.0, 12000.0, 10.0, 125.0}};
        std::vector<std::array<double, 7>> rawRows(7u, rawRow);
        std::vector<std::array<double, 7>> scaled;
        assert(applyRawVrmScaling(plan, rawRows, scaled) == 0);
        // Row 0 (VCore): 1.0x all
        assert(nearEqual(scaled[0][0], 1000.0) && nearEqual(scaled[0][1], 80.0) && nearEqual(scaled[0][2], 120.0));
        // Row 1 (VCCD): IOut * 0.25, POut * 0.25
        assert(nearEqual(scaled[1][0], 1000.0) && nearEqual(scaled[1][1], 20.0) && nearEqual(scaled[1][2], 30.0));
        // Row 2 (VSOC): IOut * 0.125, POut * 0.125
        assert(nearEqual(scaled[2][0], 1000.0) && nearEqual(scaled[2][1], 10.0) && nearEqual(scaled[2][2], 15.0));
        // Rows 3..6 (VDDIO A/B, MEMVDD A/B): VOut * 0.5
        for (std::size_t i = 3u; i < 7u; ++i) {
            assert(nearEqual(scaled[i][0], 500.0) && nearEqual(scaled[i][1], 80.0) && nearEqual(scaled[i][4], 12000.0));
        }
        // Negative scaling checks: wrong row count & NaN rejected
        rawRows.pop_back();
        assert(applyRawVrmScaling(plan, rawRows, scaled) == -EINVAL);
        rawRows.push_back(rawRow);
        rawRows[0][0] = std::numeric_limits<double>::quiet_NaN();
        assert(applyRawVrmScaling(plan, rawRows, scaled) == -EINVAL);

        // Read-only write-reject
        assert(rejectRawVrmWrite(plan, {}) == 0);
        const std::map<std::string, std::string> writeAttempt = {{"VCore", "1250"}};
        assert(rejectRawVrmWrite(plan, writeAttempt) == -EINVAL);

        // Missing linux_strix_halo on vrmCode=0x18 fails closed!
        c.linuxStrixHalo = {};
        const RawVrmPlan missing = resolveRawVrmPlan(c);
        assert(missing.boundary == MenuBoundary::MissingObservation && missing.detail == "linux_strix_halo");
        assertionsChecked += 14;
    }

    // 2. NVL Raw VRM paths: VZEDC normalized {0xe74x3}, 0x20 Hit {0xe75x3}, BusError -> BusFault,
    //    Miss+0x17 {0xe76x3}, Miss+0x16 {0xb56x3}, EC-SMB 0x48/0x4c/default + Old Linux divergence
    {
        auto c = baseCapture(MenuEdition::LinuxElfR8, 0x8086, "ROG MAXIMUS Z990 VZEDC");
        c.nvl = true;
        const RawVrmPlan vzedc = resolveRawVrmPlan(c);
        assert(vzedc.boundary == MenuBoundary::WindowsShown && vzedc.rails.size() == 3u);
        assert(vzedc.rails[0].controllerId == 0xe74u && vzedc.rails[2].controllerId == 0xe74u);

        c.baseboard.value.product = "ROG MAXIMUS Z990 APEX";
        c.nvlSmbusProbe20 = SmbusProbeOutcome::Hit;
        const RawVrmPlan hit = resolveRawVrmPlan(c);
        assert(hit.boundary == MenuBoundary::WindowsShown && hit.vrm3701Mode == 3 && hit.rails.size() == 3u);
        assert(hit.rails[0].controllerId == 0xe75u && hit.rails[0].driverName == "vrm3701(3)");

        c.nvlSmbusProbe20 = SmbusProbeOutcome::BusError;
        const RawVrmPlan fault = resolveRawVrmPlan(c);
        assert(fault.boundary == MenuBoundary::BusFault && fault.rails.empty());

        c.nvlSmbusProbe20 = SmbusProbeOutcome::Miss;
        c.vrmCode = 0x17;
        const RawVrmPlan m0 = resolveRawVrmPlan(c);
        assert(m0.boundary == MenuBoundary::WindowsShown && m0.vrm3701Mode == 0 && m0.rails.size() == 3u);
        assert(m0.rails[0].controllerId == 0xe76u && m0.rails[0].driverName == "vrm3701(0)");

        // Edition distinction: Old Linux ELF does NOT have vrm3701(0) on vrmCode=0x17!
        auto oldNvl = baseCapture(MenuEdition::LinuxElf, 0x8086, "ROG MAXIMUS Z990 APEX");
        oldNvl.nvl = true; oldNvl.vrmCode = 0x17; oldNvl.ecsmb48 = false; oldNvl.ecsmb4c = false;
        const RawVrmPlan oldPlan = resolveRawVrmPlan(oldNvl);
        assert(oldPlan.boundary == MenuBoundary::WindowsShown && oldPlan.vrm3701Mode == -1);
        assert(oldPlan.rails.size() == 4u && oldPlan.rails[0].controllerId == 0x54cu && oldPlan.rails[3].controllerId == 0xb7du);

        c.vrmCode = 0x16;
        const RawVrmPlan v16 = resolveRawVrmPlan(c);
        assert(v16.rails.size() == 3u && v16.rails[0].controllerId == 0xb56u);

        c.vrmCode = 0x15; c.ecsmb48 = false; c.ecsmb4c = {};
        const RawVrmPlan missingEcsmb4c = resolveRawVrmPlan(c);
        assert(missingEcsmb4c.boundary == MenuBoundary::MissingObservation &&
               missingEcsmb4c.detail == "ecsmb_4c" &&
               missingEcsmb4c.widgetClass.empty() && !missingEcsmb4c.usesThread2 &&
               missingEcsmb4c.rails.empty());

        c.ecsmb48 = true;
        assert(resolveRawVrmPlan(c).rails.size() == 7u && resolveRawVrmPlan(c).rails[3].controllerId == 0xb55u);
        c.ecsmb48 = false; c.ecsmb4c = true;
        assert(resolveRawVrmPlan(c).rails.size() == 7u && resolveRawVrmPlan(c).rails[3].controllerId == 0x54du);
        c.ecsmb4c = false;
        assert(resolveRawVrmPlan(c).rails.size() == 4u && resolveRawVrmPlan(c).rails[3].controllerId == 0xb7du);
        assertionsChecked += 12;
    }

    // 3. GNR-SP (0x14 + 0xb4 vs default), ARL (0x13), AYW OC, W790, TR5, X870E, checkvrm==0 abort
    {
        auto gnr = baseCapture(MenuEdition::LinuxElfR8, 0x8086, "Pro WS W890E-SAGE SE");
        gnr.gnr = true; gnr.vrmCode = 0x14; gnr.ecsmbB4 = true;
        const RawVrmPlan gnrB4 = resolveRawVrmPlan(gnr);
        assert(gnrB4.rails.size() == 6u && gnrB4.rails[1].address == 0xb0u && gnrB4.rails[3].address == 0xb4u);
        assert(nearEqual(gnrB4.rails[1].scale[0], 0.5) && nearEqual(gnrB4.rails[1].scale[4], 2.0));
        gnr.ecsmbB4 = false;
        const RawVrmPlan gnrDef = resolveRawVrmPlan(gnr);
        assert(gnrDef.rails[1].address == 0xa4u && nearEqual(gnrDef.rails[1].scale[0], 1.0)); // No global ratio leak!

        auto arl = baseCapture(MenuEdition::LinuxElfR8, 0x8086, "ROG MAXIMUS Z890 APEX");
        arl.vrmCode = 0x13;
        const RawVrmPlan arlPlan = resolveRawVrmPlan(arl);
        assert(arlPlan.rails.size() == 4u && arlPlan.rails[0].controllerId == 0x78au);
        assert(nearEqual(arlPlan.rails[0].scale[0], 0.5) && nearEqual(arlPlan.rails[1].scale[4], 2.0));

        auto aywCap = baseCapture(MenuEdition::LinuxElfR8, 0x1022, "ROG B850 AYW OC");
        aywCap.vrmCode = 0; // AYW precedes checkvrm()==0!
        const RawVrmPlan aywPlan = resolveRawVrmPlan(aywCap);
        assert(aywPlan.boundary == MenuBoundary::WindowsShown && aywPlan.rails.size() == 2u &&
               aywPlan.rails[0].controllerId == 0x904u);

        auto unsupported = baseCapture(MenuEdition::LinuxElfR8, 0x1022, "ProArt X870E-CREATOR WIFI");
        unsupported.vrmCode = 0;
        const RawVrmPlan badVrm = resolveRawVrmPlan(unsupported);
        assert(badVrm.boundary == MenuBoundary::Unsupported && badVrm.detail == "VRM not supported!");

        auto w790 = baseCapture(MenuEdition::LinuxElfR8, 0x8086, "Pro WS W790E-SAGE SE");
        w790.vrmCode = 0x10; w790.ecsmbBe = true; w790.ecsmbBc = true;
        const RawVrmPlan w790Plan = resolveRawVrmPlan(w790);
        assert(w790Plan.rails.size() == 5u && w790Plan.rails[4].controllerId == 0x51eu);

        auto tr5 = baseCapture(MenuEdition::LinuxElfR8, 0x1022, "Pro WS WRX90E-SAGE SE");
        tr5.linuxTr5Found = true; tr5.vrmCode = 0x14;
        const RawVrmPlan tr5Plan = resolveRawVrmPlan(tr5);
        assert(tr5Plan.widgetClass == "vrmread_free_ecram" && tr5Plan.columnCount == 4u && tr5Plan.rails.size() == 5u);

        auto x870 = baseCapture(MenuEdition::LinuxElfR8, 0x1022, "ProArt X870E-CREATOR WIFI");
        x870.vrmCode = 0x15;
        const RawVrmPlan x870Plan = resolveRawVrmPlan(x870);
        assert(x870Plan.widgetClass == "vrmread_free_ecram" && x870Plan.columnCount == 4u && x870Plan.rails.size() == 4u);
        assertionsChecked += 10;
    }

    ++scenarioGroups;
}

void testForceSensorSpec() {
    const ForceSensorSpec oldHit = resolveForceSensorSpec(MenuEdition::LinuxElf, "ROG MAXIMUS Z790 EDITION 20");
    assert(oldHit.startupVisible && oldHit.menuCaption == "Force Sensor" &&
           oldHit.widgetClass == "PressureChartWidget" && oldHit.windowTitle == "Mounting Pressure" &&
           oldHit.hasLedModeCombo && oldHit.sensorLabels.size() == 4u);

    const ForceSensorSpec oldMiss = resolveForceSensorSpec(MenuEdition::LinuxElf, "ROG MAXIMUS Z990 APEX");
    assert(!oldMiss.startupVisible);

    const ForceSensorSpec newApex = resolveForceSensorSpec(MenuEdition::LinuxElfR8, "ROG MAXIMUS Z990 APEX");
    assert(newApex.startupVisible && newApex.menuCaption == "Force Sensor" &&
           newApex.widgetClass == "NVLPressureChartWidget" && newApex.windowTitle == "Mount Compass" &&
           !newApex.hasLedModeCombo && newApex.sensorLabels.size() == 8u &&
           newApex.sensorLabels[0] == "Inner_NW" && newApex.sensorLabels[7] == "Outer_SE");

    const ForceSensorSpec newExt = resolveForceSensorSpec(MenuEdition::LinuxElfR8, "ROG MAXIMUS Z990 EXTREME");
    assert(newExt.startupVisible);

    assert(!resolveForceSensorSpec(MenuEdition::LinuxElfR8, "ROG STRIX Z990-E GAMING WIFI").startupVisible);
    assert(!resolveForceSensorSpec(MenuEdition::LinuxElfR8, "ROG MAXIMUS Z790 APEX").startupVisible);
    assert(!resolveForceSensorSpec(MenuEdition::LinuxElfR8, "ROG MAXIMUS Z790 EDITION 20").startupVisible);

    const ForceSensorSpec pe = resolveForceSensorSpec(MenuEdition::WindowsPe, "ROG MAXIMUS Z990 APEX");
    assert(pe.menuCaption == "Mount Compass" && pe.widgetClass == "unobserved");
    assertionsChecked += 8;
    ++scenarioGroups;
}

void testDisableEnableAndNpuApply() {
    // 1. Mutation-verified bug fix for disable_enable_device (0x4d3960 esi clobber):
    //    Place decoy 0x8086:0x8086 BEFORE real Intel NPU 0x8086:0xd71d!
    {
        ScriptedSysfs sysfs;
        sysfs.devices_.emplace_back("0000:00:01.0", "0x8086\n", "0x8086\n", true, true, true); // decoy!
        sysfs.devices_.emplace_back("0000:00:02.0", "0x8086\n", "0xd71d\n", true, true, false); // unreadable -> skipped!
        sysfs.devices_.emplace_back("0000:00:0b.0", "0x8086\n", "0xd71d\n", true, true, true);  // real NPU!

        const PciDeviceToggleResult dis = disableEnablePciDevice(sysfs, 0x8086u, 0xd71du, false);
        assert(dis.error == 0 && dis.matched && dis.wasBound);
        assert(dis.expectedVendor == "0x8086" && dis.expectedDevice == "0xd71d");
        assert(dis.matchedBdf == "0000:00:0b.0"); // Did NOT match decoy 0x8086:0x8086 or unreadable 00:02.0!
        assert(dis.writes.size() == 1u &&
               dis.writes[0].path == "/sys/bus/pci/devices/0000:00:0b.0/driver/unbind" &&
               dis.writes[0].value == "0000:00:0b.0");

        const PciDeviceToggleResult en = disableEnablePciDevice(sysfs, 0x8086u, 0xd71du, true);
        assert(en.error == 0 && en.matched && en.writes.size() == 2u);
        assert(en.writes[0].path == "/sys/bus/pci/devices/0000:00:0b.0/enable" && en.writes[0].value == "1");
        assert(en.writes[1].path == "/sys/bus/pci/drivers_probe" && en.writes[1].value == "0000:00:0b.0");

        // Unbound device -> succeeds with notice and 0 sysfs writes
        sysfs.devices_.clear();
        sysfs.devices_.emplace_back("0000:00:0b.0", "0x8086", "0xd71d", false, true, true);
        const PciDeviceToggleResult unbound = disableEnablePciDevice(sysfs, 0x8086u, 0xd71du, false);
        assert(unbound.error == 0 && unbound.matched && !unbound.wasBound && unbound.writes.empty());

        // Missing device -> -ENOENT
        sysfs.devices_.clear();
        sysfs.devices_.emplace_back("0000:00:01.0", "0x8086", "0x8086", true, true, true);
        const PciDeviceToggleResult missing = disableEnablePciDevice(sysfs, 0x8086u, 0xd71du, false);
        assert(missing.error == -ENOENT && !missing.matched);
        assertionsChecked += 8;
    }

    // 2. Full happy path + Domain 8 (0x80000811) fix + bounded GET/SET polling
    {
        ScriptedSysfs sysfs;
        sysfs.devices_.emplace_back("0000:00:0b.0", "0x8086", "0xd71d", true, true, true);
        ScriptedNpuBus bus;
        bus.getReplies_ = {
            (std::uint64_t(0x80000000u) << 32u) | 0x0u, // busy
            (std::uint64_t(0x80000000u) << 32u) | 0x0u, // busy
            (std::uint64_t(0x00000000u) << 32u) | 0x00014510u
        };
        bus.setReplies_ = {
            (std::uint64_t(0x80000000u) << 32u) | 0x0u, // busy
            (std::uint64_t(0x00000000u) << 32u) | 0x00014518u
        };
        NpuApplyConfig cfg;
        cfg.applyConfirmed = true;
        const NpuApplyResult res = executeNpuRatioApply("24", bus, sysfs, cfg);
        assert(res.error == 0 && res.rollbackError == 0 && res.applied);
        assert(res.unbindPerformed && res.msrGetDone && res.msrSetDone && res.rebindAttempted && res.rebindSucceeded);
        assert(res.requestedRatio == 24u);
        assert(res.getReadbackLow == 0x00014510u && res.setPayloadLow == 0x00014518u);
        assert(res.setMailboxCmdHigh == 0x80000811u);
        assert(res.getPolls == 3u && res.setPolls == 2u);
        assert(res.feedbackTitle == "Write" && res.feedbackMessage == "Applied!");
        assert(bus.writes_.size() == 2u);
        assert(bus.writes_[0].val == (std::uint64_t(0x80000810u) << 32u));
        assert(bus.writes_[1].val == ((std::uint64_t(0x80000811u) << 32u) | 0x00014518u)); // Domain 8, NEVER 0x80000111!
        assert(sysfs.log_.size() == 3u); // unbind + enable + drivers_probe
        assertionsChecked += 9;
    }

    // 3. Default 0x26600 upper-bit template when (GET readback & 0xffffff00) == 0
    {
        ScriptedSysfs sysfs;
        sysfs.devices_.emplace_back("0000:00:0b.0", "0x8086", "0xd71d", true, true, true);
        ScriptedNpuBus bus;
        bus.getReplies_ = {std::uint64_t(0x00000012u)}; // upper bits 31:8 == 0!
        bus.setReplies_ = {std::uint64_t(0x00026618u)};
        NpuApplyConfig cfg;
        cfg.applyConfirmed = true;
        const NpuApplyResult res = executeNpuRatioApply("24", bus, sysfs, cfg);
        assert(res.error == 0 && res.applied);
        assert(res.setPayloadLow == 0x00026618u);
        assert(bus.writes_[1].val == ((std::uint64_t(0x80000811u) << 32u) | 0x00026618u));
        assertionsChecked += 3;
    }

    // 4. Input validation, confirmation gate & sysfs write error propagation (ZERO MSR writes!)
    {
        ScriptedSysfs sysfs;
        sysfs.devices_.emplace_back("0000:00:0b.0", "0x8086", "0xd71d", true, true, true);
        ScriptedNpuBus bus;
        NpuApplyConfig cfg;
        cfg.applyConfirmed = true;

        // Empty text
        const NpuApplyResult empty = executeNpuRatioApply("   ", bus, sysfs, cfg);
        assert(empty.error == -EINVAL && !empty.applied && empty.feedbackMessage == "Nothing to Write!" &&
               bus.writes_.empty() && sysfs.log_.empty());

        // Invalid / overflow ratio text
        for (const char *bad : {"abc", "-1", "256", "12x"}) {
            const NpuApplyResult inv = executeNpuRatioApply(bad, bus, sysfs, cfg);
            assert(inv.error == -EINVAL && !inv.applied && bus.writes_.empty() && sysfs.log_.empty());
        }

        // Unconfirmed apply -> -EPERM, zero writes
        cfg.applyConfirmed = false;
        const NpuApplyResult unconf = executeNpuRatioApply("24", bus, sysfs, cfg);
        assert(unconf.error == -EPERM && !unconf.applied && bus.writes_.empty() && sysfs.log_.empty());

        // Unbind write_sysfs fails with -EACCES -> propagates -EACCES, zero MSR writes, NEVER "Applied!"
        cfg.applyConfirmed = true;
        sysfs.failPath_ = "/sys/bus/pci/devices/0000:00:0b.0/driver/unbind";
        sysfs.failErr_ = -EACCES;
        const NpuApplyResult eacces = executeNpuRatioApply("24", bus, sysfs, cfg);
        assert(eacces.error == -EACCES && !eacces.applied && eacces.feedbackTitle == "Error" &&
               eacces.feedbackMessage != "Applied!" && bus.writes_.empty());
        assertionsChecked += 7;
    }

    // 5. Bounded GET/SET timeout + rollback rebind + non-masked rollback error + final rebind failure
    {
        // GET infinite-busy bounded to maxGetBusyPolls -> -ETIMEDOUT + automatic rollback rebind!
        ScriptedSysfs sysfs;
        sysfs.devices_.emplace_back("0000:00:0b.0", "0x8086", "0xd71d", true, true, true);
        ScriptedNpuBus bus;
        bus.getReplies_ = {std::uint64_t(0x80000000u) << 32u}; // permanently busy
        NpuApplyConfig cfg;
        cfg.applyConfirmed = true;
        cfg.maxGetBusyPolls = 5u;
        const NpuApplyResult getTimeout = executeNpuRatioApply("24", bus, sysfs, cfg);
        assert(getTimeout.error == -ETIMEDOUT && getTimeout.rollbackError == 0 && !getTimeout.applied);
        assert(getTimeout.getPolls == 5u && !getTimeout.msrGetDone && !getTimeout.msrSetDone);
        assert(getTimeout.rebindAttempted && getTimeout.rebindSucceeded);
        assert(bus.writes_.size() == 1u); // Never attempted SET!
        assert(sysfs.log_.size() == 3u);  // unbind + rollback enable + rollback drivers_probe

        // SET timeout + rollback rebind failure -> BOTH error (-ETIMEDOUT) and rollbackError (-EACCES) reported!
        ScriptedSysfs sysfs2;
        sysfs2.devices_.emplace_back("0000:00:0b.0", "0x8086", "0xd71d", true, true, true);
        sysfs2.failPath_ = "/sys/bus/pci/drivers_probe";
        sysfs2.failErr_ = -EACCES;
        ScriptedNpuBus bus2;
        bus2.getReplies_ = {std::uint64_t(0x00014510u)};
        bus2.setReplies_ = {std::uint64_t(0x80000000u) << 32u}; // permanently busy
        cfg.maxSetBusyPolls = 4u;
        const NpuApplyResult setTimeout = executeNpuRatioApply("24", bus2, sysfs2, cfg);
        assert(setTimeout.error == -ETIMEDOUT && setTimeout.rollbackError == -EACCES && !setTimeout.applied);
        assert(setTimeout.setPolls == 4u && setTimeout.rebindAttempted && !setTimeout.rebindSucceeded);

        // SET non-zero mailbox completion code -> -EIO + rollback rebind
        ScriptedSysfs sysfs3;
        sysfs3.devices_.emplace_back("0000:00:0b.0", "0x8086", "0xd71d", true, true, true);
        ScriptedNpuBus bus3;
        bus3.getReplies_ = {std::uint64_t(0x00014510u)};
        bus3.setReplies_ = {(std::uint64_t(0x00000003u) << 32u) | 0x0u}; // completion code 3 (OC locked/invalid)
        const NpuApplyResult setCodeErr = executeNpuRatioApply("24", bus3, sysfs3, cfg);
        assert(setCodeErr.error == -EIO && setCodeErr.setCompletionCode == 3u &&
               !setCodeErr.applied && setCodeErr.rebindSucceeded);

        // MSR succeeds, final PCI rebind fails -> MUST NOT claim "Applied!"
        ScriptedSysfs sysfs4;
        sysfs4.devices_.emplace_back("0000:00:0b.0", "0x8086", "0xd71d", true, true, true);
        sysfs4.failPath_ = "/sys/bus/pci/drivers_probe";
        sysfs4.failErr_ = -EIO;
        ScriptedNpuBus bus4;
        bus4.getReplies_ = {std::uint64_t(0x00014510u)};
        bus4.setReplies_ = {std::uint64_t(0x00014518u)};
        const NpuApplyResult rebindFail = executeNpuRatioApply("24", bus4, sysfs4, cfg);
        assert(rebindFail.error == -EIO && rebindFail.msrSetDone &&
               !rebindFail.rebindSucceeded && !rebindFail.applied &&
               rebindFail.feedbackTitle == "Error" && rebindFail.feedbackMessage != "Applied!");
        assertionsChecked += 12;
    }

    ++scenarioGroups;
}

void testRegistryOfflineDispatch() {
    // Verify exact board_panel.cpp RegistryFn compatibility: PanelActionTable (*)()
    using RegistryFn = PanelActionTable (*)();
    const RegistryFn fn = r8RouteActions;
    const PanelActionTable table = fn();
    assert(table.entries != nullptr && table.count == 4u);

    const PanelAction *rawVrmAct = findPanelActionInTable(table, "global", "r8-raw-vrm-plan");
    const PanelAction *fsAct = findPanelActionInTable(table, "global", "r8-force-sensor");
    const PanelAction *npuAct = findPanelActionInTable(table, "global", "r8-npu-apply");
    const PanelAction *detAct = findPanelActionInTable(table, "global", "r8-platform-detect");
    assert(rawVrmAct && !rawVrmAct->editable);
    assert(fsAct && !fsAct->editable);
    assert(npuAct && npuAct->editable);
    assert(detAct && !detAct->editable);
    assert(!findPanelActionInTable(table, "global", "unknown-r8-action"));

    // 1. r8-raw-vrm-plan offline decode + scaled readback + read-only rejection
    {
        const Json in = capture_json::Parser(R"({
            "edition":"linux-r8",
            "dmi":{"manufacturer":"ASUSTeK COMPUTER INC.","product":"Pro WS STRIX HALO"},
            "probes":{"nvl":false,"vrm_code":24,"linux_strix_halo":true},
            "raw_rows":[
                [1000,80,120,50,12000,10,120],
                [1000,80,120,50,12000,10,120],
                [1000,80,120,50,12000,10,120],
                [1200,10,12,40,12000,1,12],
                [1200,10,12,40,12000,1,12],
                [1100,10,11,40,12000,1,12],
                [1100,10,11,40,12000,1,12]
            ]
        })").parse();
        BoardPanelResult r;
        r.board = "global"; r.action = "r8-raw-vrm-plan"; r.pciVendor = 0x1022;
        rawVrmAct->decode(in, r, nullptr);
        expectField(r, "editable", "false");
        expectField(r, "rail_count", "7");
        expectField(r, "rail_2_label", "VCCD");
        expectField(r, "rail_2_scaled", "1000, 20, 30, 50, 12000, 10, 120");
        expectField(r, "rail_3_label", "VSOC");
        expectField(r, "rail_3_scaled", "1000, 10, 15, 50, 12000, 10, 120");
        expectField(r, "rail_4_scaled", "600, 10, 12, 40, 12000, 1, 12");

        // Write-reject on non-empty overrides
        const std::map<std::string, std::string> edit = {{"VCore", "1250"}};
        bool rejected = false;
        try { rawVrmAct->decode(in, r, &edit); } catch (const std::invalid_argument &) { rejected = true; }
        assert(rejected);
        ++assertionsChecked;

        // Clean fail-closed panel & widget_class on missing ecsmb_4c
        const Json miss4c = capture_json::Parser(R"({
            "edition":"linux-r8",
            "dmi":{"manufacturer":"ASUSTeK COMPUTER INC.","product":"ROG MAXIMUS Z990 APEX"},
            "probes":{"nvl":true,"nvl_smbus_probe_20":"miss","vrm_code":21,"ecsmb_48":false}
        })").parse();
        BoardPanelResult rMiss;
        rMiss.board = "global"; rMiss.action = "r8-raw-vrm-plan"; rMiss.pciVendor = 0x8086;
        rawVrmAct->decode(miss4c, rMiss, nullptr);
        assert(rMiss.panel == "Raw VRM");
        expectField(rMiss, "slot_boundary", "missing observation");
        expectField(rMiss, "slot_detail", "ecsmb_4c");
        expectField(rMiss, "widget_class", "none");

        // Orphan raw_vrm_smbus_addr without raw_vrm_smbus_probe MUST be rejected (schema parity with r7_global_route)
        const Json orphanAddr = capture_json::Parser(R"({
            "edition":"linux-r8",
            "dmi":{"manufacturer":"ASUSTeK COMPUTER INC.","product":"ROG MAXIMUS Z990 APEX"},
            "probes":{"nvl":true,"raw_vrm_smbus_addr":32}
        })").parse();
        bool orphanRejected = false;
        BoardPanelResult rOrphan;
        rOrphan.board = "global"; rOrphan.action = "r8-raw-vrm-plan"; rOrphan.pciVendor = 0x8086;
        try { rawVrmAct->decode(orphanAddr, rOrphan, nullptr); } catch (const std::invalid_argument &) { orphanRejected = true; }
        assert(orphanRejected);
        assertionsChecked += 2;
    }

    // 2. r8-force-sensor offline decode
    {
        const Json in = capture_json::Parser(R"({"edition":"linux-r8","dmi_product":"ROG MAXIMUS Z990 APEX"})").parse();
        BoardPanelResult r;
        r.board = "global"; r.action = "r8-force-sensor"; r.pciVendor = 0x8086;
        fsAct->decode(in, r, nullptr);
        expectField(r, "startup_visible", "true");
        expectField(r, "widget_class", "NVLPressureChartWidget");
        expectField(r, "window_title", "Mount Compass");
        expectField(r, "has_led_mode_combo", "false");
        expectField(r, "sensor_count", "8");
    }

    // 3. r8-npu-apply offline decode + editable override roundtrip
    {
        const Json in = capture_json::Parser(R"({
            "npu_ratio":"20",
            "apply_confirmed":false,
            "pci_devices":[
                {"bdf":"0000:00:01.0","vendor":"0x8086","device":"0x8086","bound":true,"has_enable":true,"readable":true},
                {"bdf":"0000:00:0b.0","vendor":"0x8086","device":"0xd71d","bound":true,"has_enable":true,"readable":true}
            ],
            "msr_get_replies":[{"hi":"0x00000000","lo":"0x00000010"}],
            "msr_set_replies":[{"hi":"0x00000000","lo":"0x0002661c"}]
        })").parse();
        BoardPanelResult r;
        r.board = "global"; r.action = "r8-npu-apply"; r.pciVendor = 0x8086;
        npuAct->decode(in, r, nullptr);
        expectField(r, "applied", "false"); // unconfirmed!

        BoardPanelResult r2;
        r2.board = "global"; r2.action = "r8-npu-apply"; r2.pciVendor = 0x8086;
        const std::map<std::string, std::string> edits = {{"npu_ratio", "28"}, {"apply_confirmed", "true"}};
        npuAct->decode(in, r2, &edits);
        expectField(r2, "applied", "true");
        expectField(r2, "set_mailbox_cmd_high", "0x80000811");
        expectField(r2, "set_payload_low", "0x0002661c"); // 0x26600 template | 28 (0x1c)!
        expectField(r2, "feedback_message", "Applied!");
        expectField(r2, "sysfs_write_count", "3");
    }

    // 4. r8-platform-detect offline decode
    {
        const Json in = capture_json::Parser(R"({
            "host_bridge_vendor":32902,
            "host_bridge_device":2464,
            "pci_devices":[],
            "dmi_product":"ROG MAXIMUS Z990 APEX",
            "nvl_addr_40":true,
            "nvl_reg_99":21076,
            "smbus20_driver_ok":true,
            "smbus20_bar_valid":true,
            "smbus20_timed_out":false,
            "smbus20_status":0
        })").parse();
        BoardPanelResult r;
        r.board = "global"; r.action = "r8-platform-detect"; r.pciVendor = 0x8086;
        detAct->decode(in, r, nullptr);
        expectField(r, "gnr_sp_r8", "true");      // 2464 == 0x09a0
        expectField(r, "gnr_sp_legacy", "false");
        expectField(r, "checkvrm_r8", "23");      // 21076 == 0x5254 -> 0x17 (23)
        expectField(r, "smbus20_safe_outcome", "bus_error");
        expectField(r, "smbus20_legacy_quirk", "true");
    }

    ++scenarioGroups;
}

} // namespace

int main() {
    testPlatformDetectors();
    testRawVrmPlansAndScaling();
    testForceSensorSpec();
    testDisableEnableAndNpuApply();
    testRegistryOfflineDispatch();
    std::cout << "r8_route_actions core: " << scenarioGroups << " scenario groups, "
              << assertionsChecked << " assertions passed\n";
    return 0;
}
