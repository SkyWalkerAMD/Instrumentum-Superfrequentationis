// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s05_octvb_vf.h"
#include "board_panel.h"
#include "bounded_json.h"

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
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;

namespace {

bool approxEq(double a, double b, double eps = 1e-6) {
    return std::fabs(a - b) <= eps;
}

const BoardPanelField *findField(const BoardPanelResult &res, const std::string &control) {
    for (std::size_t i = 0; i < res.fields.size(); ++i) {
        if (res.fields[i].control == control) return &res.fields[i];
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Deterministic Virtual Clock & Scripted Intel MSR/MMIO/PCI Mock Bus
// ---------------------------------------------------------------------------
class MockClock final : public R8Clock {
public:
    std::uint64_t now = 0;
    std::size_t delayCalls = 0;
    std::uint64_t totalDelayUs = 0;
    std::size_t cancelAtDelayCall = 0; // 1-based; 0 = disabled
    std::atomic<bool> *cancelFlagOnTrigger = nullptr;
    int forceDelayError = 0;

    std::uint64_t nowUs() const override { return now; }
    int delayUs(std::uint32_t us) override {
        ++delayCalls;
        totalDelayUs += us;
        now += us;
        if (cancelAtDelayCall > 0 && delayCalls == cancelAtDelayCall) {
            if (cancelFlagOnTrigger) cancelFlagOnTrigger->store(true);
            return -ECANCELED;
        }
        return forceDelayError;
    }
};

struct OcmbWriteLog {
    unsigned cpu;
    std::uint32_t cmdHi;
    std::uint32_t dataLo;
};

VfPointEntry makeVfPoint(int idx, int ratio, int offMv, std::uint32_t rawLo) {
    VfPointEntry e;
    e.pointIndex = idx;
    e.ratio = ratio;
    e.offsetMv = offMv;
    e.rawLo32 = rawLo;
    return e;
}

VfCurveSample makeCurveSample(int coreIdx, int ratio, int freqMhz, int voltMv) {
    VfCurveSample s;
    s.coreIndex = coreIdx;
    s.ratio = ratio;
    s.freqMhz = freqMhz;
    s.voltMv = voltMv;
    return s;
}

class MockS05Bus final : public R8LowLevelBus {
public:
    MockClock clk;
    int forceCheckpointError = 0;

    // Configurable OC Mailbox (MSR 0x150) behavior
    unsigned busyPollsBeforeClear = 0;
    unsigned pendingBusyPolls = 0;
    std::uint32_t lastOcmbCmdHi = 0;
    std::uint32_t lastOcmbDataLo = 0;
    std::uint8_t lastOcmbStatus = 0;
    bool octvbSupported = true;
    bool mockIsArl = false;
    std::uint32_t ocmbMisc18 = 0;
    std::uint32_t ocmbPerCore14 = 0;
    std::uint32_t ocmbBclkKhz = 100250u;
    std::size_t msr150ReadCount = 0;
    std::vector<OcmbWriteLog> ocmbWrites;
    std::map<std::pair<unsigned, std::uint32_t>, std::uint32_t> perCoreRatioLimits;
    std::uint32_t ocmbCache210 = 0x00123428u;
    bool enableCache210 = false;
    std::vector<std::uint64_t> pll196Sequence;
    std::size_t pll196SeqIdx = 0u;
    std::map<unsigned, std::vector<std::uint64_t>> msr199WritesByCpu;
    std::vector<std::uint64_t> ring621PollSeq;
    std::size_t ring621PollIdx = 0u;

    // Stateful simulated tables
    // Legacy/ADL OCTVB: key = (core << 8) | idx -> dataLo
    std::map<std::uint32_t, std::uint32_t> legacyOctvb;
    // ARL OCTVB: key = (isTrl << 24) | (isTempB << 16) | id -> (bins << 8) | temp
    std::map<std::uint32_t, std::uint32_t> arlOctvb;
    // NVL TRL OCTVB: key = (cu << 16) | (isTempB << 8) | idx -> (bins << 8) | temp
    std::map<std::uint32_t, std::uint32_t> nvlTrlOctvb;
    // NVL PerCore OCTVB: key = (isTempB << 16) | cid -> (bins << 8) | temp
    std::map<std::uint32_t, std::uint32_t> nvlPcOctvb;

    // Legacy/ARL VF points: key = (cpu << 16) | (dom << 8) | pt -> lo32
    std::map<std::uint32_t, std::uint32_t> legacyVfPoints;
    // NVL VF points: key = (cid << 16) | (dom << 8) | pt -> lo32
    std::map<std::uint32_t, std::uint32_t> nvlVfPoints;

    // NVL OC Turbo Ratio Limits: key = (isEcore << 16) | (cu << 8) | slot -> (cnt << 8) | ratio
    std::map<std::uint32_t, std::uint32_t> nvlTurboLimits;
    std::size_t nvlTurboGetCount = 0;
    std::size_t nvlTurboSetCount = 0;
    std::size_t nvlTurboCommitBitSeen = 0;

    // PCode mailbox (0x607 -> 0x608)
    std::map<std::uint32_t, std::uint32_t> pcodeData;
    std::uint32_t lastPcodeCmd = 0;

    // Generic MSRs & MMIO & PCI
    std::map<std::pair<unsigned, std::uint32_t>, std::uint64_t> msrs;
    std::map<std::uint64_t, std::uint64_t> mmio;
    std::map<std::uint16_t, std::uint32_t> pciHost;

    // Optional CPUID leaf 0 & leaf 1 override (all-zero = unpopulated offline mock)
    CpuIdReply cpuidLeaf0;
    CpuIdReply cpuidLeaf1;
    std::uint32_t ocmbCaps01 = 0u;
    std::uint8_t ocmbCaps01Status = 0u;
    std::uint8_t legacyVfMissStatus = 1u;
    std::size_t cpuidCalls = 0u;
    std::size_t pciReadCount = 0u;
    std::size_t nonCpuidHwOps = 0u;

    void setCpuidLeaf1Eax(std::uint32_t eax) {
        cpuidLeaf1 = CpuIdReply{};
        cpuidLeaf1.words[0] = eax;
    }

    void setCpuidVendor(std::uint32_t ebx, std::uint32_t edx, std::uint32_t ecx) {
        cpuidLeaf0 = CpuIdReply{};
        cpuidLeaf0.words[0] = 0x00000010u;
        cpuidLeaf0.words[1] = ebx;
        cpuidLeaf0.words[2] = ecx;
        cpuidLeaf0.words[3] = edx;
    }

    void setAuthenticAmd() {
        setCpuidVendor(0x68747541u, 0x69746e65u, 0x444d4163u); // "AuthenticAMD"
    }

    void setGenuineIntel() {
        setCpuidVendor(0x756e6547u, 0x49656e69u, 0x6c65746eu); // "GenuineIntel"
    }

    // Optional scripted MSR 0x198 / 0x196 / 0x621 sequence indexed by write of 0x199 / 0x620
    std::map<int, std::uint64_t> perfStatusByRatio;
    std::map<int, std::uint64_t> pll196ByRatio;
    std::map<int, std::uint64_t> ring621ByRatio;
    int lastWrittenRatio = 0;
    int lastWrittenRingRatio = 0;

    int checkpoint() const override { return forceCheckpointError; }
    R8Clock &clock() override { return clk; }

    int ioRead(std::uint16_t, int, std::uint32_t &out) override { ++nonCpuidHwOps; out = 0; return 0; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { ++nonCpuidHwOps; return 0; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { ++nonCpuidHwOps; out = 0; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { ++nonCpuidHwOps; return 0; }

    int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
        ++nonCpuidHwOps;
        const auto it = mmio.find(phys);
        out = (it == mmio.end()) ? 0u : it->second;
        return 0;
    }
    int memWrite(std::uint64_t phys, int, std::uint64_t value) override {
        ++nonCpuidHwOps;
        mmio[phys] = value;
        return 0;
    }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t off, int, std::uint32_t &out) override {
        ++nonCpuidHwOps;
        ++pciReadCount;
        const auto it = pciHost.find(off);
        out = (it == pciHost.end()) ? 0u : it->second;
        return 0;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t off, int, std::uint32_t value) override {
        ++nonCpuidHwOps;
        pciHost[off] = value;
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        ++cpuidCalls;
        if (leaf == 0u) return cpuidLeaf0;
        if (leaf == 1u) return cpuidLeaf1;
        return CpuIdReply{};
    }

    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        ++nonCpuidHwOps;
        if (reg == 0x150u) {
            handleOcmbWrite(cpu,
                            static_cast<std::uint32_t>((value >> 32) & 0xffffffffu),
                            static_cast<std::uint32_t>(value & 0xffffffffu));
            return 0;
        }
        if (reg == 0x607u) {
            lastPcodeCmd = static_cast<std::uint32_t>(value & 0xffffffffu);
            return 0;
        }
        if (reg == 0x199u) {
            lastWrittenRatio = static_cast<int>((value >> 8) & 0xffu);
            msr199WritesByCpu[cpu].push_back(value);
        }
        if (reg == 0x620u) {
            lastWrittenRingRatio = static_cast<int>(value & 0x7fu);
        }
        msrs[{cpu, reg}] = value;
        return 0;
    }

    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        ++nonCpuidHwOps;
        if (reg == 0x150u) {
            ++msr150ReadCount;
            if (pendingBusyPolls > 0u) {
                --pendingBusyPolls;
                out = (static_cast<std::uint64_t>(0x80000000u) << 32) | lastOcmbDataLo;
                return 0;
            }
            out = (static_cast<std::uint64_t>(lastOcmbStatus) << 32) | lastOcmbDataLo;
            return 0;
        }
        if (reg == 0x608u) {
            const auto it = pcodeData.find(lastPcodeCmd);
            out = (it == pcodeData.end()) ? 0u : it->second;
            return 0;
        }
        if (reg == 0x198u && perfStatusByRatio.count(lastWrittenRatio) != 0u) {
            out = perfStatusByRatio[lastWrittenRatio];
            return 0;
        }
        if (reg == 0x196u) {
            if (pll196SeqIdx < pll196Sequence.size()) {
                out = pll196Sequence[pll196SeqIdx++];
                return 0;
            }
            if (pll196ByRatio.count(lastWrittenRatio) != 0u) {
                out = pll196ByRatio[lastWrittenRatio];
                return 0;
            }
        }
        if (reg == 0x621u) {
            if (ring621PollIdx < ring621PollSeq.size()) {
                out = ring621PollSeq[ring621PollIdx++];
                return 0;
            }
            if (ring621ByRatio.count(lastWrittenRingRatio) != 0u) {
                out = ring621ByRatio[lastWrittenRingRatio];
                return 0;
            }
        }
        auto it = msrs.find({cpu, reg});
        if (it == msrs.end() && cpu != 0u) it = msrs.find({0u, reg});
        out = (it == msrs.end()) ? 0u : it->second;
        return 0;
    }

private:
    void handleOcmbWrite(unsigned cpu, std::uint32_t cmdHi, std::uint32_t dataLo) {
        ocmbWrites.push_back(OcmbWriteLog{cpu, cmdHi, dataLo});
        lastOcmbCmdHi = cmdHi;
        lastOcmbDataLo = 0u;
        lastOcmbStatus = 0u;
        pendingBusyPolls = busyPollsBeforeClear;

        const std::uint8_t op = static_cast<std::uint8_t>(cmdHi & 0xffu);
        if (op == 0x01u) { // GET_OC_CAPABILITIES
            lastOcmbStatus = ocmbCaps01Status;
            lastOcmbDataLo = ocmbCaps01;
            return;
        }
        if (op == 0x05u) { // Rd_intel_bclk_ocmb
            lastOcmbDataLo = ocmbBclkKhz;
            return;
        }
        if (op == 0x14u) {
            lastOcmbDataLo = ocmbPerCore14;
            return;
        }
        if (op == 0x15u) {
            ocmbPerCore14 = dataLo;
            lastOcmbDataLo = dataLo;
            return;
        }
        if (op == 0x18u) {
            lastOcmbDataLo = ocmbMisc18;
            return;
        }
        if (op == 0x19u) {
            ocmbMisc18 = dataLo;
            lastOcmbDataLo = dataLo;
            return;
        }
        if (op == 0x2au) { // NVL Get_OcTurboRatioLimits (CU at bit 21: (cu<<8)<<13)
            ++nvlTurboGetCount;
            assert((cmdHi & 0x001fe000u) == 0u); // bits [20:13] including bit 13 MUST be clear
            const std::uint32_t isEcore = (cmdHi >> 26) & 1u;
            const std::uint32_t cu = (cmdHi >> 21) & 0x7u;
            const std::uint32_t slot = (cmdHi >> 8) & 0x1fu;
            const std::uint32_t key = (isEcore << 16) | (cu << 8) | slot;
            const auto it = nvlTurboLimits.find(key);
            lastOcmbDataLo = (it == nvlTurboLimits.end()) ? 0u : it->second;
            return;
        }
        if (op == 0x2bu) { // NVL Set_OcTurboRatioLimits (CU at bit 21: (cu<<8)<<13)
            ++nvlTurboSetCount;
            assert((cmdHi & 0x001fe000u) == 0u); // bits [20:13] including bit 13 MUST be clear
            if ((cmdHi & (1u << 28)) != 0u) ++nvlTurboCommitBitSeen;
            const std::uint32_t isEcore = (cmdHi >> 26) & 1u;
            const std::uint32_t cu = (cmdHi >> 21) & 0x7u;
            const std::uint32_t slot = (cmdHi >> 8) & 0x1fu;
            const std::uint32_t key = (isEcore << 16) | (cu << 8) | slot;
            nvlTurboLimits[key] = dataLo;
            lastOcmbDataLo = dataLo;
            return;
        }
        if (op == 0x1cu) { // Per-Core Ratio Limit GET
            const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
            const auto it = perCoreRatioLimits.find({cpu, cid});
            lastOcmbDataLo = (it == perCoreRatioLimits.end()) ? 0u : it->second;
            return;
        }
        if (op == 0x1du) { // Per-Core Ratio Limit SET
            const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
            perCoreRatioLimits[{cpu, cid}] = dataLo;
            lastOcmbDataLo = dataLo;
            return;
        }
        if (op == 0x24u) { // OCTVB Read (Legacy/ADL/ARL/NVL)
            if (mockIsArl && ((cmdHi & 0x00001100u) == 0x00000100u || (cmdHi & 0x00001100u) == 0x00001100u)) {
                const std::uint32_t isB = (cmdHi & 0x00001000u) ? 1u : 0u;
                const std::uint32_t id = (cmdHi >> 16) & 0xffu;
                const std::uint32_t key = (1u << 24) | (isB << 16) | id;
                const auto it = arlOctvb.find(key);
                if (it == arlOctvb.end()) { lastOcmbStatus = 1u; return; }
                lastOcmbDataLo = it->second;
                return;
            }
            if (cmdHi == 0x80000124u) { // octvb_support() probe
                lastOcmbStatus = octvbSupported ? 0u : 1u;
                return;
            }
            if ((cmdHi & 0x04000000u) != 0u) { // NVL TRL
                const std::uint32_t cu = (cmdHi & 0x00200000u) ? 1u : 0u;
                const std::uint32_t isB = (cmdHi & 0x10000000u) ? 1u : 0u;
                const std::uint32_t idx = (cmdHi >> 8) & 0x1fu;
                const std::uint32_t key = (cu << 16) | (isB << 8) | idx;
                const auto it = nvlTrlOctvb.find(key);
                if (it == nvlTrlOctvb.end()) { lastOcmbStatus = 1u; return; }
                lastOcmbDataLo = it->second;
                return;
            }
            if ((cmdHi & 0x10000000u) != 0u || nvlPcOctvb.count((cmdHi >> 13) & 0x1fffu) != 0u) {
                const std::uint32_t isB = (cmdHi & 0x10000000u) ? 1u : 0u;
                const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
                const std::uint32_t key = (isB << 16) | cid;
                const auto it = nvlPcOctvb.find(key);
                if (it != nvlPcOctvb.end()) {
                    lastOcmbDataLo = it->second;
                    return;
                }
            }
            if ((cmdHi & 0x00001100u) == 0x00000100u || (cmdHi & 0x00001100u) == 0x00001100u) {
                const std::uint32_t isB = (cmdHi & 0x00001000u) ? 1u : 0u;
                const std::uint32_t id = (cmdHi >> 16) & 0xffu;
                const std::uint32_t key = (1u << 24) | (isB << 16) | id;
                const auto it = arlOctvb.find(key);
                if (it != arlOctvb.end()) { lastOcmbDataLo = it->second; return; }
                if (!arlOctvb.empty()) { lastOcmbStatus = 1u; return; }
            }
            if ((cmdHi & 0x00001000u) != 0u || arlOctvb.count((cmdHi >> 16) & 0xffu) != 0u) {
                const std::uint32_t isB = (cmdHi & 0x00001000u) ? 1u : 0u;
                const std::uint32_t id = (cmdHi >> 16) & 0xffu;
                const std::uint32_t key = (isB << 16) | id;
                const auto it = arlOctvb.find(key);
                if (it != arlOctvb.end()) { lastOcmbDataLo = it->second; return; }
            }
            const std::uint32_t core = (cmdHi >> 16) & 0xffu;
            const std::uint32_t idx = (cmdHi >> 8) & 0xffu;
            const std::uint32_t key = (core << 8) | idx;
            const auto it = legacyOctvb.find(key);
            if (it == legacyOctvb.end()) { lastOcmbStatus = 1u; return; }
            lastOcmbDataLo = it->second;
            return;
        }
        if (op == 0x25u) { // OCTVB Write (Legacy/ADL/ARL/NVL)
            if (mockIsArl) {
                const std::uint32_t isTrl = (cmdHi & 0x00000100u) ? 1u : 0u;
                const std::uint32_t isB = (cmdHi & 0x00001000u) ? 1u : 0u;
                const std::uint32_t id = (cmdHi >> 16) & 0xffu;
                arlOctvb[(isTrl << 24) | (isB << 16) | id] = dataLo;
                return;
            }
            if ((cmdHi & 0x04000000u) != 0u) { // NVL TRL
                const std::uint32_t cu = (cmdHi & 0x00200000u) ? 1u : 0u;
                const std::uint32_t isB = (cmdHi & 0x10000000u) ? 1u : 0u;
                const std::uint32_t idx = (cmdHi >> 8) & 0x1fu;
                nvlTrlOctvb[(cu << 16) | (isB << 8) | idx] = dataLo;
                return;
            }
            if ((cmdHi & 0x10000000u) != 0u || ((cmdHi & 0x03ffe000u) != 0u && (cmdHi & 0x00001f00u) == 0u && !nvlPcOctvb.empty())) {
                const std::uint32_t isB = (cmdHi & 0x10000000u) ? 1u : 0u;
                const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
                nvlPcOctvb[(isB << 16) | cid] = dataLo;
                return;
            }
            if ((cmdHi & 0x00001000u) != 0u || ((cmdHi & 0x00000f00u) == 0x00000100u && ((cmdHi >> 16) & 0xffu) != 0u)) {
                const std::uint32_t isTrl = (cmdHi & 0x00000100u) ? 1u : 0u;
                const std::uint32_t isB = (cmdHi & 0x00001000u) ? 1u : 0u;
                const std::uint32_t id = (cmdHi >> 16) & 0xffu;
                arlOctvb[(isTrl << 24) | (isB << 16) | id] = dataLo;
                return;
            }
            const std::uint32_t core = (cmdHi >> 16) & 0xffu;
            const std::uint32_t idx = (cmdHi >> 8) & 0xffu;
            legacyOctvb[(core << 8) | idx] = dataLo;
            return;
        }
        if (op == 0x10u) { // Legacy/ARL VF Point Read (or Wr_Ratio_cache 0x80000210)
            if (cmdHi == 0x80000210u && enableCache210) {
                lastOcmbDataLo = ocmbCache210;
                return;
            }
            const std::uint32_t pt = (cmdHi >> 16) & 0xffu;
            const std::uint32_t dom = (cmdHi >> 8) & 0xffu;
            const std::uint32_t key = (cpu << 16) | (dom << 8) | pt;
            const auto it = legacyVfPoints.find(key);
            if (it == legacyVfPoints.end()) { lastOcmbStatus = legacyVfMissStatus; return; }
            lastOcmbDataLo = it->second;
            return;
        }
        if (op == 0x11u) { // Legacy/ARL VF Point Write (or Wr_Ratio_cache 0x80000211)
            if (cmdHi == 0x80000211u && enableCache210) {
                ocmbCache210 = dataLo;
                lastOcmbDataLo = dataLo;
                return;
            }
            const std::uint32_t pt = (cmdHi >> 16) & 0xffu;
            const std::uint32_t dom = (cmdHi >> 8) & 0xffu;
            const std::uint32_t key = (cpu << 16) | (dom << 8) | pt;
            legacyVfPoints[key] = dataLo;
            return;
        }
        if (op == 0x32u) { // NVL VF Point Read
            const std::uint32_t pt = (cmdHi >> 27) & 0xfu;
            const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
            const std::uint32_t dom = (cmdHi >> 8) & 0x1fu;
            const std::uint32_t key = (cid << 16) | (dom << 8) | pt;
            const auto it = nvlVfPoints.find(key);
            if (it == nvlVfPoints.end()) { lastOcmbStatus = 1u; return; }
            lastOcmbDataLo = it->second;
            return;
        }
        if (op == 0x33u) { // NVL VF Point Write
            const std::uint32_t pt = (cmdHi >> 27) & 0xfu;
            const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
            const std::uint32_t dom = (cmdHi >> 8) & 0x1fu;
            const std::uint32_t key = (cid << 16) | (dom << 8) | pt;
            nvlVfPoints[key] = dataLo;
            return;
        }
    }
};

// ---------------------------------------------------------------------------
// Test Group 1: All 19 Decode + 16 Round-Trip S11.0.10 VF Offset Vectors
// ---------------------------------------------------------------------------
void testVfCodecAll35Vectors() {
    // Direct elf_invertBits verification
    assert(s05ElfInvertBits(0) == -1);
    assert(s05ElfInvertBits(1) == 0);
    assert(s05ElfInvertBits(0x100) == 0xff);
    assert(s05ElfInvertBits(0x1ff) == 0);
    assert(s05ElfInvertBits(0x200) == 0x1ff);
    assert(s05ElfInvertBits(0x3ff) == 0);

    struct DecodeVec {
        std::uint32_t lo32;
        int safeMv;
        int elfTruncMv;
        int elfRndMv;
    };
    static const DecodeVec decodeVecs[19] = {
        {0x80000000u, -1000, -1000, -1000}, // 0x400
        {0x80200000u,  -999,     0,     1}, // 0x401 (invertBits bug + sign-flip!)
        {0xa0000000u,  -750,  -250,  -250}, // 0x500 (invertBits bug!)
        {0xbfe00000u,  -501,     0,     1}, // 0x5ff (invertBits bug + sign-flip!)
        {0xc0000000u,  -500,  -500,  -500}, // 0x600
        {0xe0000000u,  -250,  -250,  -250}, // 0x700
        {0xf3200000u,  -101,  -100,  -101}, // 0x799
        {0xfea00000u,   -11,   -10,   -11}, // 0x7f5
        {0xffa00000u,    -3,    -2,    -3}, // 0x7fd
        {0xffc00000u,    -2,    -1,    -2}, // 0x7fe
        {0xffe00000u,    -1,     0,     1}, // 0x7ff (sign-flip to +1 mV in ELF!)
        {0x00000000u,     0,     0,     0}, // 0x000
        {0x00200000u,     1,     0,     1}, // 0x001
        {0x00400000u,     2,     1,     2}, // 0x002
        {0x01400000u,    10,     9,    10}, // 0x00a
        {0x06600000u,    50,    49,    50}, // 0x033
        {0x0cc00000u,   100,    99,   100}, // 0x066
        {0x40000000u,   500,   500,   500}, // 0x200
        {0x7fe00000u,   999,   999,  1000}  // 0x3ff
    };
    for (std::size_t i = 0; i < 19u; ++i) {
        assert(s05DecodeVfOffsetMv(decodeVecs[i].lo32, VfCodecVariant::SafeExact) == decodeVecs[i].safeMv);
        assert(s05DecodeVfOffsetMv(decodeVecs[i].lo32, VfCodecVariant::ElfLegacyCoreTrunc) == decodeVecs[i].elfTruncMv);
        assert(s05DecodeVfOffsetMv(decodeVecs[i].lo32, VfCodecVariant::ElfRoundingWithSub1) == decodeVecs[i].elfRndMv);
    }

    struct RoundTripVec {
        int mv;
        std::uint32_t coreLo;
        int coreToTrunc;
        int coreToRnd;
        std::uint32_t otherLo;
        int otherToRnd;
        std::uint32_t arlNvlLo;
        int arlNvlToRnd;
    };
    static const RoundTripVec rtVecs[16] = {
        {-1000, 0xffe00000u,    0,    1, 0x80000000u, -1000, 0x80000000u, -1000},
        { -750, 0x9fe00000u,    0,    1, 0x9fe00000u,     1, 0x9fe00000u,     1},
        { -501, 0xbfc00000u,   -1,   -2, 0xbfc00000u,    -2, 0xbfc00000u,    -2},
        { -500, 0xbfe00000u,    0,    1, 0xbfe00000u,     1, 0xbfe00000u,     1},
        { -100, 0xf3200000u, -100, -101, 0xf3200000u,  -101, 0xf3200000u,  -101},
        {  -50, 0xf9800000u,  -50,  -51, 0xf9800000u,   -51, 0xf9800000u,   -51},
        {  -10, 0xfea00000u,  -10,  -11, 0xfea00000u,   -11, 0xfea00000u,   -11},
        {   -2, 0xffa00000u,   -2,   -3, 0xffa00000u,    -3, 0xffa00000u,    -3},
        {   -1, 0xffc00000u,   -1,   -2, 0xffc00000u,    -2, 0xffc00000u,    -2},
        {    0, 0x00000000u,    0,    0, 0x00000000u,     0, 0x00000000u,     0},
        {    1, 0x00200000u,    0,    1, 0x00000000u,     0, 0x00200000u,     1},
        {    2, 0x00400000u,    1,    2, 0x00200000u,     1, 0x00400000u,     2},
        {   10, 0x01400000u,    9,   10, 0x01200000u,     9, 0x01400000u,    10},
        {   50, 0x06600000u,   49,   50, 0x06400000u,    49, 0x06600000u,    50},
        {  100, 0x0cc00000u,   99,  100, 0x0ca00000u,    99, 0x0cc00000u,   100},
        {  500, 0x40000000u,  500,  500, 0x3fe00000u,   500, 0x40000000u,   500}
    };
    for (std::size_t i = 0; i < 16u; ++i) {
        std::uint32_t lo = 0;
        assert(s05EncodeVfOffsetLo32(rtVecs[i].mv, VfCodecVariant::ElfLegacyCoreTrunc, lo) == 0);
        assert(lo == rtVecs[i].coreLo);
        assert(s05DecodeVfOffsetMv(lo, VfCodecVariant::ElfLegacyCoreTrunc) == rtVecs[i].coreToTrunc);
        assert(s05DecodeVfOffsetMv(lo, VfCodecVariant::ElfRoundingWithSub1) == rtVecs[i].coreToRnd);

        assert(s05EncodeVfOffsetLo32(rtVecs[i].mv, VfCodecVariant::ElfRoundingWithSub1, lo) == 0);
        assert(lo == rtVecs[i].otherLo);
        assert(s05DecodeVfOffsetMv(lo, VfCodecVariant::ElfRoundingWithSub1) == rtVecs[i].otherToRnd);

        assert(s05EncodeVfOffsetLo32(rtVecs[i].mv, VfCodecVariant::ElfRoundingWithCallerP1, lo) == 0);
        assert(lo == rtVecs[i].arlNvlLo);
        assert(s05DecodeVfOffsetMv(lo, VfCodecVariant::ElfRoundingWithSub1) == rtVecs[i].arlNvlToRnd);
    }

    // SafeExact: exact identity round-trip across ALL 2000 integers [-1000, +999] + out-of-range guards
    std::uint32_t lo = 0;
    assert(s05EncodeVfOffsetLo32(-1000, VfCodecVariant::SafeExact, lo) == 0);
    assert(lo == 0x80000000u);
    assert(s05EncodeVfOffsetLo32(1, VfCodecVariant::SafeExact, lo) == 0);
    assert(lo == 0x00200000u);
    for (int mv = -1000; mv <= 999; ++mv) {
        assert(s05EncodeVfOffsetLo32(mv, VfCodecVariant::SafeExact, lo) == 0);
        assert(s05DecodeVfOffsetMv(lo, VfCodecVariant::SafeExact) == mv);
    }
    assert(s05EncodeVfOffsetLo32(-1001, VfCodecVariant::SafeExact, lo) == -ERANGE);
    assert(s05EncodeVfOffsetLo32(1000, VfCodecVariant::SafeExact, lo) == -ERANGE);
}

// ---------------------------------------------------------------------------
// Test Group 2: Bounded OCMB Polling, PCode, BCLK, ACDCLL & MSR 0x196
// ---------------------------------------------------------------------------
void testOcmbAndTelemetry() {
    MockS05Bus bus;
    bus.busyPollsBeforeClear = 3;
    OcmbLimits lim;
    lim.maxBusyPolls = 10;
    lim.pollDelayUs = 10;

    // Normal completion after 3 busy polls (4 total reads, 3 delays = 30 us)
    OcmbReply rep = s05OcmbTransfer(bus, 0u, 0x80000018u, 0u, true, lim);
    assert(rep.error == 0);
    assert(rep.polls == 4u);
    assert(bus.clk.totalDelayUs == 30u);

    // Hazard #1: hung RUN_BUSY must terminate with -ETIMEDOUT (never infinite spin!)
    bus.busyPollsBeforeClear = 1000;
    lim.maxBusyPolls = 5;
    rep = s05OcmbTransfer(bus, 0u, 0x80000018u, 0u, true, lim);
    assert(rep.error == -ETIMEDOUT);
    assert(rep.polls == 5u);

    // Cancel mid-poll via virtual clock
    bus.clk.delayCalls = 0;
    bus.clk.cancelAtDelayCall = 2;
    rep = s05OcmbTransfer(bus, 0u, 0x80000018u, 0u, true, lim);
    assert(rep.error == -ECANCELED);
    bus.clk.cancelAtDelayCall = 0;
    bus.busyPollsBeforeClear = 0;

    // Bitwise OCMB helpers: octvb_support, set_tvb_clip, disable_ringdownbin, disable_volt_opt, percoreoverride
    bool supported = false;
    bus.octvbSupported = true;
    assert(s05ReadOctvbSupport(bus, supported) == 0 && supported);
    bus.octvbSupported = false;
    assert(s05ReadOctvbSupport(bus, supported) == 0 && !supported);

    bus.ocmbMisc18 = 0x04u;
    assert(s05SetTvbClip(bus, true) == 0 && (bus.ocmbMisc18 & 0x04u) == 0u);
    assert(s05SetTvbClip(bus, false) == 0 && (bus.ocmbMisc18 & 0x04u) == 0x04u);
    assert(s05SetRingDownbinDisable(bus, true) == 0 && (bus.ocmbMisc18 & 0x02u) == 0x02u);
    assert(s05SetVoltOptDisable(bus, true) == 0 && (bus.ocmbMisc18 & 0x08u) == 0x08u);
    assert(s05SetPerCoreOverride(bus, true) == 0 && (bus.ocmbPerCore14 & 0x08u) == 0x08u);
    assert(s05SetPerCoreOverride(bus, false) == 0 && (bus.ocmbPerCore14 & 0x08u) == 0u);

    // Rd_intel_bclk_ocmb (0x37e460: 1000.0f)
    double bclk = 0.0;
    bus.ocmbBclkKhz = 100250u;
    assert(s05ReadIntelBclkOcmb(bus, bclk, S05ExecutionMode::SafeHardwareWrite) == 0);
    assert(approxEq(bclk, 100.25, 1e-4));
    const std::uint64_t tBefore = bus.clk.totalDelayUs;
    assert(s05ReadIntelBclkOcmb(bus, bclk, S05ExecutionMode::FaithfulElfReplay) == 0);
    assert(approxEq(bclk, 100.25, 1e-4));
    assert(bus.clk.totalDelayUs - tBefore == 1000u);

    // Rd_intel_socbclk (MMIO 0x5f60)
    bus.mmio[0x100000u + 0x5f60u] = 102500u;
    assert(s05ReadIntelSocBclk(bus, 0x100000u, bclk) == 0 && approxEq(bclk, 102.5));
    bus.mmio[0x100000u + 0x5f60u] = 10000u; // < 20 MHz -> fallback 100.0
    assert(s05ReadIntelSocBclk(bus, 0x100000u, bclk) == 0 && approxEq(bclk, 100.0));

    // Get_ACDCLL (PCode 0x80000118 -> 1000 * 2^-20)
    bus.pcodeData[0x80000118u] = (2048u << 16) | 1024u;
    double ac = 0.0, dc = 0.0;
    assert(s05ReadAcDcLoadlineMohm(bus, ac, dc) == 0);
    assert(approxEq(ac, 0.9765625) && approxEq(dc, 1.953125));

    // Rd_Core_Pll_Ratio_Voltage_New (MSR 0x196: lo[15:0]*16.67 MHz, lo[31:16]*2.5 mV)
    double fMhz = 0.0;
    int mv = 0;
    bus.msrs[{2u, 0x196u}] = (480u << 16) | 330u;
    assert(s05ReadCorePllRatioVoltage(bus, 2u, fMhz, mv) == 0);
    assert(approxEq(fMhz, 330.0 * 16.67, 1e-6) && mv == 1200);
}

// ---------------------------------------------------------------------------
// Test Group 3: All 3 R8 OLD -> NEW Semantic Deltas & Launch/Audit Guards
// ---------------------------------------------------------------------------
void testR8DeltasAndLaunchGuards() {
    // R8 Deltas #1 & #2: actionOCTVB + octvb5 unconditionally open on NVL even when octvbSupported == false
    const S05LaunchDecision nvlR8 = s05EvaluateOctvbLaunch(S05IntelGen::NovaLake, false, true);
    assert(nvlR8.error == 0 && nvlR8.opened && nvlR8.primaryWindow == "octvb5");
    assert(!nvlR8.octvbSupportChecked && nvlR8.nvlMemCfgAllocated);

    const S05LaunchDecision nvlOld = s05EvaluateOctvbLaunch(S05IntelGen::NovaLake, false, false);
    assert(nvlOld.error == -ENOTSUP && !nvlOld.opened && nvlOld.octvbSupportChecked);
    assert(nvlOld.dialogMessage == "OCTVB Not Supported!");

    const S05LaunchDecision arlBlocked = s05EvaluateOctvbLaunch(S05IntelGen::ArrowLake, false, true);
    assert(arlBlocked.error == -ENOTSUP && !arlBlocked.opened && arlBlocked.octvbSupportChecked);
    assert(s05EvaluateOctvbLaunch(S05IntelGen::ArrowLake, true, true).primaryWindow == "octvb4");
    assert(s05EvaluateOctvbLaunch(S05IntelGen::AdlRplRkl, true, true).primaryWindow == "octvb3");
    assert(s05EvaluateOctvbLaunch(S05IntelGen::LegacyCml, true, true).primaryWindow == "octvb");

    // R8 Delta #3: vf_points_nvl drops NVL_ADC_READER in R8 (forces MSR 0x196) vs OLD
    OcGateStatus okGate;
    okGate.ocLock = false;
    okGate.ocEnable = true;
    okGate.ocOptIn = true;
    okGate.ok = true;

    const S05LaunchDecision vfpNvlR8 = s05EvaluateVfPointsLaunch(
        S05IntelGen::NovaLake, okGate, true, true, 0x00u, true, false, true, S05ExecutionMode::SafeHardwareWrite);
    assert(vfpNvlR8.opened && vfpNvlR8.primaryWindow == "vf_points_nvl");
    assert(vfpNvlR8.openedSecondaryRing && vfpNvlR8.secondaryWindow == "vfpoints_ring");
    assert(!vfpNvlR8.usesNvlAdc); // R8 Delta #3!
    assert(vfpNvlR8.slotDispatchCount == 1u); // Hazard #17 fixed in Safe!

    const S05LaunchDecision vfpNvlOld = s05EvaluateVfPointsLaunch(
        S05IntelGen::NovaLake, okGate, true, false, 0x00u, true, false, false, S05ExecutionMode::FaithfulElfReplay);
    assert(vfpNvlOld.opened && vfpNvlOld.usesNvlAdc); // Pre-R8 allocated NVL_ADC_READER
    assert(vfpNvlOld.slotDispatchCount == 2u);        // Hazard #17 double-connect quirk in Faithful

    // R8 Contrast: intel_vf_curve STILL allocates NVL_ADC_READER in R8 when (misc&0x44)!=0x44 && ec && !VZEDC
    const S05LaunchDecision vfcR8Adc = s05EvaluateVfCurveLaunch(
        false, S05IntelGen::NovaLake, okGate, 0x00u, true, false, S05ExecutionMode::SafeHardwareWrite);
    assert(vfcR8Adc.opened && vfcR8Adc.usesNvlAdc);
    const S05LaunchDecision vfcR8Vzedc = s05EvaluateVfCurveLaunch(
        false, S05IntelGen::NovaLake, okGate, 0x00u, true, true, S05ExecutionMode::SafeHardwareWrite);
    assert(vfcR8Vzedc.opened && !vfcR8Vzedc.usesNvlAdc);

    // Hazard #19: NVL VF Curve blocks on ocLock/!ocEnable in Safe vs still opens in Faithful when optin==true
    OcGateStatus lockedGate;
    lockedGate.ocLock = true;
    lockedGate.ocEnable = false;
    lockedGate.ocOptIn = true;
    lockedGate.ok = false;
    lockedGate.warningText = "OC Lock! OC Dis! ";
    const S05LaunchDecision vfcSafeBlocked = s05EvaluateVfCurveLaunch(
        false, S05IntelGen::NovaLake, lockedGate, 0u, false, false, S05ExecutionMode::SafeHardwareWrite);
    assert(vfcSafeBlocked.error == -EACCES && !vfcSafeBlocked.opened);
    const S05LaunchDecision vfcFaithfulOpens = s05EvaluateVfCurveLaunch(
        false, S05IntelGen::NovaLake, lockedGate, 0u, false, false, S05ExecutionMode::FaithfulElfReplay);
    assert(vfcFaithfulOpens.opened && vfcFaithfulOpens.dialogMessage == "OC Lock! OC Dis! ");

    // AMD rejected by VF Curve
    const S05LaunchDecision vfcAmd = s05EvaluateVfCurveLaunch(
        true, S05IntelGen::AdlRplRkl, okGate, 0u, false, false, S05ExecutionMode::SafeHardwareWrite);
    assert(vfcAmd.error == -ENOTSUP && !vfcAmd.opened && vfcAmd.dialogMessage == "Not Supported!");

    // Hazards #8 & #18
    assert(s05PopulateVfPointsNvlGuard(false, S05ExecutionMode::SafeHardwareWrite) == -EINVAL);
    assert(s05PopulateVfPointsNvlGuard(false, S05ExecutionMode::FaithfulElfReplay) == -EFAULT);
    assert(s05PopulateVfPointsNvlGuard(true, S05ExecutionMode::SafeHardwareWrite) == 0);
    const S05ScrollBarAudit sbSafe = s05AuditOctvbScrollSafety(S05ExecutionMode::SafeHardwareWrite);
    assert(sbSafe.usesSafeScrollArea && !sbSafe.mutatesChildGeometryInPaint);
    const S05ScrollBarAudit sbFaithful = s05AuditOctvbScrollSafety(S05ExecutionMode::FaithfulElfReplay);
    assert(!sbFaithful.usesSafeScrollArea && sbFaithful.mutatesChildGeometryInPaint);
}

// ---------------------------------------------------------------------------
// Test Group 4: OCTVB Multi-Gen & Auto-Boost (Hazards #2, #3, #4, #5, #6, #7, #9, #10)
// ---------------------------------------------------------------------------
void testOctvbMultiGenAndBoost() {
    // 4a. Legacy CML octvb: dynamic 6-row & 10-row (Hazard #3) + binsB omitted (Hazard #4)
    {
        MockS05Bus bus;
        std::vector<OctvbEntry> sixRows(6u);
        for (std::size_t i = 0; i < 6u; ++i) {
            sixRows[i].index = static_cast<int>(i + 1u);
            sixRows[i].tempA = 70 + static_cast<int>(i);
            sixRows[i].binsA = 1;
            sixRows[i].tempB = 90;
            sixRows[i].binsB = 2; // dropped on CML
        }
        assert(s05WriteOctvb(bus, S05IntelGen::LegacyCml, 0, 0, {}, sixRows,
                             S05ExecutionMode::FaithfulElfReplay) == -ERANGE);
        assert(bus.ocmbWrites.empty());

        assert(s05WriteOctvb(bus, S05IntelGen::LegacyCml, 0, 0, {}, sixRows,
                             S05ExecutionMode::SafeHardwareWrite) == 0);
        assert(bus.ocmbWrites.size() == 6u);
        // Verify binsB (bits 31:24) is 0 on CML
        assert(((bus.ocmbWrites[0].dataLo >> 24) & 0xffu) == 0u);

        std::vector<OctvbEntry> tenRows(10u);
        for (std::size_t i = 0; i < 10u; ++i) {
            tenRows[i].index = static_cast<int>(i + 1u);
            tenRows[i].tempA = 65 + static_cast<int>(i);
            tenRows[i].binsA = 1;
            tenRows[i].tempB = 85;
        }
        bus.ocmbWrites.clear();
        bus.legacyOctvb.clear();
        assert(s05WriteOctvb(bus, S05IntelGen::LegacyCml, 0, 0, {}, tenRows,
                             S05ExecutionMode::FaithfulElfReplay) == 0);
        assert(bus.ocmbWrites.size() == 8u); // drops rows 8-9 in Faithful!

        bus.ocmbWrites.clear();
        bus.legacyOctvb.clear();
        assert(s05WriteOctvb(bus, S05IntelGen::LegacyCml, 0, 0, {}, tenRows,
                             S05ExecutionMode::SafeHardwareWrite) == 0);
        assert(bus.ocmbWrites.size() == 10u);
        std::vector<OctvbEntry> rb;
        assert(s05ReadOctvb(bus, S05IntelGen::LegacyCml, 0, 0, {}, rb) == 0);
        assert(rb.size() == 10u && rb[9].tempA == 74 && rb[9].binsA == 1);
    }

    // 4b. ADL/RPL octvb3: Hazard #5 double-write + RPL/ADL boost curves
    {
        MockS05Bus bus;
        std::vector<OctvbEntry> eightRows(8u);
        for (std::size_t i = 0; i < 8u; ++i) {
            eightRows[i].index = static_cast<int>(i + 1u);
            eightRows[i].tempA = 70;
            eightRows[i].binsA = 1;
            eightRows[i].tempB = 90;
            eightRows[i].binsB = 1;
        }
        assert(s05WriteOctvb(bus, S05IntelGen::AdlRplRkl, 0, 0, {}, eightRows,
                             S05ExecutionMode::SafeHardwareWrite) == 0);
        assert(bus.ocmbWrites.size() == 8u && bus.clk.totalDelayUs == 0u);
        assert(((bus.ocmbWrites[0].dataLo >> 24) & 0xffu) == 1u); // binsB preserved on ADL+

        bus.ocmbWrites.clear();
        assert(s05WriteOctvb(bus, S05IntelGen::AdlRplRkl, 0, 0, {}, eightRows,
                             S05ExecutionMode::FaithfulElfReplay) == 0);
        assert(bus.ocmbWrites.size() == 16u && bus.clk.totalDelayUs == 8u * 3000u); // Hazard #5

        // RPL (+30C) vs ADL (+0C) +1/+2/Until MHz
        OctvbBoostRequest req;
        req.kind = OctvbBoostRequest::Kind::Plus1;
        req.bclkMhz = 100.0;
        req.isRpl = false;
        const std::vector<int> trl = {55, 55, 53, 53, 52, 52, 51, 51};
        const OctvbBoostPlan adlP1 = s05ComputeOctvbBoost(S05IntelGen::AdlRplRkl, trl, trl, {}, req);
        req.isRpl = true;
        const OctvbBoostPlan rplP1 = s05ComputeOctvbBoost(S05IntelGen::AdlRplRkl, trl, trl, {}, req);
        assert(adlP1.error == 0 && rplP1.error == 0);
        assert(rplP1.entries[0].tempA - adlP1.entries[0].tempA == 30);
        assert(adlP1.entries[0].tempB == 115 && adlP1.entries[0].binsB == 0);

        req.kind = OctvbBoostRequest::Kind::UntilMhz;
        req.targetMhz = 0.0;
        assert(s05ComputeOctvbBoost(S05IntelGen::AdlRplRkl, trl, trl, {}, req).dialogMessage == "No Target!");
        req.bclkMhz = 99.8; // normalizes to 100.0
        req.targetMhz = 5400.0;
        const OctvbBoostPlan noNeed = s05ComputeOctvbBoost(S05IntelGen::AdlRplRkl, trl, trl, {}, req);
        assert(noNeed.error == -EALREADY && noNeed.dialogMessage == "No Need!" && approxEq(noNeed.normalizedBclkMhz, 100.0));
        req.targetMhz = 5600.0; // delta == 1 -> tempB = 127
        const OctvbBoostPlan until1 = s05ComputeOctvbBoost(S05IntelGen::AdlRplRkl, trl, trl, {}, req);
        assert(until1.error == 0 && until1.entries[0].tempB == 127 && until1.entries[0].binsA == 1 && until1.entries[0].binsB == 0);
    }

    // 4c. ARL octvb4 / OCTVB_ARL: Hazard #2 (unpolled back-to-back), Hazard #6 (+1 adds +2), Hazard #10 (tempB 100 vs 105)
    {
        MockS05Bus bus;
        std::vector<OctvbEntry> rows(2u);
        rows[0].index = 1; rows[0].tempA = 80; rows[0].binsA = 1; rows[0].tempB = 95; rows[0].binsB = 1;
        rows[1].index = 2; rows[1].tempA = 75; rows[1].binsA = 1; rows[1].tempB = 90; rows[1].binsB = 1;

        assert(s05WriteOctvb(bus, S05IntelGen::ArrowLake, 0, 0, {}, rows,
                             S05ExecutionMode::FaithfulElfReplay) == 0);
        assert(bus.ocmbWrites.size() == 4u && bus.msr150ReadCount == 0u); // Unpolled in Faithful!

        bus.ocmbWrites.clear();
        bus.msr150ReadCount = 0;
        assert(s05WriteOctvb(bus, S05IntelGen::ArrowLake, 0, 0, {}, rows,
                             S05ExecutionMode::SafeHardwareWrite) == 0);
        assert(bus.ocmbWrites.size() == 4u && bus.msr150ReadCount == 4u); // Polled after EVERY write in Safe!
        assert(bus.ocmbWrites[0].cmdHi == (0x80000125u | (1u << 16)));
        assert(bus.ocmbWrites[1].cmdHi == (0x80001125u | (1u << 16)));

        // Hazard #6: octvb4 +1 Boost adds +1 in Safe vs +2 to Rd1AD in Faithful!
        OctvbBoostRequest req;
        req.kind = OctvbBoostRequest::Kind::Plus1;
        req.bclkMhz = 100.0;
        const std::vector<int> trl = {55, 54, 52, 52};
        req.mode = S05ExecutionMode::SafeHardwareWrite;
        const OctvbBoostPlan arlSafe = s05ComputeOctvbBoost(S05IntelGen::ArrowLake, trl, trl, {}, req);
        assert(arlSafe.newTrlRatios[0] == 56 && arlSafe.newPerCoreRatios[0] == 56);

        req.mode = S05ExecutionMode::FaithfulElfReplay;
        const OctvbBoostPlan arlFaithful = s05ComputeOctvbBoost(S05IntelGen::ArrowLake, trl, trl, {}, req);
        assert(arlFaithful.newTrlRatios[0] == 57 && arlFaithful.newPerCoreRatios[0] == 56);

        // Hazard #10: OCTVB_ARL::set_trl2 scalar tempB clamp 105 (Safe) vs 100 (Faithful)
        bus.ocmbWrites.clear();
        assert(s05WriteOctvbArlGlobal2(bus, true, {1u}, 80, 104, {1}, {1}, S05ExecutionMode::SafeHardwareWrite) == 0);
        assert((bus.ocmbWrites[1].dataLo & 0xffu) == 104u);
        bus.ocmbWrites.clear();
        assert(s05WriteOctvbArlGlobal2(bus, true, {1u}, 80, 104, {1}, {1}, S05ExecutionMode::FaithfulElfReplay) == 0);
        assert((bus.ocmbWrites[1].dataLo & 0xffu) == 100u);
    }

    // 4d. NVL octvb5 / OCTVB_NVL: CU0/CU1 bit-21, per-core cid<<13, Hazard #7 (+2 CU ratios), 3-tier piecewise & Hazard #9
    {
        MockS05Bus bus;
        std::vector<OctvbEntry> cu1Rows(2u);
        cu1Rows[0].index = 0; cu1Rows[0].tempA = 72; cu1Rows[0].binsA = 1; cu1Rows[0].tempB = 88; cu1Rows[0].binsB = 1;
        cu1Rows[1].index = 1; cu1Rows[1].tempA = 68; cu1Rows[1].binsA = 2; cu1Rows[1].tempB = 84; cu1Rows[1].binsB = 1;
        assert(s05WriteOctvb(bus, S05IntelGen::NovaLake, 0, 1, {}, cu1Rows, S05ExecutionMode::SafeHardwareWrite) == 0);
        assert(bus.ocmbWrites[0].cmdHi == 0x84200025u); // CU1 Temp A slot 0
        assert(bus.ocmbWrites[1].cmdHi == 0x94200025u); // CU1 Temp B slot 0
        std::vector<OctvbEntry> rb;
        assert(s05ReadOctvb(bus, S05IntelGen::NovaLake, 0, 1, {}, rb) == 0);
        assert(rb.size() == 2u && rb[0].tempA == 72 && rb[0].tempB == 88 && rb[1].binsA == 2);

        // Per-core cid << 13
        bus.ocmbWrites.clear();
        bus.nvlPcOctvb[0x15u] = 0u; // enable routing in mock
        const std::vector<std::uint32_t> cids = {0x15u, 0x2au};
        assert(s05WriteOctvb(bus, S05IntelGen::NovaLake, 1, 0, cids, {cu1Rows[0]}, S05ExecutionMode::SafeHardwareWrite) == 0);
        assert(bus.ocmbWrites[0].cmdHi == (0x80000025u | (0x15u << 13)));
        assert(bus.ocmbWrites[1].cmdHi == (0x90000025u | (0x15u << 13)));

        // Hazard #7: octvb5 +2 Boost updates ratios_cu by +2 in Safe vs unmodified in Faithful!
        OctvbBoostRequest req;
        req.kind = OctvbBoostRequest::Kind::Plus2;
        req.bclkMhz = 100.0;
        req.computeUnit = 1;
        const std::vector<int> cuRatios = {56, 56, 54, 54};
        req.mode = S05ExecutionMode::SafeHardwareWrite;
        const OctvbBoostPlan nvlSafe = s05ComputeOctvbBoost(S05IntelGen::NovaLake, cuRatios, cuRatios, {}, req);
        assert(nvlSafe.newTrlRatios[0] == 58 && nvlSafe.newPerCoreRatios[0] == 58);

        req.mode = S05ExecutionMode::FaithfulElfReplay;
        const OctvbBoostPlan nvlFaithful = s05ComputeOctvbBoost(S05IntelGen::NovaLake, cuRatios, cuRatios, {}, req);
        assert(nvlFaithful.newTrlRatios[0] == 56 && nvlFaithful.newPerCoreRatios[0] == 58);

        // 3-tier piecewise Boost Until MHz (<6050 / 6050..6150 / >=6150) + Hazard #9 popup
        req.kind = OctvbBoostRequest::Kind::UntilMhz;
        req.bclkMhz = 100.0;
        const std::vector<int> baseCores = {58, 57, 56};

        req.mode = S05ExecutionMode::SafeHardwareWrite;
        req.targetMhz = 6000.0; // Tier 1: base 405.928569 -> tA=47, tB=57
        const OctvbBoostPlan tier1 = s05ComputeOctvbBoost(S05IntelGen::NovaLake, baseCores, baseCores, {}, req);
        assert(tier1.error == 0 && tier1.entries[0].tempA == 47 && tier1.entries[0].tempB == 57);
        assert(tier1.dialogMessage == "Applied");

        req.targetMhz = 6100.0; // Tier 2: base 400.0 -> tA=35, tB=45
        const OctvbBoostPlan tier2 = s05ComputeOctvbBoost(S05IntelGen::NovaLake, baseCores, baseCores, {}, req);
        assert(tier2.error == 0 && tier2.entries[0].tempA == 35 && tier2.entries[0].tempB == 45);

        req.targetMhz = 6200.0; // Tier 3: base 396.0 -> tA=25, tB=35
        const OctvbBoostPlan tier3 = s05ComputeOctvbBoost(S05IntelGen::NovaLake, baseCores, baseCores, {}, req);
        assert(tier3.error == 0 && tier3.entries[0].tempA == 25 && tier3.entries[0].tempB == 35);

        req.mode = S05ExecutionMode::FaithfulElfReplay;
        const OctvbBoostPlan noPopup = s05ComputeOctvbBoost(S05IntelGen::NovaLake, baseCores, baseCores, {}, req);
        assert(noPopup.error == 0 && noPopup.dialogTitle.empty() && noPopup.dialogMessage.empty()); // Hazard #9
    }
}

// ---------------------------------------------------------------------------
// Test Group 5: VF Points, NVL Ring Critical Fixes & Target DieSense
// ---------------------------------------------------------------------------
void testVfPointsAndDieSense() {
    // 5a. Hazard #15 (vfpoints_ring NVL 0-based vs row+1 wraparound onto Point 0)
    {
        MockS05Bus bus;
        const std::vector<std::uint32_t> tileCids = {0x04u, 0x08u};
        for (int pt = 0; pt < 16; ++pt) {
            bus.nvlVfPoints[(0x04u << 16) | (2u << 8) | static_cast<std::uint32_t>(pt)] = static_cast<std::uint32_t>(30 + pt);
        }

        // Safe: editing row 15 writes 0-based pt=15 with domain=2, leaving pt=0 untouched!
        assert(s05WriteVfPointOffset(bus, S05IntelGen::NovaLake, 2, 0, false, 15, -50, tileCids,
                                     S05ExecutionMode::SafeHardwareWrite) == 0);
        const OcmbWriteLog &safeWr = bus.ocmbWrites.back();
        assert(((safeWr.cmdHi >> 27) & 0xfu) == 15u);
        assert(((safeWr.cmdHi >> 8) & 0x1fu) == 2u);
        assert(((safeWr.cmdHi >> 13) & 0x1fffu) == 0x04u);
        assert((bus.nvlVfPoints[(0x04u << 16) | (2u << 8) | 0u] >> 21) == 0u); // Point 0 UNTOUCHED!

        // Faithful: editing row 15 wraps (15+1)&0xf == 0 onto Point 0!
        assert(s05WriteVfPointOffset(bus, S05IntelGen::NovaLake, 2, 0, false, 15, -50, tileCids,
                                     S05ExecutionMode::FaithfulElfReplay) == 0);
        const OcmbWriteLog &faithWr = bus.ocmbWrites.back();
        assert(((faithWr.cmdHi >> 27) & 0xfu) == 0u); // Wrapped onto Point 0!
        assert((bus.nvlVfPoints[(0x04u << 16) | (2u << 8) | 0u] >> 21) != 0u); // Corrupted Point 0!

        // Readback check & out-of-range rejection
        std::vector<VfPointEntry> pts;
        assert(s05ReadVfPoints(bus, S05IntelGen::NovaLake, 2, 0, false, tileCids, pts,
                               S05ExecutionMode::SafeHardwareWrite) == 0);
        assert(pts.size() == 16u && pts[15].pointIndex == 15 && pts[15].offsetMv == -50);
        assert(s05WriteVfPointOffset(bus, S05IntelGen::NovaLake, 2, 0, false, 16, 0, tileCids,
                                     S05ExecutionMode::SafeHardwareWrite) == -EINVAL);
    }

    // 5b. Hazard #16 (Wr_VFPoint_offset_ring drops domain 2 on NVL)
    {
        MockS05Bus bus;
        bus.nvlVfPoints[(0x03u << 16) | (2u << 8) | 4u] = 45u;
        bus.nvlVfPoints[(0x03u << 16) | (0u << 8) | 5u] = 45u;

        assert(s05WriteVfPointOffsetRingLegacy(bus, S05IntelGen::NovaLake, 4, 25, 0x03u,
                                               S05ExecutionMode::SafeHardwareWrite) == 0);
        assert(((bus.ocmbWrites.back().cmdHi >> 8) & 0x1fu) == 2u); // Domain 2 preserved!
        assert(((bus.ocmbWrites.back().cmdHi >> 27) & 0xfu) == 4u); // 0-based pt 4!

        assert(s05WriteVfPointOffsetRingLegacy(bus, S05IntelGen::NovaLake, 4, 25, 0x03u,
                                               S05ExecutionMode::FaithfulElfReplay) == 0);
        assert(((bus.ocmbWrites.back().cmdHi >> 8) & 0x1fu) == 0u); // Domain 2 dropped in ELF!
    }

    // 5c. R8 vf_points_nvl vf_update always uses MSR 0x196 when nvlAdcEnabled == false
    {
        MockS05Bus bus;
        bus.msrs[{0u, 0x196u}] = (500u << 16) | 300u; // 300*16.67 MHz, 500*2.5 = 1250 mV
        double freq = 0.0;
        int volt = 0;
        bool used196 = false;
        assert(s05ReadVfUpdateTelemetry(bus, S05IntelGen::NovaLake, 0u, false, 999, freq, volt, used196) == 0);
        assert(used196 && approxEq(freq, 300.0 * 16.67) && volt == 1250);
    }

    // 5d. target_diesense rd_ll jump table (1..8) + proposal back-solve + proposed_vfpt format
    {
        static const double expectedMohm[8] = {1.7, 1.46, 1.1, 0.98, 0.73, 0.49, 0.24, 0.01};
        double v = -1.0;
        assert(!s05LookupLlcLoadlineMohm(0, v));
        assert(!s05LookupLlcLoadlineMohm(-1, v));
        assert(!s05LookupLlcLoadlineMohm(9, v));
        for (int lvl = 1; lvl <= 8; ++lvl) {
            assert(s05LookupLlcLoadlineMohm(lvl, v));
            assert(approxEq(v, expectedMohm[lvl - 1]));
        }

        // D09-BUG-1: Verify exact ELF target_diesense::get_load_current (0x9db1c0)
        // and target_diesense::get_cooler (0x9db280) math + .rodata tables.
        {
            const std::vector<double> wCustom = {10.0, 2.0, 5.0};
            const std::vector<double> fHi = {20.0, 10.0};
            assert(approxEq(s05ComputeDieSenseLoadCurrentA(fHi, wCustom),
                            100.0 * 187.0 / 210.0, 1e-9));
            const std::vector<double> fLo = {1.0, 1.0};
            assert(approxEq(s05ComputeDieSenseLoadCurrentA(fLo, wCustom), 25.0, 1e-9));

            // Default ELF 7-weight .rodata vector at 5500 MHz (8P+16E, HT=1, E=4300, cooler=125)
            const std::vector<double> f5500 = {5500.0, 4300.0, 8.0, 16.0, 1.0, 125.0};
            const double expected5500 =
                (-240.890772 + 0.045332 * 5500.0 - 0.00433 * 4300.0 +
                 11.791503 * 8.0 + 6.155881 * 16.0 + 31.694335 * 1.0 - 0.15 * 125.0) *
                187.0 / 210.0;
            assert(approxEq(s05ComputeDieSenseLoadCurrentA(f5500), expected5500, 1e-9));
            // Low-frequency floor (< 35 A -> 25.0 A)
            const std::vector<double> f1500 = {1500.0, 4300.0, 8.0, 16.0, 1.0, 125.0};
            assert(approxEq(s05ComputeDieSenseLoadCurrentA(f1500), 25.0, 1e-9));

            // Exact target_diesense::get_cooler (0x9db280) buckets + 5.0 bias
            const std::vector<double> cFeatsHi = {12.0, 1.0, 80.0, 0.0, 280.0};
            const double expectedCoolerHi =
                194.5313446 + 12.0 * (-4.200904846) + 1.0 * (-1.1) +
                80.0 * (-1.155860543) + 280.0 * 0.407579154 + 5.0;
            assert(approxEq(s05ComputeDieSenseCoolerScore(cFeatsHi, 280.0), expectedCoolerHi, 1e-9));

            const std::vector<double> cFeatsLo = {12.0, 1.0, 45.0, 0.0, 15.0};
            const double expectedCoolerLo =
                193.1213226 + 12.0 * (-3.695899248) + 1.0 * (-2.0) +
                45.0 * (-1.217353821) + 15.0 * 0.689114153 + 5.0;
            assert(approxEq(s05ComputeDieSenseCoolerScore(cFeatsLo, 15.0), expectedCoolerLo, 1e-9));

            // Negative powerW falls back to col 0 per ELF 0x9db309 (xor r9d, r9d)
            const std::vector<double> cFeatsNeg = {12.0, 1.0, 40.0, 0.0, 0.0};
            const double expectedCoolerNeg =
                194.5313446 + 12.0 * (-4.200904846) + 1.0 * (-1.1) +
                40.0 * (-1.155860543) + 5.0;
            assert(approxEq(s05ComputeDieSenseCoolerScore(cFeatsNeg, -5.0), expectedCoolerNeg, 1e-9));
        }

        std::vector<VfPointEntry> pts;
        pts.push_back(makeVfPoint(1, 15, 0, 15u));
        pts.push_back(makeVfPoint(2, 50, -10, 50u));
        pts.push_back(makeVfPoint(3, 55, 0, 55u));
        std::vector<DieSenseProposalRow> propLlc1;
        std::vector<DieSenseProposalRow> propLlc7;
        assert(s05ComputeDieSenseProposal(pts, 1, 0.5, 0.9, 2, 1300, propLlc1) == 0);
        assert(s05ComputeDieSenseProposal(pts, 7, 0.5, 0.9, 2, 1300, propLlc7) == 0);
        // Low-ratio row hits 25.0 A floor; 55x row matches exact ELF dot-product (~174.165 A, not 125 A).
        assert(approxEq(propLlc1[0].loadCurrentA, 25.0, 1e-9));
        assert(approxEq(propLlc1[2].loadCurrentA,
                        s05ComputeDieSenseLoadCurrentA({5500.0, 4300.0, 8.0, 16.0, 1.0, 125.0}), 1e-9));
        // LLC 1 (1.7 mOhm droop) requires higher VF offset than LLC 7 (0.24 mOhm droop) for same die-sense!
        assert(propLlc1[2].proposedOffsetMv > propLlc7[2].proposedOffsetMv);
        assert(propLlc1[0].proposedOffsetMv == 0 && propLlc1[1].proposedOffsetMv == -10);
        // Model params with table-computed cooler score + explicit base VIDs
        DieSenseModelParams coolerModel;
        coolerModel.computeCoolerFromTable = true;
        coolerModel.coolerPowerW = 280.0;
        coolerModel.coolerTempC = 80.0;
        coolerModel.baseVidsMv = {750.0, 1180.0, 1280.0};
        std::vector<DieSenseProposalRow> propCooler;
        assert(s05ComputeDieSenseProposal(pts, 4, 0.5, 0.98, 2, 1300, propCooler, &coolerModel) == 0);
        const double computedCooler =
            s05ComputeDieSenseCoolerScore({12.0, 1.0, 80.0, 0.0, 280.0}, 280.0);
        assert(approxEq(propCooler[2].loadCurrentA,
                        s05ComputeDieSenseLoadCurrentA({5500.0, 4300.0, 8.0, 16.0, 1.0, computedCooler}),
                        1e-9));
        const std::string formatted = s05FormatProposedVfTable(propLlc1);
        assert(formatted.find("VF Point 3") != std::string::npos);
        assert(s05ComputeDieSenseProposal(pts, 9, 0.5, 0.9, 2, 1300, propLlc1) == -EINVAL);
    }
}

// ---------------------------------------------------------------------------
// Test Group 6: VF Curve Sweep, Cancel+Restore, Paired Sort, ARL CSV & Trace
// ---------------------------------------------------------------------------
void testVfCurveSweepAndTrace() {
    // 6a. Paired sort (Safe) vs decoupled sortit (Faithful) -- Hazard #21a
    {
        std::vector<VfCurveSample> input;
        input.push_back(makeCurveSample(-1, 52, 5200, 1250));
        input.push_back(makeCurveSample(-1, 48, 4800, 1300));
        input.push_back(makeCurveSample(-1, 50, 5000, 1180));
        std::vector<VfCurveSample> safeVec = input;
        s05SortVfCurveSamples(safeVec, S05ExecutionMode::SafeHardwareWrite);
        assert(safeVec[0].freqMhz == 4800 && safeVec[0].voltMv == 1300);
        assert(safeVec[1].freqMhz == 5000 && safeVec[1].voltMv == 1180);
        assert(safeVec[2].freqMhz == 5200 && safeVec[2].voltMv == 1250);

        std::vector<VfCurveSample> faithVec = input;
        s05SortVfCurveSamples(faithVec, S05ExecutionMode::FaithfulElfReplay);
        assert(faithVec[0].freqMhz == 4800 && faithVec[0].voltMv == 1180); // Pair broken!
        assert(faithVec[1].freqMhz == 5000 && faithVec[1].voltMv == 1250);
        assert(faithVec[2].freqMhz == 5200 && faithVec[2].voltMv == 1300);
    }

    // alignit_freq<int> (0x8e90a0)
    assert(s05AlignFreq(5) == "   5");
    assert(s05AlignFreq(50) == "  50");
    assert(s05AlignFreq(500) == " 500");
    assert(s05AlignFreq(5000) == "5000");

    // 6b. NVL OC Gate (Hazard #19) + NVL Turbo Restore (Hazard #20) + Mid-Sweep Cancel Restore
    {
        MockS05Bus bus;
        bus.pciHost[0xe8u] = (1u << 29); // OC enabled
        bus.msrs[{0u, 0x194u}] = (1u << 20); // OC LOCKED!
        VfCurveSweepConfig cfg;
        cfg.gen = S05IntelGen::NovaLake;
        cfg.perCoreMode = false;
        cfg.includeRing = false;
        cfg.includeAtom = false;
        cfg.sweepRatios = {52, 50, 48};
        cfg.mode = S05ExecutionMode::SafeHardwareWrite;

        VfCurveSweepResult lockedSafe = s05RunVfCurveSweep(bus, cfg);
        assert(lockedSafe.error == -EACCES && bus.ocmbWrites.empty());

        // Populate initial NVL P-core and E-core turbo limits
        for (std::uint32_t s = 0; s < 8u; ++s) {
            bus.nvlTurboLimits[(0u << 16) | s] = ((s + 1u) << 8) | (55u - s);
            bus.nvlTurboLimits[(1u << 16) | s] = ((s + 1u) << 8) | (42u - s);
        }
        bus.pll196ByRatio[52] = (500u << 16) | 312u; // ~5201 MHz, 1250 mV
        bus.pll196ByRatio[50] = (472u << 16) | 300u; // ~5001 MHz, 1180 mV
        bus.pll196ByRatio[48] = (520u << 16) | 288u; // ~4801 MHz, 1300 mV

        // Faithful mode ignores OC lock (Hazard #19) AND runs 3x Get with 0 Set (Hazard #20)!
        cfg.mode = S05ExecutionMode::FaithfulElfReplay;
        VfCurveSweepResult faithRes = s05RunVfCurveSweep(bus, cfg);
        assert(faithRes.error == 0);
        assert(!faithRes.turboLimitsRestored);
        assert(faithRes.nvlTurboGetCallsInFinish == 3u && faithRes.nvlTurboSetCallsInFinish == 0u);

        // Unlock OC for Safe mode: verifies Set_OcTurboRatioLimits (with bit 28 commit) & restore!
        bus.msrs[{0u, 0x194u}] = 0u;
        bus.nvlTurboSetCount = 0;
        bus.nvlTurboCommitBitSeen = 0;
        cfg.mode = S05ExecutionMode::SafeHardwareWrite;
        VfCurveSweepResult safeRes = s05RunVfCurveSweep(bus, cfg);
        assert(safeRes.error == 0 && safeRes.turboLimitsRestored);
        assert(safeRes.nvlTurboSetCallsInFinish == 2u && safeRes.nvlTurboGetCallsInFinish == 0u);
        assert(bus.nvlTurboSetCount == 16u && bus.nvlTurboCommitBitSeen == 2u);
        assert(safeRes.csvFilename == "VF_Curve.csv" && safeRes.csvContent.find("Big,") != std::string::npos);

        // Mid-sweep atomic cancel MUST STILL restore saved NVL P-core & E-core turbo limits!
        std::atomic<bool> cancelFlag(false);
        bus.clk.delayCalls = 0;
        bus.clk.cancelAtDelayCall = 2;
        bus.clk.cancelFlagOnTrigger = &cancelFlag;
        bus.nvlTurboSetCount = 0;
        VfCurveSweepResult cancelRes = s05RunVfCurveSweep(bus, cfg, &cancelFlag);
        assert(cancelRes.error == -ECANCELED);
        assert(cancelRes.turboLimitsRestored);
        assert(cancelRes.nvlTurboSetCallsInFinish == 2u && bus.nvlTurboSetCount == 16u);
        bus.clk.cancelAtDelayCall = 0;
        bus.clk.cancelFlagOnTrigger = nullptr;

        // Regression test for NVL Get/Set_OcTurboRatioLimits CU1 bit 21 (0x00200000, bit 13 clear)
        bus.ocmbWrites.clear();
        const std::vector<int> cu1Ratios = {58, 57, 56, 55, 54, 53, 52, 51};
        const std::vector<int> cu1Counts = {1, 2, 3, 4, 5, 6, 7, 8};
        assert(s05SetNvlOcTurboRatioLimits(bus, false, 1, cu1Ratios, cu1Counts) == 0);
        assert(bus.ocmbWrites.size() == 8u);
        for (std::size_t s = 0; s < 8u; ++s) {
            const std::uint32_t cmd = bus.ocmbWrites[s].cmdHi;
            assert((cmd & 0x00200000u) == 0x00200000u); // CU1 bit 21 set
            assert((cmd & 0x00002000u) == 0u);          // bit 13 MUST be clear
            assert(((cmd >> 8) & 0x1fu) == static_cast<std::uint32_t>(s));
            assert(((cmd & 0x10000000u) != 0u) == (s == 7u));
        }
        bus.ocmbWrites.clear();
        std::vector<int> cu1ReadRatios, cu1ReadCounts;
        assert(s05GetNvlOcTurboRatioLimits(bus, false, 1, cu1ReadRatios, cu1ReadCounts) == 0);
        assert(cu1ReadRatios == cu1Ratios && cu1ReadCounts == cu1Counts);
        assert((bus.ocmbWrites[0].cmdHi & 0x00200000u) == 0x00200000u);
        assert((bus.ocmbWrites[0].cmdHi & 0x00002000u) == 0u);
    }

    // 6c. ARL Per-Core CSV emitted in Safe vs discarded in Faithful (Hazard #21b) + ADL Ring+Atom
    {
        MockS05Bus bus;
        bus.msrs[{0u, 0x1ADu}] = 0x3232333334343535ULL;
        bus.pll196ByRatio[50] = (460u << 16) | 300u;
        bus.pll196ByRatio[52] = (490u << 16) | 312u;

        VfCurveSweepConfig arlCfg;
        arlCfg.gen = S05IntelGen::ArrowLake;
        arlCfg.perCoreMode = true;
        arlCfg.coreIds = {0, 1};
        arlCfg.sweepRatios = {52, 50};
        arlCfg.mode = S05ExecutionMode::SafeHardwareWrite;

        VfCurveSweepResult arlSafe = s05RunVfCurveSweep(bus, arlCfg);
        assert(arlSafe.error == 0 && arlSafe.turboLimitsRestored);
        assert(arlSafe.csvFilename == "PC_VF_Curve.csv");
        assert(arlSafe.csvContent.find("Core,Freq,Volt\n") == 0u);
        assert(arlSafe.perCoreSamples.size() == 4u);

        arlCfg.mode = S05ExecutionMode::FaithfulElfReplay;
        VfCurveSweepResult arlFaithful = s05RunVfCurveSweep(bus, arlCfg);
        assert(arlFaithful.error == 0 && arlFaithful.csvFilename.empty() && arlFaithful.csvContent.empty());

        // ADL Big + Ring + Atom sweep
        bus.msrs[{0u, 0x650u}] = 0x2828282828282828ULL;
        bus.perfStatusByRatio[50] = (static_cast<std::uint64_t>(9830u) << 32) | (50u << 8); // ~1200 mV
        bus.ring621ByRatio[50] = (static_cast<std::uint64_t>(9011u) << 16) | 50u;           // ~1100 mV
        VfCurveSweepConfig adlCfg;
        adlCfg.gen = S05IntelGen::AdlRplRkl;
        adlCfg.perCoreMode = false;
        adlCfg.includeRing = true;
        adlCfg.includeAtom = true;
        adlCfg.sweepRatios = {50};
        VfCurveSweepResult adlRes = s05RunVfCurveSweep(bus, adlCfg);
        assert(adlRes.error == 0 && adlRes.turboLimitsRestored);
        assert(adlRes.bigSamples.size() == 1u && adlRes.ringSamples.size() == 1u && adlRes.atomSamples.size() == 1u);
        assert((bus.ocmbMisc18 & 0x02u) == 0u); // ring downbin re-enabled by guard!
    }

    // 6d. Non-blocking VF Trace Session & Clean Shutdown (Hazard #22)
    {
        MockS05Bus bus;
        bus.msrs[{0u, 0x196u}] = (480u << 16) | 300u;

        S05VfTraceSession safeSess(S05IntelGen::NovaLake, 0u, 100.0, S05ExecutionMode::SafeHardwareWrite);
        VfCurveSample s;
        assert(safeSess.step(bus, s) == -EAGAIN);
        assert(bus.clk.totalDelayUs == 0u); // Zero 1s UI-thread stall!

        safeSess.setCanStart(true);
        assert(safeSess.step(bus, s) == 0 && s.voltMv == 1200);
        safeSess.requestStop();
        assert(safeSess.stopRequested());
        assert(safeSess.step(bus, s) == -ECANCELED && !safeSess.isRunning());

        S05VfTraceSession faithSess(S05IntelGen::NovaLake, 0u, 100.0, S05ExecutionMode::FaithfulElfReplay);
        assert(faithSess.step(bus, s) == -EAGAIN);
        assert(bus.clk.totalDelayUs == 1000000u); // Faithful reproduces 1s UI stall
        faithSess.shutdown();
        assert(!faithSess.isRunning());
    }
}

// ---------------------------------------------------------------------------
// Test Group 7: All 11 r84S05Actions() Decoders & Negative Security Guards
// ---------------------------------------------------------------------------
BoardPanelResult runActionDirect(const char *board, const char *name,
                                 std::uint16_t pciVendor, const std::string &inputsJson,
                                 const std::map<std::string, std::string> *edits = nullptr) {
    const PanelActionTable tbl = r84S05Actions();
    const PanelAction *act = findPanelActionInTable(tbl, board, name);
    assert(act != nullptr);

    BoardPanelResult res;
    res.board = board;
    res.action = name;
    res.pciVendor = pciVendor;
    try {
        const capture_json::Json parsed = capture_json::Parser(inputsJson).parse();
        act->decode(parsed, res, edits);
    } catch (const std::invalid_argument &e) {
        res.error = -EINVAL;
        res.detail = e.what();
    }
    return res;
}

void testAll11PanelActions() {
    const PanelActionTable tbl = r84S05Actions();
    using RegistryFn = PanelActionTable (*)();
    const RegistryFn registryFn = &r84S05Actions;
    assert(registryFn().count == 11u);
    assert(tbl.entries != nullptr && tbl.count == 11u);

    struct ExpectedAction {
        const char *board;
        const char *name;
        bool editable;
    };
    static const ExpectedAction expected[11] = {
        {"z790",   "s05-octvb-cml-apply",          true},
        {"z790",   "s05-octvb3-apply",             true},
        {"arl",    "s05-octvb4-apply",             true},
        {"nvl",    "s05-octvb5-apply",             true},
        {"z790",   "s05-vfpoints-core-apply",      true},
        {"global", "s05-vfpoints-ring-apply",      true},
        {"arl",    "s05-vfpoints-arl-apply",       true},
        {"nvl",    "s05-vfpoints-nvl-apply",       true},
        {"z790",   "s05-target-diesense-propose",  true},
        {"global", "s05-vf-curve-sweep",           false},
        {"global", "s05-vf-trace-poll",            false}
    };
    for (std::size_t i = 0; i < 11u; ++i) {
        const PanelAction *a = findPanelActionInTable(tbl, expected[i].board, expected[i].name);
        assert(a != nullptr && a->editable == expected[i].editable && a->decode != nullptr);
    }

    // 1. s05-octvb-cml-apply
    {
        const std::string json = "{\"rows\":[{\"tempA\":70,\"binsA\":1,\"tempB\":90},"
                                 "{\"tempA\":72,\"binsA\":1,\"tempB\":92}]}";
        BoardPanelResult r = runActionDirect("z790", "s05-octvb-cml-apply", 0x8086u, json);
        assert(r.error == 0 && findField(r, "written_rows")->raw == "2");
        const std::map<std::string, std::string> fEdit = {{"mode", "faithful"}};
        BoardPanelResult rf = runActionDirect("z790", "s05-octvb-cml-apply", 0x8086u, json, &fEdit);
        assert(rf.error == 0 && findField(rf, "hardcoded_8row_throw")->raw == "true");
    }

    // 2. s05-octvb3-apply
    {
        const std::string json = "{\"selector_idx\":0,\"is_rpl\":true,\"bclk_mhz\":100.0,"
                                 "\"boost_action\":\"+1\",\"trl_ratios\":[55,55,53,53]}";
        BoardPanelResult r = runActionDirect("z790", "s05-octvb3-apply", 0x8086u, json);
        assert(r.error == 0 && findField(r, "boost.trl.0")->raw == "56");
    }

    // 3. s05-octvb4-apply (+1 Safe vs Faithful)
    {
        const std::string json = "{\"selector_idx\":0,\"bclk_mhz\":100.0,\"boost_action\":\"+1\","
                                 "\"trl_ratios\":[55,54],\"percore_ratios\":[55,54]}";
        BoardPanelResult rs = runActionDirect("arl", "s05-octvb4-apply", 0x8086u, json);
        assert(rs.error == 0 && findField(rs, "boost.trl.0")->raw == "56");
        assert(findField(rs, "run_busy_polled")->raw == "true");
        const std::map<std::string, std::string> fEdit = {{"mode", "faithful"}};
        BoardPanelResult rf = runActionDirect("arl", "s05-octvb4-apply", 0x8086u, json, &fEdit);
        assert(rf.error == 0 && findField(rf, "boost.trl.0")->raw == "57");
        assert(findField(rf, "run_busy_polled")->raw == "false");
    }

    // 4. s05-octvb5-apply (+2 Safe vs Faithful & CU1)
    {
        const std::string json = "{\"compute_unit\":1,\"selector_idx\":0,\"bclk_mhz\":100.0,"
                                 "\"boost_action\":\"+2\",\"trl_ratios_cu\":[56,56],\"percore_ratios\":[56,56]}";
        BoardPanelResult rs = runActionDirect("nvl", "s05-octvb5-apply", 0x8086u, json);
        assert(rs.error == 0 && findField(rs, "boost.trl.0")->raw == "58");
        assert(findField(rs, "trl_cmd_base_a")->raw == "0x84200024");
        const std::map<std::string, std::string> fEdit = {{"mode", "faithful"}};
        BoardPanelResult rf = runActionDirect("nvl", "s05-octvb5-apply", 0x8086u, json, &fEdit);
        assert(rf.error == 0 && findField(rf, "boost.trl.0")->raw == "56");
    }

    // 5. s05-vfpoints-core-apply (-1000 mV wraparound Safe vs Faithful)
    {
        const std::string json = "{\"raw_lo32_list\":[\"0x80200032\",\"0xffe00037\"],"
                                 "\"selected_row\":0,\"offset_mv\":-1000}";
        BoardPanelResult rs = runActionDirect("z790", "s05-vfpoints-core-apply", 0x8086u, json);
        assert(rs.error == 0 && findField(rs, "write.encoded_lo32")->raw == "0x80000000");
        const std::map<std::string, std::string> fEdit = {{"mode", "faithful"}};
        BoardPanelResult rf = runActionDirect("z790", "s05-vfpoints-core-apply", 0x8086u, json, &fEdit);
        assert(rf.error == 0 && findField(rf, "write.encoded_lo32")->raw == "0xffe00000");
    }

    // 6. s05-vfpoints-ring-apply (NVL row 15 wraparound + AMD rejection)
    {
        const std::string json = "{\"gen\":\"nvl\",\"tile\":0,"
                                 "\"raw_lo32_list\":[\"0x00000020\",\"0x00000021\",\"0x00000022\",\"0x00000023\","
                                 "\"0x00000024\",\"0x00000025\",\"0x00000026\",\"0x00000027\","
                                 "\"0x00000028\",\"0x00000029\",\"0x0000002a\",\"0x0000002b\","
                                 "\"0x0000002c\",\"0x0000002d\",\"0x0000002e\",\"0x0000002f\"],"
                                 "\"selected_row\":15,\"offset_mv\":-25}";
        BoardPanelResult rs = runActionDirect("global", "s05-vfpoints-ring-apply", 0x8086u, json);
        assert(rs.error == 0 && findField(rs, "write.point_index")->raw == "15");
        assert(findField(rs, "write.domain")->raw == "2");
        const std::map<std::string, std::string> fEdit = {{"mode", "faithful"}};
        BoardPanelResult rf = runActionDirect("global", "s05-vfpoints-ring-apply", 0x8086u, json, &fEdit);
        assert(rf.error == 0 && findField(rf, "write.point_index")->raw == "0");

        // Non-Intel vendor MUST be rejected!
        BoardPanelResult amdBad = runActionDirect("global", "s05-vfpoints-ring-apply", 0x1022u, json);
        assert(amdBad.error == -EINVAL);
        // Non-numeric edit MUST be rejected!
        const std::map<std::string, std::string> badNum = {{"offset_mv", "abc"}};
        assert(runActionDirect("global", "s05-vfpoints-ring-apply", 0x8086u, json, &badNum).error == -EINVAL);
        // Out-of-range row edit MUST be rejected!
        const std::map<std::string, std::string> badRow = {{"selected_row", "16"}};
        assert(runActionDirect("global", "s05-vfpoints-ring-apply", 0x8086u, json, &badRow).error == -EINVAL);
    }

    // 7. s05-vfpoints-arl-apply
    {
        const std::string json = "{\"domain\":0,\"per_core\":true,\"core_mask\":\"0x00000001\","
                                 "\"point_idx\":2,\"offset_mv\":10,\"drag_delta_mv\":5,"
                                 "\"msr196_ratio\":55.0,\"msr196_mv\":1280}";
        BoardPanelResult r = runActionDirect("arl", "s05-vfpoints-arl-apply", 0x8086u, json);
        assert(r.error == 0 && findField(r, "write.point_index")->raw == "3");
        assert(findField(r, "vf_update.msr196") != nullptr);
    }

    // 8. s05-vfpoints-nvl-apply (R8 nullptr ADC, single-connect, OC lock rejection)
    {
        const std::string jsonOk = "{\"oc_lock\":false,\"oc_enable\":true,\"oc_optin\":true,"
                                   "\"domain\":0,\"tile\":0,\"per_core\":true,\"core_idx\":3,"
                                   "\"point_idx\":5,\"offset_mv\":-20,\"msr196_ratio\":56.0,\"msr196_mv\":1240}";
        BoardPanelResult r = runActionDirect("nvl", "s05-vfpoints-nvl-apply", 0x8086u, jsonOk);
        assert(r.error == 0 && findField(r, "r8.nvl_adc_ptr")->raw == "nullptr");
        assert(findField(r, "slot_dispatch_count")->raw == "1");
        assert(findField(r, "write.point_index")->raw == "5");

        const std::string jsonLocked = "{\"oc_lock\":true,\"oc_enable\":true,\"oc_optin\":true,"
                                       "\"point_idx\":0,\"offset_mv\":0}";
        BoardPanelResult rLocked = runActionDirect("nvl", "s05-vfpoints-nvl-apply", 0x8086u, jsonLocked);
        assert(rLocked.error == -EACCES);
    }

    // 9. s05-target-diesense-propose
    {
        const std::string json = "{\"vf_points\":[{\"point_index\":1,\"ratio\":45,\"offset_mv\":0},"
                                 "{\"point_index\":2,\"ratio\":55,\"offset_mv\":0}],"
                                 "\"llc_level\":4,\"ac_ll_mohm\":0.5,\"dc_ll_mohm\":0.98,"
                                 "\"selected_row\":1,\"target_diesense_mv\":1280}";
        BoardPanelResult r = runActionDirect("z790", "s05-target-diesense-propose", 0x8086u, json);
        assert(r.error == 0 && findField(r, "llc.mohm")->raw == "0.98");
        assert(findField(r, "proposed_vfpt.text") != nullptr);
    }

    // 10. s05-vf-curve-sweep (read-only + AMD rejection + OC lock + NVL/ARL quirks)
    {
        const std::string json = "{\"gen\":\"nvl\",\"per_core\":false,"
                                 "\"oc_gate\":{\"oc_lock\":false,\"oc_enable\":true,\"oc_optin\":true},"
                                 "\"sweep_samples\":[{\"freq_mhz\":5200,\"volt_mv\":1250},{\"freq_mhz\":4800,\"volt_mv\":1300}]}";
        BoardPanelResult r = runActionDirect("global", "s05-vf-curve-sweep", 0x8086u, json);
        assert(r.error == 0 && findField(r, "turbo_limits_restored")->raw == "true");
        assert(findField(r, "sample.0")->raw == "4800,1300");

        const std::map<std::string, std::string> badEdit = {{"mode", "safe"}};
        assert(runActionDirect("global", "s05-vf-curve-sweep", 0x8086u, json, &badEdit).error == -EINVAL);
        assert(runActionDirect("global", "s05-vf-curve-sweep", 0x1022u, json).error == -EINVAL);
    }

    // 11. s05-vf-trace-poll (read-only + AMD rejection + non-blocking)
    {
        const std::string json = "{\"gen\":\"nvl\",\"bclk_mhz\":100.0,\"can_start\":false,"
                                 "\"samples\":[{\"msr196\":\"0x01e0012c\"}]}";
        BoardPanelResult r = runActionDirect("global", "s05-vf-trace-poll", 0x8086u, json);
        assert(r.error == 0 && findField(r, "ui_block_us")->raw == "0");

        const std::string jsonReady = "{\"gen\":\"nvl\",\"bclk_mhz\":100.0,\"can_start\":true,"
                                      "\"samples\":[{\"msr196\":\"0x01e0012c\"}]}";
        BoardPanelResult rr = runActionDirect("global", "s05-vf-trace-poll", 0x8086u, jsonReady);
        assert(rr.error == 0 && findField(rr, "trace.0")->raw == "5001,1200");

        const std::map<std::string, std::string> badEdit = {{"can_start", "true"}};
        assert(runActionDirect("global", "s05-vf-trace-poll", 0x8086u, json, &badEdit).error == -EINVAL);
        assert(runActionDirect("global", "s05-vf-trace-poll", 0x1022u, json).error == -EINVAL);
    }

    // 12. UBSan float-cast-overflow & NaN/Inf/tiny-BCLK guards (Core + JSON decoders)
    {
        const double kNan = std::numeric_limits<double>::quiet_NaN();
        const double kInf = std::numeric_limits<double>::infinity();
        const std::vector<int> trl = {55, 54, 53, 52};

        OctvbBoostRequest badReq;
        badReq.kind = OctvbBoostRequest::Kind::UntilMhz;
        badReq.bclkMhz = 1e30;
        badReq.targetMhz = 6000.0;
        assert(s05ComputeOctvbBoost(S05IntelGen::AdlRplRkl, trl, trl, {}, badReq).error == -EINVAL);
        badReq.bclkMhz = kNan;
        assert(s05ComputeOctvbBoost(S05IntelGen::ArrowLake, trl, trl, {}, badReq).error == -EINVAL);
        badReq.bclkMhz = 1e-300;
        assert(s05ComputeOctvbBoost(S05IntelGen::NovaLake, trl, trl, {}, badReq).error == -EINVAL);
        badReq.bclkMhz = 100.0;
        badReq.targetMhz = 1e30;
        assert(s05ComputeOctvbBoost(S05IntelGen::AdlRplRkl, trl, trl, {}, badReq).error == -EINVAL);
        assert(s05ComputeOctvbBoost(S05IntelGen::ArrowLake, trl, trl, {}, badReq).error == -EINVAL);
        assert(s05ComputeOctvbBoost(S05IntelGen::NovaLake, trl, trl, {}, badReq).error == -EINVAL);
        badReq.targetMhz = kNan;
        assert(s05ComputeOctvbBoost(S05IntelGen::NovaLake, trl, trl, {}, badReq).error == -EINVAL);
        badReq.targetMhz = kInf;
        assert(s05ComputeOctvbBoost(S05IntelGen::NovaLake, trl, trl, {}, badReq).error == -EINVAL);
        badReq.targetMhz = 6100.0;
        assert(s05ComputeOctvbBoost(S05IntelGen::NovaLake, trl, trl, {1e30}, badReq).error == -EINVAL);
        assert(s05ComputeOctvbBoost(S05IntelGen::NovaLake, trl, trl, {kNan}, badReq).error == -EINVAL);

        // JSON capture decoders reject huge target_mhz / bclk_mhz / ac_ll_mohm cleanly
        assert(runActionDirect("z790", "s05-octvb3-apply", 0x8086u,
                               "{\"boost_action\":\"until_mhz\",\"bclk_mhz\":1e30,\"target_mhz\":6000}").error == -EINVAL);
        assert(runActionDirect("arl", "s05-octvb4-apply", 0x8086u,
                               "{\"boost_action\":\"until_mhz\",\"trl_ratios\":[55],\"target_mhz\":1e30}").error == -EINVAL);
        assert(runActionDirect("nvl", "s05-octvb5-apply", 0x8086u,
                               "{\"boost_action\":\"until_mhz\",\"trl_ratios_cu\":[55],\"target_mhz\":1e30}").error == -EINVAL);
        assert(runActionDirect("global", "s05-vf-trace-poll", 0x8086u,
                               "{\"gen\":\"z790\",\"bclk_mhz\":1e30,\"can_start\":true,"
                               "\"samples\":[{\"msr198_lo\":\"0x00003200\",\"msr198_hi\":\"0x00002000\"}]}").error == -EINVAL);
        assert(runActionDirect("z790", "s05-target-diesense-propose", 0x8086u,
                               "{\"vf_points\":[{\"point_index\":1,\"ratio\":55,\"offset_mv\":0}],"
                               "\"llc_level\":4,\"ac_ll_mohm\":1e30,\"dc_ll_mohm\":0.5,"
                               "\"selected_row\":0,\"target_diesense_mv\":1280}").error == -EINVAL);

        // s05ComputeDieSenseProposal rejects huge/NaN AC/DC loadline directly
        std::vector<VfPointEntry> pts;
        pts.push_back(makeVfPoint(1, 55, 0, 55u));
        std::vector<DieSenseProposalRow> prop;
        assert(s05ComputeDieSenseProposal(pts, 4, 1e30, 0.5, 0, 1280, prop) == -EINVAL);
        assert(s05ComputeDieSenseProposal(pts, 4, kNan, 0.5, 0, 1280, prop) == -EINVAL);

        // s05RunVfCurveSweep & s05PollVfTraceSample safely normalize tiny 1e-300 / NaN / 1e30 BCLK to 100.0
        MockS05Bus bus;
        bus.msrs[{0u, 0x1ADu}] = 0x3232323232323232ULL;
        bus.msrs[{0u, 0x196u}] = (480u << 16) | 300u;
        bus.pll196ByRatio[50] = (480u << 16) | 300u;
        VfCurveSample ts;
        assert(s05PollVfTraceSample(bus, S05IntelGen::NovaLake, 0u, 1e-300, ts) == 0);
        assert(ts.freqMhz == 5001 && ts.ratio == 50 && ts.voltMv == 1200);
        assert(s05PollVfTraceSample(bus, S05IntelGen::NovaLake, 0u, kNan, ts) == 0 && ts.ratio == 50);
        assert(s05PollVfTraceSample(bus, S05IntelGen::NovaLake, 0u, 1e30, ts) == 0 && ts.ratio == 50);

        VfCurveSweepConfig tinyCfg;
        tinyCfg.gen = S05IntelGen::ArrowLake;
        tinyCfg.perCoreMode = false;
        tinyCfg.includeRing = false;
        tinyCfg.bclkMhz = 1e-300;
        tinyCfg.sweepRatios = {50};
        VfCurveSweepResult tinyRes = s05RunVfCurveSweep(bus, tinyCfg);
        assert(tinyRes.error == 0 && tinyRes.bigSamples.size() == 1u && tinyRes.bigSamples[0].ratio == 50);
    }
    // R10 Wave 2 Regressions: D09-R10-01, D09-R10-02, BUG-LS-CPU-01, D09-R10-03/04/05, F-03, F-10, SA-07, SA-08
    {
        // SA-07: s05ElfInvertBits unsigned shift edge values (including INT_MAX, zero UB)
        assert(s05ElfInvertBits(std::numeric_limits<int>::max()) == 0);
        assert(s05ElfInvertBits(0x40000000) == 0x3fffffff);

        // BUG-LS-CPU-01: +1000 mV (ElfRoundingWithSub1) & +999 mV (ElfRoundingWithCallerP1) -> 0x7fe00000
        std::uint32_t lo = 0u;
        assert(s05EncodeVfOffsetLo32(1000, VfCodecVariant::ElfRoundingWithSub1, lo) == 0);
        assert(lo == 0x7fe00000u);
        assert(s05EncodeVfOffsetLo32(999, VfCodecVariant::ElfRoundingWithCallerP1, lo) == 0);
        assert(lo == 0x7fe00000u);
        assert(s05EncodeVfOffsetLo32(-1000, VfCodecVariant::ElfRoundingWithSub1, lo) == 0);
        assert(lo == 0x80000000u);

        // D09-R10-01: ARL OCTVB TRL 0-based indexing across boost, write, and read (slot 0 reachable!)
        {
            OctvbBoostRequest req;
            req.kind = OctvbBoostRequest::Kind::Plus1;
            req.bclkMhz = 100.0;
            const OctvbBoostPlan arlPlan = s05ComputeOctvbBoost(
                S05IntelGen::ArrowLake, {55, 54, 52}, {55, 54, 52}, {}, req);
            assert(arlPlan.error == 0 && arlPlan.entries.size() == 3u);
            assert(arlPlan.entries[0].index == 0);
            assert(arlPlan.entries[1].index == 1);
            assert(arlPlan.entries[2].index == 2);

            MockS05Bus arlBus;
            arlBus.mockIsArl = true;
            arlBus.msrs[{0u, 0x1ADu}] = 0x3232323232343638ULL;
            assert(s05WriteOctvb(arlBus, S05IntelGen::ArrowLake, 0, 0, {}, arlPlan.entries,
                                 S05ExecutionMode::SafeHardwareWrite) == 0);
            assert(arlBus.ocmbWrites.size() == 6u);
            assert(arlBus.ocmbWrites[0].cmdHi == 0x80000125u); // Slot 0 Temp A!
            assert(arlBus.ocmbWrites[1].cmdHi == 0x80001125u); // Slot 0 Temp B!
            assert(arlBus.ocmbWrites[2].cmdHi == (0x80000125u | (1u << 16)));
            assert(arlBus.ocmbWrites[3].cmdHi == (0x80001125u | (1u << 16)));

            // Verify e.index < 0 falls back to 0-based i
            std::vector<OctvbEntry> negIdxRows(1u);
            negIdxRows[0].index = -1;
            negIdxRows[0].tempA = 77;
            negIdxRows[0].binsA = 1;
            negIdxRows[0].tempB = 99;
            negIdxRows[0].binsB = 1;
            arlBus.ocmbWrites.clear();
            assert(s05WriteOctvb(arlBus, S05IntelGen::ArrowLake, 0, 0, {}, negIdxRows,
                                 S05ExecutionMode::SafeHardwareWrite) == 0);
            assert(arlBus.ocmbWrites[0].cmdHi == 0x80000125u);

            // Readback starts at slot 0 (0x80000124 / 0x80001124)
            arlBus.ocmbWrites.clear();
            std::vector<OctvbEntry> rb;
            assert(s05ReadOctvb(arlBus, S05IntelGen::ArrowLake, 0, 0, {}, rb) == 0);
            assert(rb.size() == 3u);
            assert(arlBus.ocmbWrites[0].cmdHi == 0x80000124u);
            assert(arlBus.ocmbWrites[1].cmdHi == 0x80001124u);
            assert(rb[0].index == 0 && rb[0].tempA == 77 && rb[0].ratio == 0x38);
            assert(rb[1].index == 1 && rb[1].ratio == 0x36);
        }

        // D09-R10-02: ADL/RPL/RKL per-core Core 0 read sends 0x80000024 (NOT 0x80000124!)
        {
            MockS05Bus adlBus;
            // Seed distinct values for TRL-1C (0x80000124) vs Core 0 (0x80000024) vs Core 1 (0x80010024)
            adlBus.legacyOctvb[(0u << 8) | 1u] = (2u << 24) | (99u << 16) | (88u << 8) | 2u; // TRL 1C
            adlBus.legacyOctvb[(0u << 8) | 0u] = (1u << 24) | (91u << 16) | (73u << 8) | 1u; // Core 0
            adlBus.legacyOctvb[(1u << 8) | 0u] = (1u << 24) | (92u << 16) | (74u << 8) | 1u; // Core 1

            std::vector<OctvbEntry> c0;
            assert(s05ReadOctvb(adlBus, S05IntelGen::AdlRplRkl, 1, 0, {}, c0) == 0);
            assert(adlBus.ocmbWrites.size() == 1u && adlBus.ocmbWrites[0].cmdHi == 0x80000024u);
            assert(c0.size() == 1u && c0[0].index == 0 && c0[0].tempA == 73 && c0[0].tempB == 91);

            adlBus.ocmbWrites.clear();
            c0[0].tempA = 79;
            assert(s05WriteOctvb(adlBus, S05IntelGen::AdlRplRkl, 1, 0, {}, c0) == 0);
            assert(adlBus.ocmbWrites[0].cmdHi == 0x80000025u);
            assert(s05ReadOctvb(adlBus, S05IntelGen::AdlRplRkl, 1, 0, {}, c0) == 0);
            assert(c0[0].tempA == 79);

            adlBus.ocmbWrites.clear();
            std::vector<OctvbEntry> c1;
            assert(s05ReadOctvb(adlBus, S05IntelGen::AdlRplRkl, 2, 0, {}, c1) == 0);
            assert(adlBus.ocmbWrites[0].cmdHi == 0x80010024u);
            assert(c1.size() == 1u && c1[0].index == 1 && c1[0].tempA == 74);
        }

        // D09-R10-03 & F-10: DieSense TRL activePcores, monotonicity clamp, between-VF-point interpolation, F-10 guards
        {
            std::vector<VfPointEntry> pts;
            pts.push_back(makeVfPoint(1, 45, 0, 45u));
            pts.push_back(makeVfPoint(2, 50, 0, 50u));
            pts.push_back(makeVfPoint(3, 55, 0, 55u));
            pts.push_back(makeVfPoint(4, 60, 0, 60u));

            // 1. TRL activePcores lookup: ratio 60 -> 1 active core, 55 -> 2 cores, 50 -> 8 cores
            DieSenseModelParams trlModel;
            trlModel.trlRatios = {60, 55, 53, 53, 52, 52, 50, 50};
            std::vector<DieSenseProposalRow> trlProp;
            assert(s05ComputeDieSenseProposal(pts, 4, 0.5, 0.98, 3, 1300, trlProp, &trlModel) == 0);
            const double exp60_1c = s05ComputeDieSenseLoadCurrentA({6000.0, 4300.0, 1.0, 16.0, 1.0, 125.0});
            const double exp55_2c = s05ComputeDieSenseLoadCurrentA({5500.0, 4300.0, 2.0, 16.0, 1.0, 125.0});
            const double exp50_8c = s05ComputeDieSenseLoadCurrentA({5000.0, 4300.0, 8.0, 16.0, 1.0, 125.0});
            assert(approxEq(trlProp[3].loadCurrentA, exp60_1c, 1e-9));
            assert(approxEq(trlProp[2].loadCurrentA, exp55_2c, 1e-9));
            assert(approxEq(trlProp[1].loadCurrentA, exp50_8c, 1e-9));

            // 2. Downward monotonicity clamp: pull row 3 (60x, base=1410) down to 1050 mV -> clamps rows 1 & 2!
            DieSenseModelParams monoModel;
            monoModel.baseVidsMv = {1100.0, 1190.0, 1295.0, 1410.0};
            std::vector<DieSenseProposalRow> downProp;
            assert(s05ComputeDieSenseProposal(pts, 4, 0.98, 0.98, 3, 1050, downProp, &monoModel) == 0);
            for (std::size_t i = 0; i + 1u < downProp.size(); ++i) {
                const double vA = monoModel.baseVidsMv[i] + downProp[i].proposedOffsetMv;
                const double vB = monoModel.baseVidsMv[i + 1u] + downProp[i + 1u].proposedOffsetMv;
                assert(vA <= vB + 1e-6);
            }
            assert(downProp[2].proposedOffsetMv < 0 && downProp[1].proposedOffsetMv < 0);

            // 3. Upward monotonicity clamp: push row 1 (50x, base=1190) up to 1450 mV -> raises rows 2 & 3!
            std::vector<DieSenseProposalRow> upProp;
            assert(s05ComputeDieSenseProposal(pts, 4, 0.98, 0.98, 1, 1450, upProp, &monoModel) == 0);
            for (std::size_t i = 0; i + 1u < upProp.size(); ++i) {
                const double vA = monoModel.baseVidsMv[i] + upProp[i].proposedOffsetMv;
                const double vB = monoModel.baseVidsMv[i + 1u] + upProp[i + 1u].proposedOffsetMv;
                assert(vA <= vB + 1e-6);
            }
            assert(upProp[2].proposedOffsetMv > 0 && upProp[3].proposedOffsetMv > 0);

            // 4. Between-VF-point inverse interpolation (5250 MHz strictly between 5000 and 5500 MHz)
            // acLl == vrmLl (0.98) so netLlDelta == 0 -> targetVid == targetDieSenseMv
            DieSenseModelParams interpModel = monoModel;
            interpModel.targetFreqMhz = 5250.0; // midpoint between 5000 (v0=1190) and 5500 (v1=1295)
            std::vector<DieSenseProposalRow> interpUp;
            assert(s05ComputeDieSenseProposal(pts, 4, 0.98, 0.98, 1, 1260, interpUp, &interpModel) == 0);
            // vt=1260 > v0=1190 -> v1_new = 1190 + 2*(1260-1190) = 1330 -> offset[2] = +35!
            assert(interpUp[2].proposedOffsetMv == 35);
            assert(interpUp[1].proposedOffsetMv == 0);

            std::vector<DieSenseProposalRow> interpDown;
            assert(s05ComputeDieSenseProposal(pts, 4, 0.98, 0.98, 1, 1150, interpDown, &interpModel) == 0);
            // vt=1150 < v0=1190 and < v1=1295 -> v0_new = 1295 - 2*(1295-1150) = 1005 -> offset[1] = -185, row 0 clamped <= 1005!
            assert(interpDown[1].proposedOffsetMv == -185);
            assert(monoModel.baseVidsMv[0] + interpDown[0].proposedOffsetMv <= 1005.0 + 1e-6);

            // 5. F-10: overflowing loadCurrentWeights (+Inf / -Inf) -> -ERANGE; non-finite fusedVfCurve -> -EINVAL
            DieSenseModelParams infWeights;
            infWeights.loadCurrentWeights = {1e308, 1e308};
            std::vector<DieSenseProposalRow> badOut;
            assert(s05ComputeDieSenseProposal(pts, 4, 0.5, 0.98, 1, 1250, badOut, &infWeights) == -ERANGE);
            infWeights.loadCurrentWeights = {-1e308, -1e308};
            assert(s05ComputeDieSenseProposal(pts, 4, 0.5, 0.98, 1, 1250, badOut, &infWeights) == -ERANGE);

            DieSenseModelParams badCurve;
            badCurve.fusedVfCurve = {{5000.0, std::numeric_limits<double>::quiet_NaN()}};
            assert(s05ComputeDieSenseProposal(pts, 4, 0.5, 0.98, 1, 1250, badOut, &badCurve) == -EINVAL);
        }

        // D09-R10-04: VF Curve sweep multi-gen HW sequences (Atom E-core + NVL Set_OcTurboRatioLimits(isEcore=true),
        // NVL Ring set_ufs_min_max_ratio, non-target 0x22 parking, NVL 8x/4x averaging, 0x198 fallback, useNvlAdc)
        {
            // (a) NVL Big (8x avg + ADC), Ring (UFS RMW CU0+CU1 preserving [63:16]), Atom (E-core CPU 8 + 4x avg + isEcore=true)
            MockS05Bus nvlBus;
            nvlBus.pciHost[0xe8u] = (1u << 29);
            nvlBus.msrs[{0u, 0x194u}] = 0u;
            nvlBus.msrs[{0u, 0x620u}] = 0xABCD000000001818ULL;
            nvlBus.msrs[{4u, 0x620u}] = 0x1234000000001818ULL;
            for (std::uint32_t cu = 0u; cu < 2u; ++cu) {
                for (std::uint32_t s = 0u; s < 8u; ++s) {
                    nvlBus.nvlTurboLimits[(0u << 16) | (cu << 8) | s] = ((s + 1u) << 8) | (55u - s);
                    nvlBus.nvlTurboLimits[(1u << 16) | (cu << 8) | s] = ((s + 1u) << 8) | (42u - s);
                }
            }
            // Feed 8 varying Big samples (mean = 1235 mV) + 4 varying Atom samples (mean = 1040 mV)
            // Note: raw196 = ((mv / 2.5) << 16) | (freq / 16.67)
            for (int k = 0; k < 8; ++k) {
                const std::uint64_t vid = static_cast<std::uint64_t>(480 + k * 4); // 1200,1210,...,1270 -> mean 1235
                nvlBus.pll196Sequence.push_back((vid << 16) | 300u);
            }
            for (int k = 0; k < 4; ++k) {
                const std::uint64_t vid = static_cast<std::uint64_t>(410 + k * 4); // 1025,1035,1045,1055 -> mean 1040
                nvlBus.pll196Sequence.push_back((vid << 16) | 240u);
            }
            nvlBus.ring621ByRatio[40] = (static_cast<std::uint64_t>(8192u) << 16) | 40u;

            VfCurveSweepConfig nvlCfg;
            nvlCfg.gen = S05IntelGen::NovaLake;
            nvlCfg.perCoreMode = false;
            nvlCfg.includeRing = true;
            nvlCfg.includeAtom = true;
            nvlCfg.numComputeUnits = 2;
            nvlCfg.ringCpuCu0 = 0u;
            nvlCfg.ringCpuCu1 = 4u;
            nvlCfg.atomSampleCpu = 8u;
            nvlCfg.sweepRatios = {40};
            VfCurveSweepResult nvlRes = s05RunVfCurveSweep(nvlBus, nvlCfg);
            assert(nvlRes.error == 0 && nvlRes.turboLimitsRestored);
            assert(nvlRes.bigSamples.size() == 1u && nvlRes.bigSamples[0].voltMv == 1235);
            assert(nvlRes.atomSamples.size() == 1u && nvlRes.atomSamples[0].voltMv == 1040);
            assert(nvlBus.msr199WritesByCpu.count(8u) == 1u); // Atom swept CPU 8, NOT CPU 0!
            // Verify Set_OcTurboRatioLimits(isEcore=true) was called during Atom sweep!
            bool sawNvlEcoreSet = false;
            for (std::size_t wi = 0; wi < nvlBus.ocmbWrites.size(); ++wi) {
                if ((nvlBus.ocmbWrites[wi].cmdHi & 0xffu) == 0x2bu &&
                    (nvlBus.ocmbWrites[wi].cmdHi & (1u << 26)) != 0u &&
                    (nvlBus.ocmbWrites[wi].dataLo & 0xffu) == 40u) {
                    sawNvlEcoreSet = true;
                    break;
                }
            }
            assert(sawNvlEcoreSet);
            // Verify UFS MSR 0x620 upper bits [63:16] preserved on both CU0 & CU1 after restore!
            assert((nvlBus.msrs[std::make_pair(0u, 0x620u)] >> 16) == 0xABCD00000000ULL);
            assert((nvlBus.msrs[std::make_pair(4u, 0x620u)] >> 16) == 0x123400000000ULL);

            // (b) NVL cfg.useNvlAdc + MSR 0x198 zero-freq fallback with granularMinusCents
            nvlBus.pll196Sequence.clear();
            nvlBus.pll196SeqIdx = 0u;
            nvlBus.pll196ByRatio[50] = 0u; // Zero PLL freq triggers 0x198 fallback!
            nvlBus.perfStatusByRatio[50] = (static_cast<std::uint64_t>(9830u) << 32) | (50u << 8);
            nvlCfg.perCoreMode = true;
            nvlCfg.coreIds = {0};
            nvlCfg.sweepRatios = {50};
            nvlCfg.granularMinusCents = {50.0}; // 50.0 - 0.50 = 49.5x -> 4950 MHz!
            nvlCfg.useNvlAdc = true;
            int adcCalls = 0;
            nvlCfg.nvlAdcReader = [&](unsigned, int &mvOut) -> int {
                ++adcCalls;
                mvOut = 1315;
                return 0;
            };
            VfCurveSweepResult fbRes = s05RunVfCurveSweep(nvlBus, nvlCfg);
            assert(fbRes.error == 0 && adcCalls == 1);
            assert(fbRes.perCoreSamples.size() == 1u);
            assert(fbRes.perCoreSamples[0].freqMhz == 4950 && fbRes.perCoreSamples[0].voltMv == 1315);

            // (c) Non-NVL Ring sweep Wr_Ratio_cache (0x80000210/0x80000211 RMW) + bounded Read_Ring_Ratio poll
            MockS05Bus adlBus;
            adlBus.enableCache210 = true;
            adlBus.ocmbCache210 = 0x00123420u;
            adlBus.msrs[{0u, 0x1ADu}] = 0x3535353535353535ULL;
            adlBus.msrs[{0u, 0x620u}] = 0x00FF000000002020ULL;
            adlBus.perfStatusByRatio[44] = (static_cast<std::uint64_t>(9830u) << 32) | (44u << 8);
            adlBus.ring621PollSeq = {
                (static_cast<std::uint64_t>(8192u) << 16) | 40u, // settling poll 1: still 40
                (static_cast<std::uint64_t>(8600u) << 16) | 44u  // settling poll 2: reached 44!
            };
            VfCurveSweepConfig ringCfg;
            ringCfg.gen = S05IntelGen::AdlRplRkl;
            ringCfg.perCoreMode = false;
            ringCfg.includeRing = true;
            ringCfg.includeAtom = false;
            ringCfg.sweepRatios = {44};
            VfCurveSweepResult ringRes = s05RunVfCurveSweep(adlBus, ringCfg);
            assert(ringRes.error == 0 && ringRes.ringSamples.size() == 1u);
            assert(ringRes.ringSamples[0].ratio == 44);
            assert(adlBus.ocmbCache210 == 0x0012342cu); // 44 = 0x2c, upper bits 0x001234 preserved!
            assert(adlBus.ring621PollIdx == 2u);       // Polled until settled!

            // (d) Per-core sweep non-target core parking (0x22 = 34x) + restore
            adlBus.ocmbWrites.clear();
            adlBus.perCoreRatioLimits[{0u, 0u}] = 0x00005537u; // Core 0 orig ratio = 0x37 (55)
            adlBus.perCoreRatioLimits[{2u, 0u}] = 0x00005536u; // Core 2 orig ratio = 0x36 (54)
            VfCurveSweepConfig parkCfg;
            parkCfg.gen = S05IntelGen::AdlRplRkl;
            parkCfg.perCoreMode = true;
            parkCfg.coreIds = {0};
            parkCfg.pcoreCpus = {0u, 2u};
            parkCfg.sweepRatios = {44};
            VfCurveSweepResult parkRes = s05RunVfCurveSweep(adlBus, parkCfg);
            assert(parkRes.error == 0 && parkRes.turboLimitsRestored);
            bool sawParkCore2 = false;
            for (std::size_t wi = 0; wi < adlBus.ocmbWrites.size(); ++wi) {
                if (adlBus.ocmbWrites[wi].cpu == 2u &&
                    adlBus.ocmbWrites[wi].cmdHi == 0x8000001du &&
                    (adlBus.ocmbWrites[wi].dataLo & 0xffu) == 0x22u) {
                    sawParkCore2 = true;
                    break;
                }
            }
            assert(sawParkCore2);
            // Restored after sweep!
            assert((adlBus.perCoreRatioLimits[std::make_pair(0u, 0u)] & 0xffu) == 0x37u);
            assert((adlBus.perCoreRatioLimits[std::make_pair(2u, 0u)] & 0xffu) == 0x36u);
        }

        // D09-R10-05: s05WritePerCoreRatioLimits helper (ADL & NVL)
        {
            MockS05Bus pcBus;
            pcBus.perCoreRatioLimits[std::make_pair(0u, 0x10u)] = 0x00AA0030u;
            assert(s05WritePerCoreRatioLimits(pcBus, S05IntelGen::NovaLake, 0, {0x10u}, {58}) == 0);
            assert(pcBus.perCoreRatioLimits[std::make_pair(0u, 0x10u)] == 0x00AA003Au);
            assert(pcBus.ocmbWrites.back().cmdHi == (0x8000001du | (0x10u << 13)));
        }

        // F-03: Embedded NUL bytes and hex-float strings rejected in S05 edit parsers
        {
            const std::string oct5Json =
                "{\"compute_unit\":0,\"selector_idx\":0,\"bclk_mhz\":100.0,"
                "\"boost_action\":\"until_mhz\",\"target_mhz\":6100.0,"
                "\"trl_ratios_cu\":[56,56],\"percore_ratios\":[56,56]}";
            const std::map<std::string, std::string> nulDouble = {
                {"target_mhz", std::string("6200\0EVIL", 9)}
            };
            assert(runActionDirect("nvl", "s05-octvb5-apply", 0x8086u, oct5Json, &nulDouble).error == -EINVAL);
            const std::map<std::string, std::string> hexFloat = {{"target_mhz", "0x1.8p+12"}};
            assert(runActionDirect("nvl", "s05-octvb5-apply", 0x8086u, oct5Json, &hexFloat).error == -EINVAL);

            const std::string vfJson =
                "{\"raw_lo32_list\":[\"0x00000032\"],\"selected_row\":0,\"offset_mv\":0}";
            const std::map<std::string, std::string> nulInt = {
                {"offset_mv", std::string("-25\0EVIL", 8)}
            };
            assert(runActionDirect("z790", "s05-vfpoints-core-apply", 0x8086u, vfJson, &nulInt).error == -EINVAL);
        }

        // SA-08: ~TurboRestoreGuard swallows exceptions thrown during restore without std::terminate
        {
            class ThrowingRestoreBus final : public R8LowLevelBus {
            public:
                MockClock clk;
                bool throwOnWrite = false;
                int checkpoint() const override { return 0; }
                R8Clock &clock() override { return clk; }
                int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0u; return 0; }
                int ioWrite(std::uint16_t, int, std::uint32_t) override { return 0; }
                int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0u; return 0; }
                int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }
                int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0u; return 0; }
                int memWrite(std::uint64_t, int, std::uint64_t) override { return 0; }
                int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override { out = 0u; return 0; }
                int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { return 0; }
                CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { return CpuIdReply{}; }
                int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override {
                    out = 0x3232323232323232ULL;
                    return 0;
                }
                int msrWrite(unsigned, std::uint32_t reg, std::uint64_t) override {
                    if (throwOnWrite && reg == 0x1ADu) {
                        throw std::runtime_error("simulated bus throw in destructor");
                    }
                    if (reg == 0x199u) {
                        throwOnWrite = true;
                        return -EIO; // Trigger early return into ~TurboRestoreGuard!
                    }
                    return 0;
                }
            };
            ThrowingRestoreBus tbus;
            VfCurveSweepConfig tcfg;
            tcfg.gen = S05IntelGen::AdlRplRkl;
            tcfg.includeRing = false;
            tcfg.includeAtom = false;
            tcfg.sweepRatios = {50};
            const VfCurveSweepResult tres = s05RunVfCurveSweep(tbus, tcfg);
            assert(tres.error == -EIO); // Returned cleanly without terminating!
        }
    }
}

void testNonIntelHostEnodevGuards() {
    MockS05Bus amd;
    amd.setAuthenticAmd();
    amd.pciHost[0xe8u] = (1u << 29);
    amd.msrs[{0u, 0x194u}] = 0u;
    amd.msrs[{0u, 0x195u}] = 0x18u;
    amd.msrs[{0u, 0x1ADu}] = 0x3535353535353535ULL;
    amd.msrs[{0u, 0x196u}] = (480ULL << 16) | 300ULL;
    amd.msrs[{0u, 0x198u}] = (static_cast<std::uint64_t>(9830u) << 32) | (50u << 8);
    amd.mmio[0xfed15f60ULL] = 100000u;

    // 1. Direct OCMB / PCode / BCLK / PLL / NVL TRL / UFS / Per-Core entry points
    assert(s05OcmbTransfer(amd, 0u, 0x80000124u, 0u, true).error == -ENODEV);
    std::uint32_t pcodeVal = 0xdeadbeefu;
    assert(s05PcodeMailboxRead(amd, 0x80000118u, pcodeVal) == -ENODEV);
    bool octvbSup = true;
    assert(s05ReadOctvbSupport(amd, octvbSup) == -ENODEV);
    assert(s05SetTvbClip(amd, true) == -ENODEV);
    assert(s05SetRingDownbinDisable(amd, true) == -ENODEV);
    assert(s05SetVoltOptDisable(amd, true) == -ENODEV);
    assert(s05SetPerCoreOverride(amd, true) == -ENODEV);

    double bclk = 0.0;
    assert(s05ReadIntelBclkOcmb(amd, bclk, S05ExecutionMode::SafeHardwareWrite) == -ENODEV);
    assert(s05ReadIntelBclkOcmb(amd, bclk, S05ExecutionMode::FaithfulElfReplay) == -ENODEV);
    assert(s05ReadIntelSocBclk(amd, 0xfed10000ULL, bclk) == -ENODEV);

    double acLl = 0.0;
    double dcLl = 0.0;
    assert(s05ReadAcDcLoadlineMohm(amd, acLl, dcLl) == -ENODEV);

    double fMhz = 0.0;
    int vMv = 0;
    assert(s05ReadCorePllRatioVoltage(amd, 0u, fMhz, vMv) == -ENODEV);

    std::vector<int> nvlR;
    std::vector<int> nvlC;
    assert(s05GetNvlOcTurboRatioLimits(amd, false, 0, nvlR, nvlC) == -ENODEV);
    assert(s05SetNvlOcTurboRatioLimits(amd, false, 0, std::vector<int>(8u, 55), std::vector<int>(8u, 1)) == -ENODEV);
    assert(s05SetNvlUfsMinMaxRatio(amd, 0u, 30, 45) == -ENODEV);
    assert(s05WritePerCoreRatioLimits(amd, S05IntelGen::AdlRplRkl, 0, {0u}, {55}) == -ENODEV);
    assert(s05WritePerCoreRatioLimits(amd, S05IntelGen::NovaLake, 0, {0x10u}, {55}) == -ENODEV);

    // 2. OCTVB read/write across all 4 Intel generations (must NOT touch MSR 0x1AD!)
    std::vector<OctvbEntry> octOut;
    assert(s05ReadOctvb(amd, S05IntelGen::LegacyCml, 0, 0, {}, octOut) == -ENODEV);
    assert(s05ReadOctvb(amd, S05IntelGen::AdlRplRkl, 0, 0, {}, octOut) == -ENODEV);
    assert(s05ReadOctvb(amd, S05IntelGen::ArrowLake, 0, 0, {}, octOut) == -ENODEV);
    assert(s05ReadOctvb(amd, S05IntelGen::NovaLake, 0, 0, {0x10u}, octOut) == -ENODEV);

    OctvbEntry sampleRow;
    sampleRow.index = 1;
    sampleRow.tempA = 70;
    sampleRow.binsA = 1;
    sampleRow.tempB = 90;
    sampleRow.binsB = 1;
    assert(s05WriteOctvb(amd, S05IntelGen::AdlRplRkl, 0, 0, {}, {sampleRow}) == -ENODEV);
    assert(s05WriteOctvb(amd, S05IntelGen::NovaLake, 0, 0, {0x10u}, {sampleRow}) == -ENODEV);
    assert(s05WriteOctvbArlGlobal2(amd, true, {0u}, 70, 90, {1}, {1}) == -ENODEV);

    // 3. OC Gate (both Safe & Faithful must refuse with ok=false, -ENODEV text, and 0 MSR reads!)
    const OcGateStatus gSafe = s05ReadOcGate(amd, (1u << 29), S05ExecutionMode::SafeHardwareWrite);
    assert(!gSafe.ok && gSafe.ocLock && !gSafe.ocEnable && !gSafe.ocOptIn);
    assert(gSafe.warningText.find("-ENODEV") != std::string::npos);
    assert(gSafe.warningText.find("AuthenticAMD") != std::string::npos);
    const OcGateStatus gFaith = s05ReadOcGate(amd, (1u << 29), S05ExecutionMode::FaithfulElfReplay);
    assert(!gFaith.ok && gFaith.warningText.find("-ENODEV") != std::string::npos);

    // 4. VF Points read/write & telemetry
    std::vector<VfPointEntry> vfOut;
    assert(s05ReadVfPoints(amd, S05IntelGen::AdlRplRkl, 0, 0, false, {}, vfOut) == -ENODEV);
    assert(s05ReadVfPoints(amd, S05IntelGen::NovaLake, 2, 0, false, {0x10u}, vfOut) == -ENODEV);
    assert(s05WriteVfPointOffset(amd, S05IntelGen::AdlRplRkl, 0, 0, false, 0, -25, {}) == -ENODEV);
    assert(s05WriteVfPointOffset(amd, S05IntelGen::NovaLake, 2, 0, false, 0, -25, {0x10u}) == -ENODEV);
    assert(s05WriteVfPointOffsetRingLegacy(amd, S05IntelGen::NovaLake, 0, -25, 0x10u) == -ENODEV);
    bool used196 = false;
    assert(s05ReadVfUpdateTelemetry(amd, S05IntelGen::AdlRplRkl, 0u, false, 0, fMhz, vMv, used196) == -ENODEV);
    assert(s05ReadVfUpdateTelemetry(amd, S05IntelGen::NovaLake, 0u, false, 0, fMhz, vMv, used196) == -ENODEV);

    // 5. VF Curve sweep (ADL & NVL) and VF Trace (poll & session, incl. Faithful !canStart 0-delay)
    VfCurveSweepConfig adlCfg;
    adlCfg.gen = S05IntelGen::AdlRplRkl;
    adlCfg.sweepRatios = {48, 50};
    const VfCurveSweepResult adlSweep = s05RunVfCurveSweep(amd, adlCfg);
    assert(adlSweep.error == -ENODEV && !adlSweep.turboLimitsRestored);

    VfCurveSweepConfig nvlCfg;
    nvlCfg.gen = S05IntelGen::NovaLake;
    nvlCfg.sweepRatios = {48, 50};
    const VfCurveSweepResult nvlSweep = s05RunVfCurveSweep(amd, nvlCfg);
    assert(nvlSweep.error == -ENODEV && !nvlSweep.turboLimitsRestored);

    VfCurveSample trSample;
    assert(s05PollVfTraceSample(amd, S05IntelGen::AdlRplRkl, 0u, 100.0, trSample) == -ENODEV);
    assert(s05PollVfTraceSample(amd, S05IntelGen::NovaLake, 0u, 100.0, trSample) == -ENODEV);

    S05VfTraceSession trSess(S05IntelGen::NovaLake, 0u, 100.0, S05ExecutionMode::FaithfulElfReplay);
    assert(trSess.step(amd, trSample) == -ENODEV);
    assert(!trSess.isRunning() && amd.clk.totalDelayUs == 0u);

    // CRITICAL INVARIANT: ZERO MSR/MMIO/PCI/IO/EC ops on AuthenticAMD!
    assert(amd.nonCpuidHwOps == 0u);
    assert(amd.ocmbWrites.empty());
    assert(amd.cpuidCalls > 0u);

    // Positive control: GenuineIntel CPUID continues to pass cleanly
    MockS05Bus intel;
    intel.setGenuineIntel();
    intel.msrs[{0u, 0x194u}] = 0u;
    intel.msrs[{0u, 0x195u}] = 0x18u;
    intel.msrs[{0u, 0x196u}] = (480ULL << 16) | 300ULL;
    assert(s05ReadOcGate(intel, (1u << 29)).ok);
    assert(s05PollVfTraceSample(intel, S05IntelGen::NovaLake, 0u, 100.0, trSample) == 0);
    assert(trSample.voltMv == 1200 && intel.nonCpuidHwOps > 0u);
}

void testSprWsAutoDetectOcGateAndVfDiag() {
    // 1. Enum stability: existing 0..3 never shift, SprHedt appended at index 4
    assert(static_cast<int>(S05IntelGen::LegacyCml) == 0);
    assert(static_cast<int>(S05IntelGen::AdlRplRkl) == 1);
    assert(static_cast<int>(S05IntelGen::ArrowLake) == 2);
    assert(static_cast<int>(S05IntelGen::NovaLake) == 3);
    assert(static_cast<int>(S05IntelGen::SprHedt) == 4);

    // 2. s05DetectIntelHost: CPUID leaf 1 first (0 PCI ops on known models & unpopulated mocks!)
    {
        MockS05Bus bus;
        bus.setGenuineIntel();
        S05HostInfo info;
        assert(s05DetectIntelHost(bus, info) == 0);
        assert(!info.detected && info.hasClientHostBridgeCapid0b && info.platformTag == "unknown");
        assert(bus.pciReadCount == 0u);

        // SPR-WS 06_8F (Xeon w7-2595X stepping 8 = 0x000806F8)
        bus.setCpuidLeaf1Eax(0x000806F8u);
        assert(s05DetectIntelHost(bus, info) == 0);
        assert(info.detected && info.detectedGen == S05IntelGen::SprHedt);
        assert(info.isServerHedt && !info.hasClientHostBridgeCapid0b && info.platformTag == "spr-ws");
        assert(info.cpuFamily == 0x06u && info.cpuModel == 0x8Fu && info.cpuStepping == 0x8u);
        assert(bus.pciReadCount == 0u);

        // EMR 06_CF & GNR-SP 06_AD/06_AE
        bus.setCpuidLeaf1Eax(0x000C06F1u);
        assert(s05DetectIntelHost(bus, info) == 0 && info.detectedGen == S05IntelGen::SprHedt &&
               !info.hasClientHostBridgeCapid0b && info.platformTag == "emr" && bus.pciReadCount == 0u);
        bus.setCpuidLeaf1Eax(0x000A06D1u);
        assert(s05DetectIntelHost(bus, info) == 0 && info.detectedGen == S05IntelGen::SprHedt &&
               !info.hasClientHostBridgeCapid0b && info.platformTag == "gnr-sp" && bus.pciReadCount == 0u);
        bus.setCpuidLeaf1Eax(0x000A06E0u);
        assert(s05DetectIntelHost(bus, info) == 0 && info.detectedGen == S05IntelGen::SprHedt &&
               !info.hasClientHostBridgeCapid0b && info.platformTag == "gnr-sp" && bus.pciReadCount == 0u);

        // Client generations (0 PCI ops)
        bus.setCpuidLeaf1Eax(0x000C0660u); // ARL 06_C6
        assert(s05DetectIntelHost(bus, info) == 0 && info.detectedGen == S05IntelGen::ArrowLake &&
               info.hasClientHostBridgeCapid0b && !info.isServerHedt && bus.pciReadCount == 0u);
        bus.setCpuidLeaf1Eax(0x000B0671u); // RPL 06_B7
        assert(s05DetectIntelHost(bus, info) == 0 && info.detectedGen == S05IntelGen::AdlRplRkl &&
               info.hasClientHostBridgeCapid0b && bus.pciReadCount == 0u);
        bus.setCpuidLeaf1Eax(0x000A0655u); // CML 06_A5
        assert(s05DetectIntelHost(bus, info) == 0 && info.detectedGen == S05IntelGen::LegacyCml &&
               info.hasClientHostBridgeCapid0b && bus.pciReadCount == 0u);
        bus.setCpuidLeaf1Eax(0x000D0670u); // NVL 06_D7
        assert(s05DetectIntelHost(bus, info) == 0 && info.detectedGen == S05IntelGen::NovaLake &&
               info.hasClientHostBridgeCapid0b && bus.pciReadCount == 0u);

        // Unrecognized Family 6 model (06_6A) falls back to single PCI 00:00.0+0x00 check
        bus.setCpuidLeaf1Eax(0x000606A6u);
        bus.pciHost[0x00u] = (0x09a2u << 16) | 0x8086u;
        assert(s05DetectIntelHost(bus, info) == 0 && info.detected && info.detectedGen == S05IntelGen::SprHedt &&
               !info.hasClientHostBridgeCapid0b && bus.pciReadCount == 1u);

        bus.pciHost[0x00u] = (0xD710u << 16) | 0x8086u;
        assert(s05DetectIntelHost(bus, info) == 0 && info.detected && info.detectedGen == S05IntelGen::NovaLake &&
               info.hasClientHostBridgeCapid0b && bus.pciReadCount == 2u);

        bus.pciHost[0x00u] = (0x7D14u << 16) | 0x8086u;
        assert(s05DetectIntelHost(bus, info) == 0 && info.detected && info.detectedGen == S05IntelGen::ArrowLake &&
               info.hasClientHostBridgeCapid0b && bus.pciReadCount == 3u);

        // AuthenticAMD returns -ENODEV with 0 PCI ops
        MockS05Bus amd;
        amd.setAuthenticAmd();
        assert(s05DetectIntelHost(amd, info) == -ENODEV);
        assert(amd.pciReadCount == 0u && amd.nonCpuidHwOps == 0u);
    }

    // 3. s05ReadOcGateAuto: SPR-WS OCMB 0x01, MSR 0x194 lock/bins fallback, explicit capid0b, client & AMD
    {
        MockS05Bus spr;
        spr.setGenuineIntel();
        spr.setCpuidLeaf1Eax(0x000806F8u);
        spr.pciHost[0xe8u] = 0u;           // 00:00.0 is 8086:09a2 VT-d, NOT Client CAPID0_B
        spr.msrs[{0u, 0x194u}] = 0x0e0000ULL; // OC_LOCK=0, OC_BINS=7 (unlimited)
        spr.msrs[{0u, 0x195u}] = 0u;          // optInSupported=false -> ocOptIn=true
        spr.ocmbCaps01 = 0x000007a0u;         // bit 8=1 (Ratio OC), bit 9/10=1, max ratio=0xA0

        std::uint32_t capUsed = 0xdeadbeefu;
        int pciErr = -1;
        const OcGateStatus gOk = s05ReadOcGateAuto(
            spr, false, 0u, S05ExecutionMode::SafeHardwareWrite, OcmbLimits(), &capUsed, &pciErr);
        assert(pciErr == 0 && capUsed == 0u && spr.pciReadCount == 0u);
        assert(gOk.ok && !gOk.ocLock && gOk.ocEnable && gOk.ocOptIn);
        assert(gOk.ocEnableSource == "ocmb_0x01" && gOk.ocmbCapsRaw == 0x000007a0u);
        assert(gOk.ocBins == 7u && !gOk.capid0bValid && gOk.warningText.empty());

        // Locked MSR 0x194 bit 20 -> ok=false, ocLock=true
        spr.msrs[{0u, 0x194u}] = 0x1e0000ULL;
        const OcGateStatus gLock = s05ReadOcGateAuto(spr, false, 0u, S05ExecutionMode::SafeHardwareWrite);
        assert(!gLock.ok && gLock.ocLock && gLock.ocEnable && gLock.ocBins == 7u);
        assert(gLock.warningText.find("OC Lock!") != std::string::npos);

        // Unlocked, OCMB 0x01 succeeds with 0x0 -> ok=false, ocEnable=false (does NOT fall back!)
        spr.msrs[{0u, 0x194u}] = 0x0e0000ULL;
        spr.ocmbCaps01 = 0x00000000u;
        const OcGateStatus gDis = s05ReadOcGateAuto(spr, false, 0u, S05ExecutionMode::SafeHardwareWrite);
        assert(!gDis.ok && !gDis.ocEnable && gDis.ocEnableSource == "ocmb_0x01");
        assert(gDis.warningText.find("OC Dis!") != std::string::npos);

        // OCMB 0x01 fails (cc=0x1f) -> falls back to MSR 0x194 OC_BINS > 0
        spr.ocmbCaps01Status = 0x1fu;
        const OcGateStatus gBins = s05ReadOcGateAuto(spr, false, 0u, S05ExecutionMode::SafeHardwareWrite);
        assert(gBins.ok && gBins.ocEnable && gBins.ocEnableSource == "msr_194_bins" && gBins.ocBins == 7u);
        spr.msrs[{0u, 0x194u}] = 0ULL;
        const OcGateStatus gNoBins = s05ReadOcGateAuto(spr, false, 0u, S05ExecutionMode::SafeHardwareWrite);
        assert(!gNoBins.ok && !gNoBins.ocEnable && gNoBins.ocEnableSource == "msr_194_bins" && gNoBins.ocBins == 0u);

        // Explicit CAPID0_B overrides auto-detect on SPR-WS
        spr.msrs[{0u, 0x194u}] = 0x0e0000ULL;
        const OcGateStatus gExp = s05ReadOcGateAuto(spr, true, (1u << 29), S05ExecutionMode::SafeHardwareWrite);
        assert(gExp.ok && gExp.ocEnable && gExp.ocEnableSource == "capid0b" && gExp.capid0bValid);
        assert(spr.pciReadCount == 0u);

        // FaithfulElfReplay on SPR-WS reads PCI 0:0.0+0xE8 bit 29 (0 -> OC Dis!)
        const OcGateStatus gFaith = s05ReadOcGateAuto(spr, false, 0u, S05ExecutionMode::FaithfulElfReplay);
        assert(!gFaith.ok && !gFaith.ocEnable && gFaith.ocEnableSource == "capid0b" && !gFaith.capid0bValid);
        assert(spr.pciReadCount == 1u);

        // Client host (RPL 06_B7): reads PCI 0:0.0+0xE8 exactly once
        MockS05Bus rpl;
        rpl.setGenuineIntel();
        rpl.setCpuidLeaf1Eax(0x000B0671u);
        rpl.pciHost[0xe8u] = (1u << 29);
        rpl.msrs[{0u, 0x194u}] = 0x0e0000ULL;
        rpl.msrs[{0u, 0x195u}] = 0x18ULL;
        const OcGateStatus gClient = s05ReadOcGateAuto(rpl, false, 0u, S05ExecutionMode::SafeHardwareWrite);
        assert(gClient.ok && gClient.ocEnable && gClient.ocEnableSource == "capid0b" && gClient.capid0bValid);
        assert(gClient.ocBins == 7u && rpl.pciReadCount == 1u);

        // AuthenticAMD refused with 0 HW ops
        MockS05Bus amd;
        amd.setAuthenticAmd();
        const OcGateStatus gAmd = s05ReadOcGateAuto(amd, false, 0u, S05ExecutionMode::SafeHardwareWrite);
        assert(!gAmd.ok && gAmd.warningText.find("-ENODEV") != std::string::npos);
        assert(amd.nonCpuidHwOps == 0u);
    }

    // 4. s05ReadVfPoints with VfPointsReadDiag on SPR-WS + zero extra OCMB ops guardrail
    {
        MockS05Bus spr;
        spr.setGenuineIntel();
        spr.setCpuidLeaf1Eax(0x000806F8u);
        spr.legacyVfMissStatus = 0x05u; // OC_NOT_SUPPORTED on param2 >= 1
        // Live SPR-WS param2=0 domain targets:
        // Domain 0: 0x00149730 (48x, override=1, VID 0x497 -> 1148 mV)
        // Domain 2: 0x00149e20 (32x, override=1, VID 0x49e -> 1154 mV)
        spr.legacyVfPoints[(0u << 16) | (0u << 8) | 0u] = 0x00149730u;
        spr.legacyVfPoints[(0u << 16) | (2u << 8) | 0u] = 0x00149e20u;

        // With diag == nullptr: ZERO extra OCMB domain-target ops (only 1 OCMB write for pt=1)
        std::vector<VfPointEntry> pts;
        assert(s05ReadVfPoints(spr, S05IntelGen::SprHedt, 0, 0, false, {}, pts) == 0);
        assert(pts.empty() && spr.ocmbWrites.size() == 1u);
        assert(spr.ocmbWrites[0].cmdHi == 0x80010010u);

        // With diag != nullptr on Domain 0: 2 OCMB writes (0x80010010 -> cc=0x05, then 0x80000010 -> 0x00149730)
        spr.ocmbWrites.clear();
        VfPointsReadDiag diag0;
        assert(s05ReadVfPoints(spr, S05IntelGen::SprHedt, 0, 0, false, {}, pts,
                               S05ExecutionMode::SafeHardwareWrite, OcmbLimits(), &diag0) == 0);
        assert(pts.empty() && spr.ocmbWrites.size() == 2u);
        assert(spr.ocmbWrites[0].cmdHi == 0x80010010u);
        assert(spr.ocmbWrites[1].cmdHi == 0x80000010u);
        assert(!diag0.vfCurveSupported && diag0.stopOcmbStatus == 0x05u && diag0.stopPointIndex == 1);
        assert(std::string(s05OcmbStatusName(diag0.stopOcmbStatus)) == "OC_NOT_SUPPORTED");
        assert(diag0.hasDomainTargetFallback && diag0.domainTargetRatio == 48);
        assert(diag0.domainTargetOverrideMode && diag0.domainTargetVoltMv == 1148);
        assert(diag0.domainTargetRawLo32 == 0x00149730u);

        // Domain 2 Ring target
        spr.ocmbWrites.clear();
        VfPointsReadDiag diag2;
        assert(s05ReadVfPoints(spr, S05IntelGen::SprHedt, 2, 0, false, {}, pts,
                               S05ExecutionMode::SafeHardwareWrite, OcmbLimits(), &diag2) == 0);
        assert(!diag2.vfCurveSupported && diag2.hasDomainTargetFallback);
        assert(diag2.domainTargetRatio == 32 && diag2.domainTargetOverrideMode);
        assert(diag2.domainTargetVoltMv == 1154 && diag2.domainTargetRawLo32 == 0x00149e20u);

        // Non-empty points: vfCurveSupported == true and ZERO domain-target fallback ops!
        spr.legacyVfPoints[(0u << 16) | (0u << 8) | 1u] = 48u;
        spr.ocmbWrites.clear();
        VfPointsReadDiag diagOk;
        assert(s05ReadVfPoints(spr, S05IntelGen::AdlRplRkl, 0, 0, false, {}, pts,
                               S05ExecutionMode::SafeHardwareWrite, OcmbLimits(), &diagOk) == 0);
        assert(pts.size() == 1u && diagOk.vfCurveSupported && !diagOk.hasDomainTargetFallback);
        assert(spr.ocmbWrites.size() == 2u); // pt=1 (ok) + pt=2 (stop), no pt=0 probe!

        // NovaLake empty points (pt=0 returns non-zero OCMB status): vfCurveSupported == false,
        // stopPointIndex == 0, zero domain_target fallback ops (non-NVL only).
        MockS05Bus nvlEmpty;
        nvlEmpty.setGenuineIntel();
        VfPointsReadDiag diagNvl;
        assert(s05ReadVfPoints(nvlEmpty, S05IntelGen::NovaLake, 0, 0, false, {0x04u}, pts,
                               S05ExecutionMode::SafeHardwareWrite, OcmbLimits(), &diagNvl) == 0);
        assert(pts.empty() && !diagNvl.vfCurveSupported && diagNvl.stopOcmbStatus == 1u);
        assert(diagNvl.stopPointIndex == 0 && !diagNvl.hasDomainTargetFallback);
        assert(nvlEmpty.ocmbWrites.size() == 1u);

        // SprHedt OCTVB paths return -ENOTSUP cleanly (never fall into NVL 0x84000024/25!)
        spr.ocmbWrites.clear();
        std::vector<OctvbEntry> octRows;
        assert(s05ReadOctvb(spr, S05IntelGen::SprHedt, 0, 0, {}, octRows) == -ENOTSUP);
        OctvbEntry row;
        row.index = 1; row.tempA = 70; row.binsA = 1; row.tempB = 90; row.binsB = 1;
        assert(s05WriteOctvb(spr, S05IntelGen::SprHedt, 0, 0, {}, {row}) == -ENOTSUP);
        assert(spr.ocmbWrites.empty());
        OctvbBoostRequest breq;
        breq.kind = OctvbBoostRequest::Kind::Plus1;
        assert(s05ComputeOctvbBoost(S05IntelGen::SprHedt, {48}, {48}, {}, breq).error == -ENOTSUP);
    }
}

} // namespace

int main() {
    testVfCodecAll35Vectors();
    testOcmbAndTelemetry();
    testR8DeltasAndLaunchGuards();
    testOctvbMultiGenAndBoost();
    testVfPointsAndDieSense();
    testVfCurveSweepAndTrace();
    testAll11PanelActions();
    testNonIntelHostEnodevGuards();
    testSprWsAutoDetectOcGateAndVfDiag();
    std::cout << "r84_s05_core_test: 9 scenario groups passed (35 VF codec vectors, 3 R8 deltas, 22 hazards, 11 panel actions, AMD -ENODEV guards, SPR-WS auto-detect/OC-gate/VF-diag)\n";
    return 0;
}
