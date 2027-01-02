// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s06_ddr5_mem.h"
#include "bounded_json.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace octool { namespace core {

// ============================================================================
// Constants & Constructors
// ============================================================================

const unsigned AmdPmicDualBankController::kPollIntervalMs;
const unsigned RcdPanelCoordinator::kPollIntervalMs;
const unsigned DimmFlexWorkerCoordinator::kPollIntervalMs;

const std::uint8_t kDdr5CkdRegOffsets[kDdr5CkdRegCount] = {
    0x00u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u,
    0x28u, 0x29u,
    0x40u, 0x41u, 0x42u, 0x43u, 0x44u, 0x45u, 0x46u, 0x47u,
    0x48u, 0x49u, 0x4Au, 0x4Bu, 0x4Cu, 0x4Du, 0x4Eu
};

Ddr5SpdImage::Ddr5SpdImage() {
    mrRegs.fill(0u);
    eeprom.fill(0u);
}

Ddr5CkdConfig::Ddr5CkdConfig() {
    qckEnabled.fill(false);
    rw01OutputBits.fill(false);
    rw02Fields.fill(0u);
    rw04To07Fields.fill(0u);
}

Ddr5RcdSnapshot::Ddr5RcdSnapshot() {
    for (int ch = 0; ch < 2; ++ch) {
        chCommon[ch].fill(0u);
        for (int pg = 0; pg < 6; ++pg) {
            chPaged[ch][pg].fill(0u);
        }
    }
}

GnrChannelTrainingRegs::GnrChannelTrainingRegs() {
    rtl.fill(0u);
    iol.fill(0u);
    iocomp.fill(0u);
}

namespace {

std::uint16_t readLe16(const std::uint8_t *p) {
    return static_cast<std::uint16_t>(
        static_cast<unsigned>(p[0]) | (static_cast<unsigned>(p[1]) << 8u));
}

void writeLe16(std::uint8_t *p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
}

std::uint64_t readLe64(const std::uint8_t *p) {
    std::uint64_t v = 0u;
    for (unsigned i = 0; i < 8u; ++i) {
        v |= (static_cast<std::uint64_t>(p[i]) << (8u * i));
    }
    return v;
}

void writeLe64(std::uint8_t *p, std::uint64_t v) {
    for (unsigned i = 0; i < 8u; ++i) {
        p[i] = static_cast<std::uint8_t>((v >> (8u * i)) & 0xFFu);
    }
}

std::string formatHexByte(std::uint8_t v) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string s(2u, '0');
    s[0] = kHex[(v >> 4u) & 0x0Fu];
    s[1] = kHex[v & 0x0Fu];
    return s;
}

std::string formatHexWord(std::uint16_t v) {
    return "0x" + formatHexByte(static_cast<std::uint8_t>(v >> 8u)) +
           formatHexByte(static_cast<std::uint8_t>(v & 0xFFu));
}

std::string formatHexAddr(std::uint8_t addr) {
    return "0x" + formatHexByte(addr);
}

std::string formatDoubleFixed(double v, int prec) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", prec, v);
    return std::string(buf);
}

std::string trimAscii(const std::string &s) {
    std::size_t a = 0u;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    std::size_t b = s.size();
    while (b > a && (s[b - 1u] == ' ' || s[b - 1u] == '\t' || s[b - 1u] == '\r' || s[b - 1u] == '\n')) --b;
    return s.substr(a, b - a);
}

bool isAllByte(const std::uint8_t *p, std::size_t n, std::uint8_t val) {
    for (std::size_t i = 0; i < n; ++i) {
        if (p[i] != val) return false;
    }
    return true;
}

bool hasExpoSignature(const std::array<std::uint8_t, 1024> &e) {
    return e[0x340u] == 'E' && e[0x341u] == 'X' && e[0x342u] == 'P' && e[0x343u] == 'O';
}

bool hasXmp3Signature(const std::array<std::uint8_t, 1024> &e) {
    return e[0x280u] == 0x0Cu && e[0x281u] == 0x4Au && e[0x282u] == 0x30u;
}

std::uint8_t encodeV18Code(unsigned mv) {
    if (mv > 1999u) return 3u;
    if (mv > 1899u) return 2u;
    if (mv > 1799u) return 1u;
    return 0u;
}

std::uint8_t encodeV10Code(unsigned mv) {
    if (mv > 1199u) return 3u;
    if (mv > 1099u) return 2u;
    if (mv > 999u) return 1u;
    return 0u;
}

std::uint8_t encodeFswCode(unsigned khz) {
    if (khz > 1499u) return 3u;
    if (khz > 1249u) return 2u;
    if (khz > 999u) return 1u;
    return 0u;
}

// EC_PMIC2 uses distinct upper-bound threshold ladders vs direct PMIC:
//   wr_fswa/b/c (0x242d70/e00/e90): <=750->0, <=1000->1, <=1250->2, >1250->3
//   wr_vout18   (0x242f20):         <=1700->0, <=1800->1, <=1900->2, >1900->3
//   wr_vout10   (0x242fb0):         <=900->0, <=1000->1, <=1100->2, >1100->3
std::uint8_t encodeEcPmic2FswCode(unsigned khz) {
    if (khz <= 750u) return 0u;
    if (khz <= 1000u) return 1u;
    if (khz <= 1250u) return 2u;
    return 3u;
}

std::uint8_t encodeEcPmic2V18Code(unsigned mv) {
    if (mv <= 1700u) return 0u;
    if (mv <= 1800u) return 1u;
    if (mv <= 1900u) return 2u;
    return 3u;
}

std::uint8_t encodeEcPmic2V10Code(unsigned mv) {
    if (mv <= 900u) return 0u;
    if (mv <= 1000u) return 1u;
    if (mv <= 1100u) return 2u;
    return 3u;
}

unsigned decodeFswCode(std::uint8_t code) {
    static const unsigned kFswTable[4] = {750u, 1000u, 1250u, 1500u};
    return kFswTable[code & 0x03u];
}

int rmwSmbusByte(R8SmbusI2cTransport &bus,
                 std::uint8_t addr,
                 std::uint8_t reg,
                 std::uint8_t keepMask,
                 std::uint8_t setBits) {
    std::uint8_t cur = 0u;
    int rc = bus.readByte(addr, reg, cur);
    if (rc != 0) return rc;
    const std::uint8_t next = static_cast<std::uint8_t>((cur & keepMask) | setBits);
    return bus.writeByte(addr, reg, next);
}

int pollOcMailboxMsr(R8LowLevelBus &bus,
                     unsigned maxPolls,
                     std::uint32_t delayUs,
                     std::uint64_t &outVal) {
    outVal = 0u;
    static const std::uint32_t kMsrOcMailbox = 0x150u;
    static const std::uint64_t kRunBusyBit = (static_cast<std::uint64_t>(1u) << 63u);
    const unsigned limit = maxPolls == 0u ? 1u : maxPolls;
    for (unsigned i = 0; i < limit; ++i) {
        std::uint64_t v = 0u;
        const int rc = bus.msrRead(0u, kMsrOcMailbox, v);
        if (rc != 0) return rc;
        if ((v & kRunBusyBit) == 0u) {
            outVal = v;
            return 0;
        }
        if (delayUs > 0u) {
            const int drc = bus.clock().delayUs(delayUs);
            if (drc != 0) return drc;
        }
    }
    return -ETIMEDOUT;
}

} // namespace

// ============================================================================
// 0. 27-Class Inventory & 7-Action MainWindow Dispatch
// ============================================================================

const std::vector<R84S06ClassInventoryEntry> &r84S06ClassInventory() {
    static const std::vector<R84S06ClassInventoryEntry> kInventory = {
        {"ddr5_spd", "QWidget", 0x828u, "DDR5 SPD", "0x7c0370", "actionDDR5_SPD",
         "Unchanged (2 codegen-only XMP helper diffs)"},
        {"pmic", "QWidget", 0x378u, "DDR5 PMIC", "0x98a660", "actionDDR5_PMIC",
         "Codegen-only (ctor, pushButton)"},
        {"PMIC_Working_Thread", "QThread", 0x10u, "", "0x987900", "actionDDR5_PMIC",
         "Unchanged"},
        {"PMIC_Working_Thread2", "QThread", 0x10u, "", "0x987ce0", "actionDDR5_PMIC",
         "Unchanged"},
        {"pmic_amd", "QWidget", 0x430u, "DDR5 PMIC", "0x99e980", "actionDDR5_PMIC_2",
         "Codegen-only (PMIC_AMD ctors)"},
        {"AMD_PMIC_Working_Thread", "QThread", 0x18u, "", "0x999390", "actionDDR5_PMIC_2",
         "Unchanged"},
        {"AMD_PMIC_Working_Thread2", "QThread", 0x18u, "", "0x999f70", "actionDDR5_PMIC_2",
         "Unchanged"},
        {"pmic_raw", "QWidget", 0x3f8u, "Raw PMIC Values", "0x9a7b00", "actionDDR5_PMIC",
         "Unchanged"},
        {"ui_ddr5_ckd", "QWidget", 0x68u, "DDR5 CKD", "0x523490", "actionDDR5_CKD",
         "Unchanged"},
        {"ui_ddr5_rcd", "QWidget", 0xed8u, "DDR5 RCD", "0x531c40", "actionDDR5_CKD",
         "Codegen-only (dumping_update)"},
        {"ui_ddr5_rcd_Working_Thread", "QThread", 0x170u, "", "0x528680", "actionDDR5_CKD",
         "Unchanged"},
        {"ui_ddr5_rcd_Writing_Thread", "QThread", 0x170u, "", "0x528710", "actionDDR5_CKD",
         "Unchanged"},
        {"ui_ddr5_rcd_dumper_Thread", "QThread", 0x2f0u, "", "0x52b040", "actionDDR5_CKD",
         "Unchanged"},
        {"ui_ddr5_rcd_error", "QWidget", 0xb0u, "Monitor Errors", "0x52fa30", "actionDDR5_CKD",
         "Unchanged"},
        {"ui_ddr5_rcd_error_Thread", "QThread", 0x68u, "", "0x5287a0", "actionDDR5_CKD",
         "Unchanged"},
        {"dimm_flex", "QWidget", 0x190u, "DIMM Flex", "0x567a40", "actionDIMM_Flex",
         "Codegen-only (intel_adl_memtime)"},
        {"dimm_flex_Reader_Thread", "QThread", 0x98u, "", "0x566140", "actionDIMM_Flex",
         "Unchanged"},
        {"dimm_flex2", "QWidget", 0x510u, "DIMM Flex", "0x56ce20", "actionDIMM_Flex",
         "Codegen-only (ARL_MEMTWEAKIT)"},
        {"dimm_flex2_Reader_Thread", "QThread", 0x2d8u, "", "0x56c180", "actionDIMM_Flex",
         "Unchanged"},
        {"dimm_flex3", "QWidget", 0x688u, "DIMM Flex", "0x572fa0", "actionDIMM_Flex",
         "Indirect R8 (calls NVL::getval_frommem2)"},
        {"dimm_flex3_Reader_Thread", "QThread", 0x2a0u, "", "0x572cd0", "actionDIMM_Flex",
         "Indirect R8 (via sagv_timings)"},
        {"arl_memtime", "QWidget", 0x3a0u, "ARL Mem Timings", "0x5167e0", "actionMemory_Timings",
         "Codegen-only (ARL_MEMTWEAKIT)"},
        {"gnr_memtime", "QWidget", 0x60u, "GNR SP Mem Timings", "0x57c640", "actionMemory_Timings",
         "R8 backend (GNR_SP_MEM_CFG 4 strings)"},
        {"nvl_memtime", "QWidget", 0x160u, "NVL Mem Timings", "0x683d50", "actionMemory_Timings",
         "SEMANTIC R8 (refresh CR + pushButton 0x3d + GET_DYNAMIC_FREQ)"},
        {"dram_tuners", "QWidget", 0x50u, "Intel DRAM Tuners", "0x7f6530", "actionCommon_DRAM_Tuners",
         "Codegen-only (ARL_DRAM_Tuners)"},
        {"gnr_dram_tuners", "QWidget", 0x78u, "GNR SP DRAM Tuners", "0x57b1b0", "actionCommon_DRAM_Tuners",
         "R8 backend (GNR_SP_MEM_CFG 4 strings)"},
        {"nvl_dram_tuners", "QWidget", 0x60u, "NVL DRAM Tuners", "0x663e80", "actionCommon_DRAM_Tuners",
         "Codegen-only (NVL_MEM_CFG::get_pm1)"}
    };
    return kInventory;
}

S06RouteResolution resolveS06MainWindowRoute(const S06PlatformContext &ctx,
                                             const std::string &actionName,
                                             S06ExecutionPolicy policy) {
    S06RouteResolution res;
    auto unsupported = [&]() -> S06RouteResolution {
        res.supported = false;
        res.dialogTitle = "Not Supported!";
        res.dialogText = "Not Supported!";
        return res;
    };

    if (actionName == "actionCommon_DRAM_Tuners") {
        S06LaunchedWindow w;
        if (ctx.isNvl) {
            w.className = "nvl_dram_tuners";
            w.windowTitle = "NVL DRAM Tuners";
        } else if (ctx.isGnrSp) {
            w.className = "gnr_dram_tuners";
            w.windowTitle = "GNR SP DRAM Tuners";
        } else if (ctx.isArl || ctx.isRkl || ctx.isAdl) {
            w.className = "dram_tuners";
            w.windowTitle = "Intel DRAM Tuners";
        } else {
            return unsupported();
        }
        res.supported = true;
        res.windows.push_back(w);
        return res;
    }

    if (actionName == "actionDDR5_CKD") {
        if (ctx.isTr5Es || ctx.isShimada) {
            if (ctx.rcdBus2Addrs.empty() && ctx.rcdBus1Addrs.empty()) {
                return unsupported();
            }
            S06LaunchedWindow w;
            w.className = "ui_ddr5_rcd";
            w.windowTitle = "DDR5 RCD";
            w.probedAddrs = ctx.rcdBus2Addrs;
            w.probedAddrs.insert(w.probedAddrs.end(),
                                 ctx.rcdBus1Addrs.begin(), ctx.rcdBus1Addrs.end());
            res.supported = true;
            res.disabledDimmTelemetry = true;
            res.windows.push_back(w);
            return res;
        }
        if (ctx.ckdAddrs.empty()) {
            return unsupported();
        }
        S06LaunchedWindow w;
        w.className = "ui_ddr5_ckd";
        w.windowTitle = "DDR5 CKD";
        w.probedAddrs = ctx.ckdAddrs;
        if (policy == S06ExecutionPolicy::FaithfulElfReplay) {
            // H13: Original ELF omits WA_QuitOnClose(false) and WA_DeleteOnClose(true).
            w.waQuitOnCloseFalse = false;
            w.waDeleteOnClose = false;
            res.ckdWidgetLeakWitnessed = true;
        }
        res.supported = true;
        res.windows.push_back(w);
        return res;
    }

    if (actionName == "actionDDR5_PMIC" || actionName == "actionDDR5_PMIC_2") {
        const bool isSingleAmd =
            ctx.isAmd14b5 || ctx.isAmd14d8 || ctx.isAmd14e8 || ctx.isGranite || ctx.isGpt;
        if (isSingleAmd) {
            S06LaunchedWindow w;
            w.className = "pmic_amd";
            w.windowTitle = "DDR5 PMIC";
            res.supported = true;
            res.windows.push_back(w);
            return res;
        }
        if (ctx.isAmd14a4 || ctx.isShimada) {
            res.disabledDimmTelemetry = true;
            const bool reproduceH10 =
                (actionName == "actionDDR5_PMIC" && policy == S06ExecutionPolicy::FaithfulElfReplay);
            if (!ctx.pmicBus2Addrs.empty()) {
                S06LaunchedWindow w0;
                w0.className = "pmic_amd";
                w0.windowTitle = "DDR5 PMIC ABCD";
                w0.busIndex = 2;
                w0.windowIndex = 0;
                w0.probedAddrs = ctx.pmicBus2Addrs;
                res.windows.push_back(w0);
            }
            const std::vector<std::uint8_t> &secondAddrs =
                reproduceH10 ? ctx.pmicBus2Addrs : ctx.pmicBus1Addrs;
            if (reproduceH10) {
                res.bus2DoubleProbeWitnessed = true;
            }
            if (!secondAddrs.empty()) {
                S06LaunchedWindow w1;
                w1.className = "pmic_amd";
                w1.windowTitle = "DDR5 PMIC EFGH";
                w1.busIndex = 1;
                w1.windowIndex = 1;
                w1.probedAddrs = secondAddrs;
                res.windows.push_back(w1);
            }
            res.supported = !res.windows.empty();
            if (!res.supported) return unsupported();
            return res;
        }
        if (ctx.isDdr5) {
            S06LaunchedWindow w;
            w.className = "pmic";
            w.windowTitle = "DDR5 PMIC";
            res.supported = true;
            res.windows.push_back(w);
            return res;
        }
        return unsupported();
    }

    if (actionName == "actionDDR5_SPD") {
        const bool isSupportedAmd =
            ctx.isAmd14b5 || ctx.isAmd14d8 || ctx.isAmd14e8 || ctx.isAmd14a4 ||
            ctx.isShimada || ctx.isGpt;
        const bool isSupportedIntel =
            (ctx.isAdl || ctx.isArl || ctx.isNvl) && ctx.isDdr5;
        // Note: GNR-SP is explicitly NOT supported by actionDDR5_SPD in ELF.
        if (isSupportedAmd || isSupportedIntel) {
            S06LaunchedWindow w;
            w.className = "ddr5_spd";
            w.windowTitle = "DDR5 SPD";
            res.supported = true;
            res.windows.push_back(w);
            return res;
        }
        return unsupported();
    }

    if (actionName == "actionDIMM_Flex") {
        S06LaunchedWindow w;
        w.windowTitle = "DIMM Flex";
        if (ctx.isNvl) {
            w.className = "dimm_flex3";
        } else if (ctx.isArl) {
            w.className = "dimm_flex2";
        } else if (ctx.isAdl) {
            w.className = "dimm_flex";
        } else if (policy == S06ExecutionPolicy::FaithfulElfReplay) {
            // Original ELF has no unsupported-platform guard and falls through to dimm_flex.
            w.className = "dimm_flex";
            res.dimmFlexUncheckedFallthrough = true;
        } else {
            return unsupported();
        }
        res.supported = true;
        res.windows.push_back(w);
        return res;
    }

    if (actionName == "actionMemory_Timings") {
        if (ctx.isNvl) {
            S06LaunchedWindow w;
            w.className = "nvl_memtime";
            w.windowTitle = "NVL Mem Timings";
            res.supported = true;
            res.windows.push_back(w);
            return res;
        }
        if (ctx.isArl) {
            S06LaunchedWindow w;
            w.className = "arl_memtime";
            w.windowTitle = "ARL Mem Timings";
            res.supported = true;
            res.windows.push_back(w);
            return res;
        }
        if (ctx.isGnrSp) {
            S06LaunchedWindow w;
            w.className = "gnr_memtime";
            w.windowTitle = "GNR SP Mem Timings";
            res.supported = true;
            res.windows.push_back(w);
            return res;
        }
        if (ctx.isRkl || ctx.isAdl) {
            S06LaunchedWindow w0;
            w0.className = "intel_memtime";
            w0.windowTitle = "Intel Mem Timings";
            res.windows.push_back(w0);
            if (ctx.isAdl) {
                S06LaunchedWindow w1;
                w1.className = "adl_timings";
                w1.windowTitle = "ADL Mem Timings";
                res.windows.push_back(w1);
            }
            res.supported = true;
            return res;
        }
        return unsupported();
    }

    return unsupported();
}

// ============================================================================
// 1. Subsystem 1: DDR5 SPD
// ============================================================================

int decodeDdr5SpdBin(const std::vector<std::uint8_t> &raw, Ddr5SpdImage &out) {
    if (raw.size() != kDdr5SpdBinFileSize) {
        return -EINVAL;
    }
    const std::uint64_t mrLen = readLe64(raw.data());
    const std::uint64_t spdLen = readLe64(raw.data() + 8u + kDdr5SpdMrSize);
    if (mrLen != kDdr5SpdMrSize || spdLen != kDdr5SpdEepromSize) {
        return -EINVAL;
    }
    std::copy(raw.begin() + 8, raw.begin() + 8 + static_cast<std::ptrdiff_t>(kDdr5SpdMrSize),
              out.mrRegs.begin());
    std::copy(raw.begin() + 16 + static_cast<std::ptrdiff_t>(kDdr5SpdMrSize), raw.end(),
              out.eeprom.begin());
    return 0;
}

int encodeDdr5SpdBin(const Ddr5SpdImage &img, std::vector<std::uint8_t> &out) {
    out.assign(kDdr5SpdBinFileSize, 0u);
    writeLe64(out.data(), kDdr5SpdMrSize);
    std::copy(img.mrRegs.begin(), img.mrRegs.end(), out.begin() + 8);
    writeLe64(out.data() + 8u + kDdr5SpdMrSize, kDdr5SpdEepromSize);
    std::copy(img.eeprom.begin(), img.eeprom.end(),
              out.begin() + 16 + static_cast<std::ptrdiff_t>(kDdr5SpdMrSize));
    return 0;
}

void updateDdr5SpdCrcs(Ddr5SpdImage &img, S06ExecutionPolicy policy, bool forWrite) {
    auto &e = img.eeprom;
    if (policy == S06ExecutionPolicy::FaithfulElfReplay) {
        // H04: Unconditionally overwrites 0x3BE..0x3BF with EXPO CRC (clobbering XMP User 1),
        // never recomputes XMP 3.0 CRCs, and only recomputes Base CRC on Write (stale on Save).
        const std::uint16_t expoCrc = spdCrc16(&e[0x340u], 0x7Eu);
        writeLe16(&e[0x3BEu], expoCrc);
        if (forWrite) {
            const std::uint16_t baseCrc = spdCrc16(&e[0x000u], 0x1FEu);
            writeLe16(&e[0x1FEu], baseCrc);
        }
        return;
    }

    // SafeHardwareWrite (fixes H04):
    // 1. Always recompute Base SPD CRC (0x000..0x1FD -> 0x1FE..0x1FF) on Save AND Write.
    writeLe16(&e[0x1FEu], spdCrc16(&e[0x000u], 0x1FEu));

    const bool expoPresent = hasExpoSignature(e);
    const bool xmp3Present = hasXmp3Signature(e);

    // 2. Recompute EXPO CRC ONLY when EXPO signature is actually present at 0x340..0x343.
    if (expoPresent) {
        writeLe16(&e[0x3BEu], spdCrc16(&e[0x340u], 0x7Eu));
    }

    // 3. Recompute valid XMP 3.0 header + enabled manufacturer profiles + non-blank user profiles.
    if (xmp3Present) {
        writeLe16(&e[0x2BEu], spdCrc16(&e[0x280u], 62u));
        const std::uint8_t enabledMask = e[0x283u] & 0x07u;
        for (unsigned i = 0; i < 3u; ++i) {
            if ((enabledMask & (1u << i)) == 0u) continue;
            if (i == 2u && expoPresent) continue; // Profile 3 overlaps EXPO bundle
            const std::size_t off = 0x2C0u + 64u * i;
            writeLe16(&e[off + 62u], spdCrc16(&e[off], 62u));
        }
        // User Profile 1 (0x380..0x3BF) only if EXPO does not occupy 0x340..0x3BF.
        if (!expoPresent &&
            !isAllByte(&e[0x380u], 64u, 0x00u) &&
            !isAllByte(&e[0x380u], 64u, 0xFFu)) {
            writeLe16(&e[0x3BEu], spdCrc16(&e[0x380u], 62u));
        }
        // User Profile 2 (0x3C0..0x3FF).
        if (!isAllByte(&e[0x3C0u], 64u, 0x00u) &&
            !isAllByte(&e[0x3C0u], 64u, 0xFFu)) {
            writeLe16(&e[0x3FEu], spdCrc16(&e[0x3C0u], 62u));
        }
    }
}

char mapXmpProfileNameByte(std::uint8_t b, S06ExecutionPolicy policy) {
    if (b < 0x21u || b > 0x7Eu) {
        return ' ';
    }
    if (policy == S06ExecutionPolicy::FaithfulElfReplay) {
        // H18: Original ELF lookup table maps ';' (0x3B) -> 'j' (0x6A) and '`' (0x60) -> '\'' (0x27).
        if (b == 0x3Bu) return 'j';
        if (b == 0x60u) return '\'';
    }
    return static_cast<char>(b);
}

std::string decodeXmpProfileName(const std::uint8_t *bytes, std::size_t len, S06ExecutionPolicy policy) {
    if (!bytes || len == 0u) return std::string();
    std::string out;
    out.reserve(len);
    for (std::size_t i = 0; i < len; ++i) {
        if (bytes[i] == 0u) break;
        out.push_back(mapXmpProfileNameByte(bytes[i], policy));
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

int spd5118PageForOffset(std::uint32_t offset) {
    if (offset >= 0x400u) return -1;
    return static_cast<int>(offset >> 7u);
}

int spd5118RegForOffset(std::uint32_t offset) {
    if (offset >= 0x400u) return -1;
    return static_cast<int>((offset & 0x7Fu) | 0x80u);
}

std::uint8_t dramPmicPairAddress(std::uint8_t spdAddr) {
    if (spdAddr < 0xA0u || spdAddr > 0xAEu || (spdAddr & 0x01u) != 0u) {
        return 0u;
    }
    return static_cast<std::uint8_t>((spdAddr & 0x0Eu) | 0x90u);
}

int mbSmbWriteI2cBlock255(R8SmbusI2cTransport &bus,
                          std::uint8_t addr,
                          std::uint8_t reg,
                          const std::vector<std::uint8_t> &data,
                          R8BusStatus *diag) {
    if (data.empty() || data.size() > 255u) {
        if (diag) diag->error = -EINVAL;
        return -EINVAL;
    }
    return bus.writeBlock(addr, &reg, 1u, data.data(), data.size(), diag);
}

// Intel PCH SMBus SPD5118 Process-Call Adapter
IntelPchSpd5118Transport::IntelPchSpd5118Transport(R8LowLevelBus &bus,
                                                   const IntelPchSmbusConfig &cfg)
    : bus_(bus), cfg_(cfg) {}

int IntelPchSpd5118Transport::readReg8(std::uint8_t off, std::uint8_t &out) {
    out = 0u;
    if (cfg_.isMmio) {
        std::uint64_t val = 0u;
        const int rc = r8MmioRead(bus_, cfg_.baseAddress, off, 1, val);
        if (rc == 0) out = static_cast<std::uint8_t>(val & 0xFFu);
        return rc;
    }
    if (cfg_.baseAddress + off > 0xFFFFu) return -EINVAL;
    std::uint32_t val = 0u;
    const int rc = bus_.ioRead(static_cast<std::uint16_t>(cfg_.baseAddress + off), 1, val);
    if (rc == 0) out = static_cast<std::uint8_t>(val & 0xFFu);
    return rc;
}

int IntelPchSpd5118Transport::writeReg8(std::uint8_t off, std::uint8_t val) {
    if (cfg_.isMmio) {
        return r8MmioWrite(bus_, cfg_.baseAddress, off, 1, val);
    }
    if (cfg_.baseAddress + off > 0xFFFFu) return -EINVAL;
    return bus_.ioWrite(static_cast<std::uint16_t>(cfg_.baseAddress + off), 1, val);
}

int IntelPchSpd5118Transport::pollComplete() {
    static const std::uint8_t kStsBusy = 0x01u;
    static const std::uint8_t kStsIntr = 0x02u;
    static const std::uint8_t kStsErrMask = 0x1Cu; // DEV_ERR | BUS_ERR | FAILED
    const unsigned inner = cfg_.maxInnerPolls == 0u ? 1u : cfg_.maxInnerPolls;
    for (unsigned p = 0; p < inner; ++p) {
        std::uint8_t sts = 0u;
        const int rc = readReg8(0x00u, sts);
        if (rc != 0) return rc;
        if ((sts & kStsBusy) == 0u) {
            if ((sts & kStsErrMask) != 0u) return -EIO;
            if ((sts & kStsIntr) != 0u) return 0;
        }
        const int drc = bus_.clock().delayUs(cfg_.pollDelayUs);
        if (drc != 0) return drc;
    }
    return -ETIMEDOUT;
}

int IntelPchSpd5118Transport::readByteData(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out) {
    out = 0u;
    const unsigned outer = cfg_.maxOuterRetries == 0u ? 1u : cfg_.maxOuterRetries;
    int lastRc = -ETIMEDOUT;
    for (unsigned attempt = 0; attempt < outer; ++attempt) {
        int rc = writeReg8(0x00u, 0x1Eu); // Clear HST_STS
        if (rc == 0) rc = writeReg8(0x04u, static_cast<std::uint8_t>((addr & 0xFEu) | 0x01u));
        if (rc == 0) rc = writeReg8(0x03u, cmd);
        if (rc == 0) rc = writeReg8(0x02u, 0x48u); // START | Byte Data
        if (rc == 0) rc = pollComplete();
        if (rc == 0) rc = readReg8(0x05u, out);
        if (rc == 0) return 0;
        lastRc = rc;
        if (rc == -ECANCELED) return rc;
    }
    return lastRc;
}

int IntelPchSpd5118Transport::writeProcessCallSpd(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val) {
    // Intel SPD5118 Process-Call Quirk (MB_SMB::SMB_Switch_SPD_Page / SMB_WR_Byte_Spd):
    // HST_SA = addr + 1 (R/W=1), HST_CMD = cmd, HST_D0 = val, HST_D1 = 0, HST_CNT = 0x50.
    const unsigned outer = cfg_.maxOuterRetries == 0u ? 1u : cfg_.maxOuterRetries;
    int lastRc = -ETIMEDOUT;
    for (unsigned attempt = 0; attempt < outer; ++attempt) {
        int rc = writeReg8(0x00u, 0x1Eu); // Clear HST_STS
        if (rc == 0) rc = writeReg8(0x04u, static_cast<std::uint8_t>((addr & 0xFEu) | 0x01u));
        if (rc == 0) rc = writeReg8(0x03u, cmd);
        if (rc == 0) rc = writeReg8(0x05u, val);
        if (rc == 0) rc = writeReg8(0x06u, 0x00u);
        if (rc == 0) rc = writeReg8(0x02u, 0x50u); // START | Process Call (0x50)
        if (rc == 0) rc = pollComplete();
        if (rc == 0) return 0;
        lastRc = rc;
        if (rc == -ECANCELED) return rc;
    }
    return lastRc;
}

int IntelPchSpd5118Transport::readHubReg(std::uint8_t addr, std::uint8_t mr, std::uint8_t &out) {
    if (mr >= 0x40u) return -EINVAL;
    return readByteData(addr, mr, out);
}

int IntelPchSpd5118Transport::writeHubReg(std::uint8_t addr, std::uint8_t mr, std::uint8_t val) {
    if (mr >= 0x40u) return -EINVAL;
    return writeProcessCallSpd(addr, mr, val);
}

int IntelPchSpd5118Transport::readNvmByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) {
    if ((reg & 0x80u) == 0u) return -EINVAL;
    return readByteData(addr, reg, out);
}

int IntelPchSpd5118Transport::writeNvmByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) {
    if ((reg & 0x80u) == 0u) return -EINVAL;
    return writeProcessCallSpd(addr, reg, val);
}

// AMD FCH / I2C / ASF Adapter
AmdSpd5118Transport::AmdSpd5118Transport(R8SmbusI2cTransport &bus,
                                         R8Clock &clk,
                                         R8EcTransport *ecMux,
                                         bool requiresEcMuxRelease)
    : bus_(bus),
      clk_(clk),
      ecMux_(ecMux),
      requiresEcMuxRelease_(requiresEcMuxRelease),
      ecMuxReleased_(false) {}

int AmdSpd5118Transport::ensureMuxReleased() {
    if (!requiresEcMuxRelease_ || ecMuxReleased_) return 0;
    if (!ecMux_) return -ENODEV;
    const int rc = ecMux_->writeEcRamByte(0u, 0x40u, 0x00u);
    if (rc == 0) ecMuxReleased_ = true;
    return rc;
}

int AmdSpd5118Transport::readHubReg(std::uint8_t addr, std::uint8_t mr, std::uint8_t &out) {
    if (mr >= 0x40u) return -EINVAL;
    const int rc = ensureMuxReleased();
    if (rc != 0) return rc;
    return bus_.readByte(addr, mr, out);
}

int AmdSpd5118Transport::writeHubReg(std::uint8_t addr, std::uint8_t mr, std::uint8_t val) {
    if (mr >= 0x40u) return -EINVAL;
    const int rc = ensureMuxReleased();
    if (rc != 0) return rc;
    return bus_.writeByte(addr, mr, val);
}

int AmdSpd5118Transport::readNvmByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) {
    if ((reg & 0x80u) == 0u) return -EINVAL;
    const int rc = ensureMuxReleased();
    if (rc != 0) return rc;
    return bus_.readByte(addr, reg, out);
}

int AmdSpd5118Transport::writeNvmByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) {
    if ((reg & 0x80u) == 0u) return -EINVAL;
    const int rc = ensureMuxReleased();
    if (rc != 0) return rc;
    return bus_.writeByte(addr, reg, val);
}

int checkSpd5118WriteEnabled(R8Spd5118Transport &bus,
                             std::uint8_t addr,
                             S06ExecutionPolicy policy,
                             bool &enabledOut) {
    enabledOut = false;
    std::uint8_t origMr11 = 0u;
    int rc = bus.readHubReg(addr, 0x0Bu, origMr11);
    if (rc != 0) return rc;

    if (policy == S06ExecutionPolicy::FaithfulElfReplay) {
        if (origMr11 == 0u) {
            rc = bus.writeHubReg(addr, 0x0Bu, 1u);
            if (rc != 0) return rc;
            std::uint8_t rb = 0u;
            rc = bus.readHubReg(addr, 0x0Bu, rb);
            if (rc != 0) return rc;
            if (rb == 1u) {
                rc = bus.writeHubReg(addr, 0x0Bu, 0u);
                if (rc != 0) return rc;
                enabledOut = true;
                return 0;
            }
            enabledOut = false;
            return 0;
        }
        // H05: Original ELF writes MR11=0, reads back, and unconditionally returns false!
        rc = bus.writeHubReg(addr, 0x0Bu, 0u);
        if (rc != 0) return rc;
        std::uint8_t rb = 0u;
        rc = bus.readHubReg(addr, 0x0Bu, rb);
        if (rc != 0) return rc;
        enabledOut = false;
        return 0;
    }

    // SafeHardwareWrite (fixes H05): saves/restores origMr11 and probes toggle 0 <-> 1.
    const std::uint8_t probeVal = (origMr11 == 0u) ? 1u : 0u;
    rc = bus.writeHubReg(addr, 0x0Bu, probeVal);
    if (rc != 0) return rc;
    std::uint8_t rb = 0u;
    rc = bus.readHubReg(addr, 0x0Bu, rb);
    const int restoreRc = bus.writeHubReg(addr, 0x0Bu, origMr11);
    if (rc != 0) return rc;
    if (restoreRc != 0) return restoreRc;
    enabledOut = (rb == probeVal);
    return 0;
}

int readDdr5SpdImage(R8Spd5118Transport &bus,
                     std::uint8_t addr,
                     Ddr5SpdImage &out,
                     S06ExecutionPolicy policy,
                     SpdReadReport *reportOut) {
    SpdReadReport local;
    local.logLines.push_back("Reading, wait...");

    int curPage = -1;
    for (std::uint32_t off = 0u; off < kDdr5SpdEepromSize; ++off) {
        const int page = spd5118PageForOffset(off);
        const int reg = spd5118RegForOffset(off);
        if (page != curPage) {
            const int rc = bus.writeHubReg(addr, 0x0Bu, static_cast<std::uint8_t>(page));
            if (rc != 0) {
                local.error = rc;
                if (reportOut) *reportOut = local;
                return rc;
            }
            curPage = page;
        }
        const int rc = bus.readNvmByte(addr, static_cast<std::uint8_t>(reg), out.eeprom[off]);
        if (rc != 0) {
            local.error = rc;
            if (reportOut) *reportOut = local;
            return rc;
        }
    }

    int rc = bus.writeHubReg(addr, 0x0Bu, 0u);
    if (rc != 0) {
        local.error = rc;
        if (reportOut) *reportOut = local;
        return rc;
    }
    for (std::uint8_t mr = 0u; mr < kDdr5SpdMrSize; ++mr) {
        rc = bus.readHubReg(addr, mr, out.mrRegs[mr]);
        if (rc != 0) {
            local.error = rc;
            if (reportOut) *reportOut = local;
            return rc;
        }
    }

    // Legacy quirk: original ELF divides 1088 by 1104.0 -> 98% max progress.
    local.progressPercent =
        (policy == S06ExecutionPolicy::FaithfulElfReplay) ? 98u : 100u;
    local.logLines.push_back("Done Reading, click Save Current to save or just...");
    if (reportOut) *reportOut = local;
    return 0;
}

SpdWriteReport writeDdr5SpdImage(R8Spd5118Transport &bus,
                                 std::uint8_t addr,
                                 Ddr5SpdImage img,
                                 const SpdWriteOptions &opts) {
    SpdWriteReport rep;

    // SafeHardwareWrite requires explicit confirmation before ANY hub/EEPROM write.
    if (opts.policy == S06ExecutionPolicy::SafeHardwareWrite && !opts.confirmWrite) {
        rep.error = -EPERM;
        rep.logLines.push_back("Write aborted: explicit confirmation required.");
        return rep;
    }

    int rc = checkSpd5118WriteEnabled(bus, addr, opts.policy, rep.biosWriteEnabled);
    if (rc != 0) {
        rep.error = rc;
        return rep;
    }
    if (!rep.biosWriteEnabled) {
        rep.logLines.push_back("Enable SPD WR in BIOS!");
        if (opts.policy == S06ExecutionPolicy::SafeHardwareWrite) {
            // Defeats H02: hard-abort cleanly without touching MR12/MR13 or EEPROM.
            rep.error = -EACCES;
            return rep;
        }
        // FaithfulElfReplay witnesses H02 fall-through.
        rep.biosLockFallthroughWitnessed = true;
    }

    // Step 5: Hardware Block-WP Probe (MR12/MR13).
    rc = bus.writeHubReg(addr, 0x0Bu, 0u);
    if (rc != 0) { rep.error = rc; return rep; }

    std::uint8_t origMr12 = 0u;
    std::uint8_t origMr13 = 0u;
    rc = bus.readHubReg(addr, 0x0Cu, origMr12);
    if (rc == 0) rc = bus.readHubReg(addr, 0x0Du, origMr13);
    if (rc != 0) { rep.error = rc; return rep; }

    // RAII recovery guard (D10-R10-06): once MR12/MR13 WP locks are cleared for probing/writing,
    // ANY early error or readback mismatch restores MR11=0 and original MR12/MR13 locks.
    struct SpdWpRestoreGuard {
        R8Spd5118Transport &busRef;
        std::uint8_t devAddr;
        std::uint8_t savedMr12;
        std::uint8_t savedMr13;
        bool armed;
        SpdWpRestoreGuard(R8Spd5118Transport &b, std::uint8_t a,
                          std::uint8_t m12, std::uint8_t m13)
            : busRef(b), devAddr(a), savedMr12(m12), savedMr13(m13), armed(true) {}
        ~SpdWpRestoreGuard() {
            if (armed) {
                (void)busRef.writeHubReg(devAddr, 0x0Bu, 0u);
                (void)busRef.writeHubReg(devAddr, 0x0Cu, savedMr12);
                (void)busRef.writeHubReg(devAddr, 0x0Du, savedMr13);
            }
        }
        void disarm() { armed = false; }
    } wpGuard(bus, addr, origMr12, origMr13);

    rc = bus.writeHubReg(addr, 0x0Cu, 0u);
    if (rc == 0) rc = bus.writeHubReg(addr, 0x0Du, 0u);
    std::uint8_t rb12 = 0u;
    std::uint8_t rb13 = 0u;
    if (rc == 0) rc = bus.readHubReg(addr, 0x0Cu, rb12);
    if (rc == 0) rc = bus.readHubReg(addr, 0x0Du, rb13);
    if (rc != 0) { rep.error = rc; return rep; }

    rep.lockedBlockMask =
        static_cast<std::uint16_t>(static_cast<unsigned>(rb12) | (static_cast<unsigned>(rb13) << 8u));
    rep.anyBlockLocked = (rep.lockedBlockMask != 0u);
    if (rep.anyBlockLocked) {
        rep.logLines.push_back("Some Blocks are Write Protected!");
        if (opts.isAsusJumperBoard) {
            rep.logLines.push_back("Use Jumper on MR_Test2 on Slot A0 to unlock Write Protect!");
        }
    }

    if (!opts.confirmWrite) {
        // User answered "No" to "Proceed?": wpGuard restores MR11=0 and MR12/MR13 on return.
        rep.error = -ECANCELED;
        return rep;
    }

    // Step 7 (H03): FaithfulElfReplay blasts all 62 MR registers (skipping 0x0C/0x0D);
    // SafeHardwareWrite refuses blind MR0..MR63 writes.
    if (opts.policy == S06ExecutionPolicy::FaithfulElfReplay) {
        rc = bus.writeHubReg(addr, 0x0Cu, 0u);
        if (rc == 0) rc = bus.writeHubReg(addr, 0x0Du, 0u);
        for (std::uint8_t mr = 0u; rc == 0 && mr < kDdr5SpdMrSize; ++mr) {
            if (mr == 0x0Cu || mr == 0x0Du) continue;
            rc = bus.writeHubReg(addr, mr, img.mrRegs[mr]);
            if (rc == 0) ++rep.hubMrRegsBlasted;
        }
        if (rc == 0) rc = bus.writeHubReg(addr, 0x0Bu, 0u);
        if (rc == 0) rc = bus.writeHubReg(addr, 0x0Cu, 0u);
        if (rc == 0) rc = bus.writeHubReg(addr, 0x0Du, 0u);
        if (rc != 0) { rep.error = rc; return rep; }
    }

    // Step 8 (H04): Recompute CRCs according to policy.
    updateDdr5SpdCrcs(img, opts.policy, /*forWrite=*/true);

    // Step 9 (H03): EEPROM write loop with tWR delay & readback verify in SafeHardwareWrite.
    int curPage = 0;
    for (std::uint32_t i = 0u; i < kDdr5SpdEepromSize; ++i) {
        const unsigned block = i >> 6u;
        if ((rep.lockedBlockMask & (1u << block)) != 0u) {
            ++rep.bytesSkippedLocked;
            continue;
        }
        const int page = spd5118PageForOffset(i);
        const int reg = spd5118RegForOffset(i);
        if (page != curPage) {
            rc = bus.writeHubReg(addr, 0x0Bu, static_cast<std::uint8_t>(page));
            if (rc != 0) { rep.error = rc; return rep; }
            curPage = page;
        }
        rc = bus.writeNvmByte(addr, static_cast<std::uint8_t>(reg), img.eeprom[i]);
        if (rc != 0) { rep.error = rc; return rep; }
        ++rep.bytesWritten;

        if (opts.policy == S06ExecutionPolicy::SafeHardwareWrite) {
            if (opts.eepromTwrUs > 0u) {
                rc = bus.clock().delayUs(opts.eepromTwrUs);
                if (rc != 0) { rep.error = rc; return rep; }
            }
            std::uint8_t verifyByte = 0u;
            rc = bus.readNvmByte(addr, static_cast<std::uint8_t>(reg), verifyByte);
            if (rc != 0) { rep.error = rc; return rep; }
            if (verifyByte != img.eeprom[i]) {
                rep.readbackMismatchOffset = static_cast<int>(i);
                rep.error = -EIO;
                return rep;
            }
        }
    }

    // Step 10: Re-lock MR12/MR13 on bank 0.
    rc = bus.writeHubReg(addr, 0x0Bu, 0u);
    if (rc != 0) { rep.error = rc; return rep; }

    std::uint8_t mr12 = img.mrRegs[0x0Cu];
    std::uint8_t mr13 = img.mrRegs[0x0Du];
    if (opts.writeProtectCriticalParts) {
        mr12 = 0xFFu; // Locks blocks 0..7 (0x000..0x1FF)
        mr13 = static_cast<std::uint8_t>(mr13 | 0x03u); // Locks blocks 8..9 (0x200..0x27F)
    }
    if (!opts.leaveWriteProtectOff) {
        rc = bus.writeHubReg(addr, 0x0Cu, mr12);
        if (rc == 0) rc = bus.writeHubReg(addr, 0x0Du, mr13);
        if (rc != 0) { rep.error = rc; return rep; }
    }
    wpGuard.disarm();

    rep.logLines.push_back("Done Writing! Shutdown and Power on to take effect!");
    return rep;
}

Ddr5SpdSession::Ddr5SpdSession(S06ExecutionPolicy policy)
    : policy_(policy), loaded_(false) {}

int Ddr5SpdSession::loadBinBytes(const std::vector<std::uint8_t> &raw) {
    Ddr5SpdImage tmp;
    const int rc = decodeDdr5SpdBin(raw, tmp);
    if (rc != 0) {
        log_.push_back("File wrong size!");
        return rc;
    }
    image_ = tmp;
    loaded_ = true;
    return 0;
}

int Ddr5SpdSession::readFromTarget(R8Spd5118Transport &bus,
                                   std::uint8_t addr,
                                   SpdReadReport *reportOut) {
    Ddr5SpdImage tmp;
    SpdReadReport rep;
    const int rc = readDdr5SpdImage(bus, addr, tmp, policy_, &rep);
    if (reportOut) *reportOut = rep;
    for (const auto &line : rep.logLines) log_.push_back(line);
    if (rc != 0) return rc;
    image_ = tmp;
    loaded_ = true;
    return 0;
}

int Ddr5SpdSession::saveCurrentBytes(std::vector<std::uint8_t> &rawOut) {
    if (!loaded_) {
        log_.push_back("Load File First!");
        return -ENOENT;
    }
    updateDdr5SpdCrcs(image_, policy_, /*forWrite=*/false);
    const int rc = encodeDdr5SpdBin(image_, rawOut);
    if (rc == 0) log_.push_back("Done!");
    return rc;
}

SpdWriteReport Ddr5SpdSession::writeToTarget(R8Spd5118Transport &bus,
                                             std::uint8_t addr,
                                             const SpdWriteOptions &opts) {
    if (!loaded_) {
        SpdWriteReport rep;
        rep.error = -ENOENT;
        rep.logLines.push_back("Load File First!");
        log_.push_back("Load File First!");
        return rep;
    }
    SpdWriteOptions effective = opts;
    effective.policy = policy_;
    SpdWriteReport rep = writeDdr5SpdImage(bus, addr, image_, effective);
    for (const auto &line : rep.logLines) log_.push_back(line);
    return rep;
}

SpdSnapshot Ddr5SpdSession::decodeOfflineSnapshot() const {
    const std::vector<std::uint8_t> bytes(image_.eeprom.begin(), image_.eeprom.end());
    return decodeSpd(bytes);
}

// ============================================================================
// 2. Subsystem 2: DDR5 PMIC & EC_PMIC2
// ============================================================================

PmicVendor decodePmicVendor(std::uint8_t r3c, std::uint8_t r3d) {
    if (r3c == 0x80u && r3d == 0xB3u) return PmicVendor::Renesas;
    if (r3c == 0x0Bu && r3d == 0x10u) return PmicVendor::Anpec;
    if (r3c == 0x8Au && r3d == 0x8Cu) return PmicVendor::Richtek;
    if (r3c == 0x0Du && r3d == 0x85u) return PmicVendor::Gmt;
    if (r3c == 0x0Bu && r3d == 0x2Au) return PmicVendor::Mps;
    return PmicVendor::Unknown;
}

const char *pmicVendorName(PmicVendor v, S06ExecutionPolicy policy) {
    switch (v) {
    case PmicVendor::Renesas:
        return (policy == S06ExecutionPolicy::FaithfulElfReplay) ? "Renasas" : "Renesas";
    case PmicVendor::Anpec:   return "Anpec";
    case PmicVendor::Richtek: return "Richtek";
    case PmicVendor::Gmt:     return "GMT";
    case PmicVendor::Mps:     return "MPS";
    case PmicVendor::Unknown:
    default:                  return "Unknown";
    }
}

const char *pmicTempLabel(std::uint8_t r33) {
    static const char *const kLabels[8] = {
        "<85C", "85C", "95C", "105C", "115C", "125C", "135C", ">135C"
    };
    return kLabels[(r33 >> 5u) & 0x07u];
}

unsigned applyRenesasHackReadMv(unsigned rawMv, bool renHackEnabled) {
    return renHackEnabled ? (rawMv + 650u) : rawMv;
}

int encodeRenesasHackWriteMv(unsigned requestedMv,
                             bool renHackEnabled,
                             S06ExecutionPolicy policy,
                             unsigned &hwMvOut) {
    hwMvOut = requestedMv;
    if (!renHackEnabled) return 0;
    if (requestedMv > 2089u) {
        hwMvOut = 1435u;
        return 0;
    }
    if (requestedMv < 1450u) {
        if (policy == S06ExecutionPolicy::SafeHardwareWrite) {
            return -ERANGE;
        }
        // FaithfulElfReplay signed quantization without underflow guard.
        const int signedMv = ((static_cast<int>(requestedMv) - 1450) / 5) * 5 + 800;
        hwMvOut = static_cast<unsigned>(signedMv < 0 ? 0 : signedMv);
        return 0;
    }
    hwMvOut = ((requestedMv - 1450u) / 5u) * 5u + 800u;
    return 0;
}

int setPmicSumCurrent(R8SmbusI2cTransport &bus,
                      std::uint8_t addr,
                      bool enable,
                      S06ExecutionPolicy policy) {
    // JEDEC PMIC5000 R1B[1] & ELF PMIC::sum_current(bool) (0x4cb560):
    // bit 1 = 0 selects summed/total current, bit 1 = 1 selects individual rail current.
    if (policy == S06ExecutionPolicy::FaithfulElfReplay) {
        // H06: Original ELF reads R1A (0x1A), modifies bit 1, and writes it to R1B (0x1B)!
        std::uint8_t r1a = 0u;
        const int rc = bus.readByte(addr, 0x1Au, r1a);
        if (rc != 0) return rc;
        const std::uint8_t out = enable
            ? static_cast<std::uint8_t>(r1a & static_cast<std::uint8_t>(~0x02u))
            : static_cast<std::uint8_t>(r1a | 0x02u);
        return bus.writeByte(addr, 0x1Bu, out);
    }
    // SafeHardwareWrite (fixes H06): RMW R1B only; never touches R1A.
    return rmwSmbusByte(bus, addr, 0x1Bu,
                        static_cast<std::uint8_t>(~0x02u),
                        enable ? 0x00u : 0x02u);
}

int switchPmicAnpecResolution(R8SmbusI2cTransport &bus,
                              std::uint8_t addr,
                              bool highVMode,
                              S06ExecutionPolicy policy) {
    if (highVMode) {
        return rmwSmbusByte(bus, addr, 0x2Bu, 0xFFu, 0x28u);
    }
    const std::uint8_t clearMask =
        (policy == S06ExecutionPolicy::FaithfulElfReplay)
            ? static_cast<std::uint8_t>(~0x28u) // leaves bit 4 untouched
            : static_cast<std::uint8_t>(~0x38u); // clears bits 5, 4, 3 cleanly
    return rmwSmbusByte(bus, addr, 0x2Bu, clearMask, 0x00u);
}

int readPmicSettings(R8SmbusI2cTransport &bus, std::uint8_t addr, PmicSettings &out) {
    std::uint8_t r3c = 0u, r3d = 0u, r2f = 0u, r2b = 0u;
    std::uint8_t r21 = 0u, r25 = 0u, r27 = 0u, r29 = 0u, r2a = 0u;
    int rc = bus.readByte(addr, 0x3Cu, r3c);
    if (rc == 0) rc = bus.readByte(addr, 0x3Du, r3d);
    if (rc == 0) rc = bus.readByte(addr, 0x2Fu, r2f);
    if (rc == 0) rc = bus.readByte(addr, 0x2Bu, r2b);
    if (rc == 0) rc = bus.readByte(addr, 0x21u, r21);
    if (rc == 0) rc = bus.readByte(addr, 0x25u, r25);
    if (rc == 0) rc = bus.readByte(addr, 0x27u, r27);
    if (rc == 0) rc = bus.readByte(addr, 0x29u, r29);
    if (rc == 0) rc = bus.readByte(addr, 0x2Au, r2a);
    if (rc != 0) return rc;

    out.vendor = decodePmicVendor(r3c, r3d);
    out.secureMode = ((r2f & 0x04u) == 0u);
    const unsigned anpecSwa = ((r2b & 0x20u) != 0u) ? 10u : 5u;
    const unsigned anpecSwb = ((r2b & 0x18u) != 0u) ? 10u : 5u;
    out.swaStepMv = (!out.secureMode && anpecSwa == 10u) ? 10u : 5u;
    out.swbStepMv = (!out.secureMode && anpecSwb == 10u) ? 10u : 5u;

    static const unsigned kV18Table[4] = {1700u, 1800u, 1900u, 2000u};
    static const unsigned kV10Table[4] = {900u, 1000u, 1100u, 1200u};
    out.v18Mv = kV18Table[(r2b >> 6u) & 0x03u];
    out.v10Mv = kV10Table[(r2b >> 1u) & 0x03u];
    out.swaMv = 800u + static_cast<unsigned>(r21 >> 1u) * out.swaStepMv;
    out.swbMv = 800u + static_cast<unsigned>(r25 >> 1u) * out.swbStepMv;
    out.swcMv = 1500u + static_cast<unsigned>(r27 >> 1u) * 5u;
    out.fswAKhz = decodeFswCode(static_cast<std::uint8_t>((r29 >> 4u) & 0x03u));
    out.fswBKhz = decodeFswCode(static_cast<std::uint8_t>((r2a >> 4u) & 0x03u));
    out.fswCKhz = decodeFswCode(static_cast<std::uint8_t>(r2a & 0x03u));
    return 0;
}

int readPmicTelemetry(R8SmbusI2cTransport &bus,
                      std::uint8_t addr,
                      S06ExecutionPolicy policy,
                      PmicTelemetry &out,
                      unsigned adcSettleMs) {
    out = PmicTelemetry();

    struct AdcSpec {
        std::uint8_t mux;
        unsigned scaleMv;
        unsigned *dst;
    };
    const AdcSpec specs[6] = {
        {0xA8u, 70u, &out.vinBulkMv},
        {0xC0u, 15u, &out.v18Mv},
        {0xC8u, 15u, &out.v10Mv},
        {0x80u, 15u, &out.swaMv},
        {0x90u, 15u, &out.swbMv},
        {0x98u, 15u, &out.swcMv}
    };
    for (std::size_t i = 0; i < 6u; ++i) {
        int rc = rmwSmbusByte(bus, addr, 0x30u, 0x07u, specs[i].mux);
        if (rc == 0 && adcSettleMs > 0u) {
            const std::chrono::milliseconds::rep waitMs =
                (i == 0u)
                    ? (static_cast<std::chrono::milliseconds::rep>(adcSettleMs) * 2)
                    : static_cast<std::chrono::milliseconds::rep>(adcSettleMs);
            std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
        }
        std::uint8_t r31 = 0u;
        if (rc == 0) rc = bus.readByte(addr, 0x31u, r31);
        if (rc != 0) {
            out.error = rc;
            return rc;
        }
        *specs[i].dst = static_cast<unsigned>(r31) * specs[i].scaleMv;
    }

    // Current telemetry: sum_current(false) (H06) + report_current(true) (clear R1B[6]).
    int rc = setPmicSumCurrent(bus, addr, false, policy);
    if (rc == 0 && policy == S06ExecutionPolicy::FaithfulElfReplay) {
        out.sumCurrentClobberWitnessed = true;
    }
    if (rc == 0) rc = rmwSmbusByte(bus, addr, 0x1Bu, static_cast<std::uint8_t>(~0x40u), 0x00u);

    std::uint8_t r0c = 0u, r0e = 0u, r0f = 0u, r33 = 0u;
    if (rc == 0) rc = bus.readByte(addr, 0x0Cu, r0c);
    if (rc == 0) rc = bus.readByte(addr, 0x0Eu, r0e);
    if (rc == 0) rc = bus.readByte(addr, 0x0Fu, r0f);
    if (rc == 0) rc = bus.readByte(addr, 0x33u, r33);
    if (rc != 0) {
        out.error = rc;
        return rc;
    }

    out.swaCurrentA = static_cast<double>(r0c) * 0.125;
    out.swbCurrentA = static_cast<double>(r0e) * 0.125;
    out.swcCurrentA = static_cast<double>(r0f) * 0.125;
    out.tempCode = static_cast<std::uint8_t>((r33 >> 5u) & 0x07u);
    out.tempLabel = pmicTempLabel(r33);
    return 0;
}

int writePmicSettings(R8SmbusI2cTransport &bus,
                      std::uint8_t addr,
                      const PmicSettings &cfg,
                      S06ExecutionPolicy policy) {
    std::uint8_t r2f = 0u, r2b = 0u;
    int rc = bus.readByte(addr, 0x2Fu, r2f);
    if (rc == 0) rc = bus.readByte(addr, 0x2Bu, r2b);
    if (rc != 0) return rc;

    const bool secure = ((r2f & 0x04u) == 0u);
    const unsigned swaStep = (!secure && (r2b & 0x20u) != 0u) ? 10u : 5u;
    const unsigned swbStep = (!secure && (r2b & 0x18u) != 0u) ? 10u : 5u;
    const unsigned swaMax = 800u + 127u * swaStep;
    const unsigned swbMax = 800u + 127u * swbStep;
    const unsigned swcMax = 1500u + 127u * 5u;

    if (policy == S06ExecutionPolicy::SafeHardwareWrite) {
        if (cfg.swaMv < 800u || cfg.swaMv > swaMax ||
            cfg.swbMv < 800u || cfg.swbMv > swbMax ||
            cfg.swcMv < 1500u || cfg.swcMv > swcMax) {
            return -ERANGE;
        }
    }

    auto encodeStep = [](unsigned mv, unsigned base, unsigned step, unsigned maxMv) -> std::uint8_t {
        const unsigned clamped = mv > maxMv ? maxMv : mv;
        const int code = (static_cast<int>(clamped) - static_cast<int>(base)) / static_cast<int>(step);
        return static_cast<std::uint8_t>((code & 0x7F) << 1);
    };

    const std::uint8_t swaBits = encodeStep(cfg.swaMv, 800u, swaStep, swaMax);
    const std::uint8_t swbBits = encodeStep(cfg.swbMv, 800u, swbStep, swbMax);
    const std::uint8_t swcBits = encodeStep(cfg.swcMv, 1500u, 5u, swcMax);

    rc = rmwSmbusByte(bus, addr, 0x21u, 0x01u, swaBits);
    if (rc == 0) rc = rmwSmbusByte(bus, addr, 0x25u, 0x01u, swbBits);
    if (rc == 0) rc = rmwSmbusByte(bus, addr, 0x27u, 0x01u, swcBits);
    if (rc == 0) {
        const std::uint8_t v18v10 = static_cast<std::uint8_t>(
            (encodeV18Code(cfg.v18Mv) << 6u) | (encodeV10Code(cfg.v10Mv) << 1u));
        rc = rmwSmbusByte(bus, addr, 0x2Bu, 0x39u, v18v10); // preserve bits 5,4,3,0
    }
    if (rc == 0) {
        rc = rmwSmbusByte(bus, addr, 0x29u, static_cast<std::uint8_t>(~0x30u),
                          static_cast<std::uint8_t>(encodeFswCode(cfg.fswAKhz) << 4u));
    }
    if (rc == 0) {
        const std::uint8_t fswBC = static_cast<std::uint8_t>(
            (encodeFswCode(cfg.fswBKhz) << 4u) | encodeFswCode(cfg.fswCKhz));
        rc = rmwSmbusByte(bus, addr, 0x2Au, static_cast<std::uint8_t>(~0x33u), fswBC);
    }
    return rc;
}

int syncAllPmicRailVoltage(R8SmbusI2cTransport &bus,
                           const std::vector<std::uint8_t> &addrs,
                           bool isSwb,
                           unsigned targetMv,
                           bool renHackEnabled,
                           S06ExecutionPolicy policy) {
    unsigned hwMv = 0u;
    int rc = encodeRenesasHackWriteMv(targetMv, renHackEnabled, policy, hwMv);
    if (rc != 0) return rc;

    for (std::size_t i = 0; i < addrs.size(); ++i) {
        PmicSettings cur;
        rc = readPmicSettings(bus, addrs[i], cur);
        if (rc != 0) return rc;
        if (isSwb) cur.swbMv = hwMv;
        else cur.swaMv = hwMv;
        rc = writePmicSettings(bus, addrs[i], cur, policy);
        if (rc != 0) return rc;
    }
    return 0;
}

int executePmicMaxoutAllLimits(R8SmbusI2cTransport &bus,
                               std::uint8_t addr,
                               bool maxoutConfirmed,
                               S06ExecutionPolicy policy) {
    if (policy == S06ExecutionPolicy::SafeHardwareWrite && !maxoutConfirmed) {
        // H09: fail closed without issuing any of the 10 protection-disabling writes.
        return -EPERM;
    }

    struct MaskOp {
        std::uint8_t reg;
        std::uint8_t keepMask;
        std::uint8_t setBits;
    };
    static const MaskOp kOps[10] = {
        {0x1Au, 0xCEu, 0x21u},
        {0x1Bu, 0xF8u, 0x06u},
        {0x1Cu, 0xFFu, 0xFCu},
        {0x1Eu, 0xFFu, 0xFCu},
        {0x1Fu, 0xFFu, 0xFCu},
        {0x20u, 0xFFu, 0xCFu},
        {0x22u, 0x03u, 0xA4u},
        {0x26u, 0x03u, 0xA4u},
        {0x28u, 0xCFu, 0x20u},
        {0x2Eu, 0xF8u, 0x04u}
    };
    for (std::size_t i = 0; i < 10u; ++i) {
        const int rc = rmwSmbusByte(bus, addr, kOps[i].reg, kOps[i].keepMask, kOps[i].setBits);
        if (rc != 0) return rc;
    }
    return 0;
}

int applyEcPmic2(R8EcTransport &ec,
                 R8LowLevelBus &llBus,
                 const EcPmic2ApplyRequest &req,
                 S06ExecutionPolicy policy,
                 EcPmic2ApplyReport *reportOut) {
    EcPmic2ApplyReport rep;
    const unsigned stepSwab = req.highVMode ? 10u : 5u;
    const unsigned maxSwab = req.highVMode ? 2070u : 1435u;
    const unsigned maxSwc = 2135u;

    if (policy == S06ExecutionPolicy::SafeHardwareWrite) {
        // H07: Gate outb(0xCF9, 0x0E) hard reset up-front before mutating any EC state.
        if (req.requestHardResetCf9 && (!req.allowHardReset || !req.hardResetConfirmed)) {
            rep.error = -EPERM;
            if (reportOut) *reportOut = rep;
            return -EPERM;
        }
        // H08: Strict slot [0..7], finite OCP [0..7.875A], and lower+upper voltage clamps.
        if (req.slot >= 8u ||
            req.swaMv < 800u || req.swaMv > maxSwab ||
            req.swbMv < 800u || req.swbMv > maxSwab ||
            req.swcMv < 1500u || req.swcMv > maxSwc ||
            !std::isfinite(req.ocpA) || req.ocpA < 0.0 || req.ocpA > 7.875) {
            rep.error = -ERANGE;
            if (reportOut) *reportOut = rep;
            return -ERANGE;
        }
    }

    auto encodeEcVolt = [&](unsigned mv, unsigned base, unsigned step, unsigned maxMv) -> std::uint8_t {
        const unsigned capped = mv > maxMv ? maxMv : mv;
        if (capped < base) {
            rep.lowerUnderflowWrappedWitnessed = true;
        }
        const int code = (static_cast<int>(capped) - static_cast<int>(base)) / static_cast<int>(step);
        return static_cast<std::uint8_t>((code & 0x7F) << 1);
    };

    const std::uint8_t r73 = static_cast<std::uint8_t>(
        encodeEcPmic2FswCode(req.fswAKhz) |
        (encodeEcPmic2FswCode(req.fswBKhz) << 2u) |
        (encodeEcPmic2FswCode(req.fswCKhz) << 4u));
    const std::uint8_t r74 = static_cast<std::uint8_t>(
        (encodeEcPmic2V18Code(req.v18Mv) << 6u) |
        (req.highVMode ? 0x38u : 0x00u) |
        (encodeEcPmic2V10Code(req.v10Mv) << 1u));
    const std::uint8_t r75 = encodeEcVolt(req.swaMv, 800u, stepSwab, maxSwab);
    const std::uint8_t r76 = encodeEcVolt(req.swbMv, 800u, stepSwab, maxSwab);
    const std::uint8_t r77 = encodeEcVolt(req.swcMv, 1500u, 5u, maxSwc);

    const double safeOcp = std::isfinite(req.ocpA) ? req.ocpA : 0.0;
    const double clampedOcp = std::max(0.0, std::min(7.875, safeOcp));
    unsigned ocpCode = static_cast<unsigned>(clampedOcp * 8.0);
    if (ocpCode < 1u) ocpCode = 1u;
    if (ocpCode > 63u) ocpCode = 63u;
    const std::uint8_t r7a = static_cast<std::uint8_t>(
        (req.renHack ? 0x01u : 0x00u) | (req.renHackVdroop ? 0x02u : 0x00u));

    auto rmwEcBank1 = [&](std::uint8_t reg, std::uint8_t keepMask, std::uint8_t newBits) -> int {
        std::uint8_t oldVal = 0u;
        const int rrc = ec.readEcRamByte(1u, reg, oldVal);
        if (rrc != 0) return rrc;
        const std::uint8_t merged = static_cast<std::uint8_t>(
            (oldVal & keepMask) | (newBits & static_cast<std::uint8_t>(~keepMask)));
        return ec.writeEcRamByte(1u, reg, merged);
    };

    // Match ELF EC_PMIC2::wr_* RMW preservation masks across EC Bank 1 0x73..0x7A:
    //   0x73: keep [7:6] (0xC0);
    //   0x74: keep bit 0 (0x01) — SWA highV drives bit 5 (0x20), SWB highV drives bits 4:3 (0x18) -> 0x38;
    //   0x75..0x77: keep bit 0 (0x01);
    //   0x78: keep [1:0] (0x03);
    //   0x7A: keep [7:2] (0xFC) — renesas_hack drives bit 0, renesas_hack_vdroop drives bit 1.
    int rc = ec.writeEcRamByte(1u, 0x72u, req.slot);
    if (rc == 0) rc = rmwEcBank1(0x73u, 0xC0u, r73);
    if (rc == 0) rc = rmwEcBank1(0x74u, 0x01u, r74);
    if (rc == 0) rc = rmwEcBank1(0x75u, 0x01u, r75);
    if (rc == 0) rc = rmwEcBank1(0x76u, 0x01u, r76);
    if (rc == 0) rc = rmwEcBank1(0x77u, 0x01u, r77);
    if (rc == 0) {
        // EC_PMIC2::wr_ocp (0x243400): RMW EC[1, 0x78] preserving bits [1:0].
        std::uint8_t old78 = 0u;
        rc = ec.readEcRamByte(1u, 0x78u, old78);
        if (rc == 0) {
            const std::uint8_t r78 = static_cast<std::uint8_t>(
                (old78 & 0x03u) | ((ocpCode & 0x3Fu) << 2u));
            rc = ec.writeEcRamByte(1u, 0x78u, r78);
        }
    }
    if (rc == 0) rc = ec.writeEcRamByte(1u, 0x79u, req.enableMask);
    if (rc == 0) rc = rmwEcBank1(0x7Au, 0xFCu, r7a);

    if (rc == 0 && (req.triggerPwrgd || req.triggerPlRst)) {
        std::uint8_t r70 = 0u;
        rc = ec.readEcRamByte(1u, 0x70u, r70);
        if (rc == 0) {
            if (req.triggerPwrgd) r70 = static_cast<std::uint8_t>(r70 | 0x01u);
            if (req.triggerPlRst) r70 = static_cast<std::uint8_t>(r70 | 0x02u);
            rc = ec.writeEcRamByte(1u, 0x70u, r70);
        }
    }

    if (rc == 0 && req.requestHardResetCf9) {
        if (policy == S06ExecutionPolicy::FaithfulElfReplay) {
            // H07: Never execute live 0xCF9 I/O in replay mode; record intent only.
            rep.hardResetIntentRecordedOnly = true;
        } else {
            // SafeHardwareWrite: already gated on req.allowHardReset && req.hardResetConfirmed.
            rc = llBus.ioWrite(0x0CF9u, 1, 0x0Eu);
            if (rc == 0) rep.hardResetExecuted = true;
        }
    }

    rep.error = rc;
    if (reportOut) *reportOut = rep;
    return rc;
}

int clearEcPmic2VbootDone(R8EcTransport &ec) {
    std::uint8_t r70 = 0u;
    const int rc = ec.readEcRamByte(1u, 0x70u, r70);
    if (rc != 0) return rc;
    return ec.writeEcRamByte(1u, 0x70u, static_cast<std::uint8_t>(r70 & static_cast<std::uint8_t>(~0x80u)));
}

int detectEcPmic2RenHack(R8EcTransport &ec, unsigned maxSlots, bool &renHackActiveOut) {
    renHackActiveOut = false;
    std::uint8_t r70 = 0u;
    int rc = ec.readEcRamByte(1u, 0x70u, r70);
    if (rc != 0) return rc;
    if ((r70 & 0x01u) == 0u) {
        return 0; // !is_pwrgd()
    }
    const unsigned slots = maxSlots > 8u ? 8u : maxSlots;
    for (unsigned s = 0; s < slots; ++s) {
        rc = ec.writeEcRamByte(1u, 0x72u, static_cast<std::uint8_t>(s));
        std::uint8_t r7a = 0u;
        if (rc == 0) rc = ec.readEcRamByte(1u, 0x7Au, r7a);
        if (rc != 0) return rc;
        if ((r7a & 0x01u) != 0u) {
            renHackActiveOut = true;
        }
    }
    return 0;
}

// AmdPmicDualBankController (pmic / pmic_amd + 4 worker threads, H11)
AmdPmicDualBankController::AmdPmicDualBankController(S06ExecutionPolicy policy)
    : policy_(policy), renHack_{{false, false}}, telemetryRunning_{{false, false}} {}

void AmdPmicDualBankController::configureWindow(unsigned windowIdx,
                                                const std::vector<std::uint8_t> &addrs,
                                                bool renHack) {
    if (windowIdx > 1u) return;
    addrs_[windowIdx] = addrs;
    renHack_[windowIdx] = renHack;
    telemetry_[windowIdx].clear();
    temperatures_[windowIdx].clear();
}

void AmdPmicDualBankController::setTelemetryEnabled(unsigned windowIdx, bool enabled) {
    if (windowIdx > 1u) return;
    telemetryRunning_[windowIdx] = enabled;
}

bool AmdPmicDualBankController::isTelemetryEnabled(unsigned windowIdx) const {
    if (windowIdx > 1u) return false;
    return telemetryRunning_[windowIdx];
}

int AmdPmicDualBankController::runTelemetryWorkerPass(unsigned windowIdx, R8SmbusI2cTransport &bus) {
    if (windowIdx > 1u) return -EINVAL;
    if (!telemetryRunning_[windowIdx]) return 0;

    std::vector<PmicTelemetry> bank;
    std::vector<std::string> temps;
    bank.reserve(addrs_[windowIdx].size());
    temps.reserve(addrs_[windowIdx].size());
    for (std::size_t i = 0; i < addrs_[windowIdx].size(); ++i) {
        PmicTelemetry t;
        const int rc = readPmicTelemetry(bus, addrs_[windowIdx][i], policy_, t);
        if (rc != 0) return rc;
        bank.push_back(t);
        temps.push_back(t.tempLabel);
    }
    telemetry_[windowIdx] = bank;
    temperatures_[windowIdx] = temps;
    return 0;
}

int AmdPmicDualBankController::runSettingsWorkerPass(unsigned windowIdx,
                                                     std::size_t dimmIdx,
                                                     R8SmbusI2cTransport &bus) {
    if (windowIdx > 1u || dimmIdx >= addrs_[windowIdx].size()) return -EINVAL;
    PmicSettings s;
    const int rc = readPmicSettings(bus, addrs_[windowIdx][dimmIdx], s);
    if (rc != 0) return rc;
    if (renHack_[windowIdx]) {
        s.swaMv = applyRenesasHackReadMv(s.swaMv, true);
        s.swbMv = applyRenesasHackReadMv(s.swbMv, true);
    }
    selectedSettings_[windowIdx] = s;
    return 0;
}

std::vector<std::string> AmdPmicDualBankController::displayedTemperatures(
    unsigned windowIdx, bool *aliasWitnessedOut) const {
    if (aliasWitnessedOut) *aliasWitnessedOut = false;
    if (windowIdx > 1u) return std::vector<std::string>();
    if (windowIdx == 1u && policy_ == S06ExecutionPolicy::FaithfulElfReplay) {
        // H11: pmic_amd::pm0_monitor reads temperature_main (window 0) instead of temperature_main2!
        if (aliasWitnessedOut) *aliasWitnessedOut = true;
        return temperatures_[0];
    }
    return temperatures_[windowIdx];
}

const std::vector<PmicTelemetry> &AmdPmicDualBankController::windowTelemetry(unsigned windowIdx) const {
    static const std::vector<PmicTelemetry> kEmpty;
    return (windowIdx <= 1u) ? telemetry_[windowIdx] : kEmpty;
}

const PmicSettings &AmdPmicDualBankController::windowSelectedSettings(unsigned windowIdx) const {
    static const PmicSettings kEmpty;
    return (windowIdx <= 1u) ? selectedSettings_[windowIdx] : kEmpty;
}

void AmdPmicDualBankController::closeWindow(unsigned windowIdx) {
    if (windowIdx > 1u) return;
    if (policy_ == S06ExecutionPolicy::FaithfulElfReplay) {
        // H11: pmic_amd::closeEvent clears BOTH start_tele and start_tele2!
        telemetryRunning_[0] = false;
        telemetryRunning_[1] = false;
        return;
    }
    telemetryRunning_[windowIdx] = false;
}

// PmicRawController (pmic_raw, H12)
PmicRawController::PmicRawController(S06ExecutionPolicy policy)
    : policy_(policy), earlyReturnWitnessed_(false) {}

std::size_t PmicRawController::maxSupportedDimms() const {
    return (policy_ == S06ExecutionPolicy::FaithfulElfReplay) ? 4u : 8u;
}

int PmicRawController::refreshRegisters(R8SmbusI2cTransport &bus,
                                        std::uint8_t addr,
                                        std::size_t regCount) {
    earlyReturnWitnessed_ = false;
    if (regCount == 0u || regCount > 256u) return -EINVAL;

    if (policy_ == S06ExecutionPolicy::FaithfulElfReplay && !registers_.empty()) {
        // H12: Original pmic_raw::Rd_vrmvalues clears non-empty list and returns early!
        registers_.clear();
        earlyReturnWitnessed_ = true;
        return 0;
    }

    std::vector<std::uint8_t> tmp(regCount, 0u);
    for (std::size_t i = 0; i < regCount; ++i) {
        const int rc = bus.readByte(addr, static_cast<std::uint8_t>(i), tmp[i]);
        if (rc != 0) return rc;
    }
    registers_.swap(tmp);
    return 0;
}

int PmicRawController::writeRawRegister(R8SmbusI2cTransport &bus,
                                        std::uint8_t addr,
                                        std::uint8_t reg,
                                        std::uint8_t val) {
    const int rc = bus.writeByte(addr, reg, val);
    if (rc == 0 && static_cast<std::size_t>(reg) < registers_.size()) {
        registers_[reg] = val;
    }
    return rc;
}

// ============================================================================
// 3. Subsystem 3: DDR5 CKD & RCD (JESD82-511)
// ============================================================================

std::vector<std::uint8_t> discoverDdr5CkdAddresses(R8SmbusI2cTransport &bus,
                                                   const std::vector<std::uint8_t> &spdAddrs) {
    std::vector<std::uint8_t> found;
    for (std::size_t i = 0; i < spdAddrs.size(); ++i) {
        const std::uint8_t spd = spdAddrs[i];
        if (spd < 0xA0u || spd > 0xAEu || (spd & 0x01u) != 0u) continue;
        const std::uint8_t ckdAddr = static_cast<std::uint8_t>(spd | 0x10u);
        if (bus.probeAddress(ckdAddr) == R8BusProbeStatus::Hit) {
            found.push_back(ckdAddr);
        }
    }
    return found;
}

int readDdr5CkdRegs(R8SmbusI2cTransport &bus,
                    std::uint8_t addr,
                    std::array<std::uint8_t, 25> &out) {
    out.fill(0u);
    for (std::size_t i = 0; i < kDdr5CkdRegCount; ++i) {
        const int rc = bus.readByte(addr, kDdr5CkdRegOffsets[i], out[i]);
        if (rc != 0) return rc;
    }
    return 0;
}

int writeDdr5CkdRegs(R8SmbusI2cTransport &bus,
                     std::uint8_t addr,
                     const std::array<std::uint8_t, 25> &regs) {
    for (std::size_t i = 0; i < kDdr5CkdRegCount; ++i) {
        const int rc = bus.writeByte(addr, kDdr5CkdRegOffsets[i], regs[i]);
        if (rc != 0) return rc;
    }
    return 0;
}

int packDdr5CkdConfig(const Ddr5CkdConfig &cfg,
                      const std::array<std::uint8_t, 25> &baseRegs,
                      std::array<std::uint8_t, 25> &outRegs) {
    if (cfg.rw40Bcd > 99u || cfg.rw41To42Bcd > 9999u) {
        return -ERANGE;
    }
    outRegs = baseRegs;

    // RW00 (index 0, offset 0x00): [1:0] hostMode, [3:2] pllMode, [7:4] QCK0..3 enables
    // Matching ui_ddr5_ckd::apply_clicked: QCK bit (4+i) is 1 when enabled (combo index == 0).
    std::uint8_t rw00 = static_cast<std::uint8_t>(
        (cfg.rw00HostMode & 0x03u) | ((cfg.rw00PllMode & 0x03u) << 2u));
    for (std::size_t i = 0; i < 4u; ++i) {
        if (cfg.qckEnabled[i]) {
            rw00 = static_cast<std::uint8_t>(rw00 | (1u << (4u + i)));
        }
    }
    outRegs[0] = rw00;

    // RW01 (index 1, offset 0x01): bits [3:0] (preserve [7:4])
    std::uint8_t rw01 = static_cast<std::uint8_t>(outRegs[1] & 0xF0u);
    for (std::size_t i = 0; i < 4u; ++i) {
        if (cfg.rw01OutputBits[i]) {
            rw01 = static_cast<std::uint8_t>(rw01 | (1u << i));
        }
    }
    outRegs[1] = rw01;

    // RW02 (index 2, offset 0x02): 4 x 2-bit fields
    outRegs[2] = static_cast<std::uint8_t>(
        (cfg.rw02Fields[0] & 0x03u) |
        ((cfg.rw02Fields[1] & 0x03u) << 2u) |
        ((cfg.rw02Fields[2] & 0x03u) << 4u) |
        ((cfg.rw02Fields[3] & 0x03u) << 6u));

    // RW03 (index 3, offset 0x03): [1:0] & [5:4] (preserve bits 7,6,3,2)
    outRegs[3] = static_cast<std::uint8_t>(
        (outRegs[3] & 0xCCu) |
        (cfg.rw03LoField & 0x03u) |
        ((cfg.rw03HiField & 0x03u) << 4u));

    // RW04..RW07 (indices 4..7, offsets 0x04..0x07): 5-bit fields [4:0] (preserve [7:5])
    for (std::size_t i = 0; i < 4u; ++i) {
        outRegs[4u + i] = static_cast<std::uint8_t>(
            (outRegs[4u + i] & 0xE0u) | (cfg.rw04To07Fields[i] & 0x1Fu));
    }

    // RW28 (index 8, offset 0x28): bits 0, 1, 7 (preserve [6:2])
    outRegs[8] = static_cast<std::uint8_t>(
        (outRegs[8] & 0x7Cu) |
        (cfg.rw28Bit0 ? 0x01u : 0x00u) |
        (cfg.rw28Bit1 ? 0x02u : 0x00u) |
        (cfg.rw28Bit7 ? 0x80u : 0x00u));

    // RW29 (index 9, offset 0x29): bits 0, 1 (preserve [7:2])
    outRegs[9] = static_cast<std::uint8_t>(
        (outRegs[9] & 0xFCu) |
        (cfg.rw29Bit0 ? 0x01u : 0x00u) |
        (cfg.rw29Bit1 ? 0x02u : 0x00u));

    // RW40 (index 10, offset 0x40): 2-digit BCD (d0 << 4) | d1
    outRegs[10] = static_cast<std::uint8_t>(((cfg.rw40Bcd / 10u) << 4u) | (cfg.rw40Bcd % 10u));

    // RW41..RW42 (indices 11..12, offsets 0x41..0x42): 4-digit BCD
    const unsigned d0 = (cfg.rw41To42Bcd / 1000u) % 10u;
    const unsigned d1 = (cfg.rw41To42Bcd / 100u) % 10u;
    const unsigned d2 = (cfg.rw41To42Bcd / 10u) % 10u;
    const unsigned d3 = cfg.rw41To42Bcd % 10u;
    outRegs[11] = static_cast<std::uint8_t>((d0 << 4u) | d1);
    outRegs[12] = static_cast<std::uint8_t>((d2 << 4u) | d3);

    // RW4E (index 24, offset 0x4E)
    outRegs[24] = cfg.rw4eRaw;
    return 0;
}

int unpackDdr5CkdConfig(const std::array<std::uint8_t, 25> &regs,
                        Ddr5CkdConfig &outCfg) {
    const unsigned bcd40Hi = (regs[10] >> 4u) & 0x0Fu;
    const unsigned bcd40Lo = regs[10] & 0x0Fu;
    const unsigned bcd41Hi = (regs[11] >> 4u) & 0x0Fu;
    const unsigned bcd41Lo = regs[11] & 0x0Fu;
    const unsigned bcd42Hi = (regs[12] >> 4u) & 0x0Fu;
    const unsigned bcd42Lo = regs[12] & 0x0Fu;
    if (bcd40Hi > 9u || bcd40Lo > 9u ||
        bcd41Hi > 9u || bcd41Lo > 9u ||
        bcd42Hi > 9u || bcd42Lo > 9u) {
        return -EINVAL;
    }

    Ddr5CkdConfig cfg;
    cfg.rw00HostMode = static_cast<std::uint8_t>(regs[0] & 0x03u);
    cfg.rw00PllMode = static_cast<std::uint8_t>((regs[0] >> 2u) & 0x03u);
    for (std::size_t i = 0; i < 4u; ++i) {
        cfg.qckEnabled[i] = ((regs[0] & (1u << (4u + i))) != 0u);
        cfg.rw01OutputBits[i] = ((regs[1] & (1u << i)) != 0u);
        cfg.rw02Fields[i] = static_cast<std::uint8_t>((regs[2] >> (2u * i)) & 0x03u);
        cfg.rw04To07Fields[i] = static_cast<std::uint8_t>(regs[4u + i] & 0x1Fu);
    }
    cfg.rw03LoField = static_cast<std::uint8_t>(regs[3] & 0x03u);
    cfg.rw03HiField = static_cast<std::uint8_t>((regs[3] >> 4u) & 0x03u);
    cfg.rw28Bit0 = ((regs[8] & 0x01u) != 0u);
    cfg.rw28Bit1 = ((regs[8] & 0x02u) != 0u);
    cfg.rw28Bit7 = ((regs[8] & 0x80u) != 0u);
    cfg.rw29Bit0 = ((regs[9] & 0x01u) != 0u);
    cfg.rw29Bit1 = ((regs[9] & 0x02u) != 0u);
    cfg.rw40Bcd = static_cast<std::uint8_t>(bcd40Hi * 10u + bcd40Lo);
    cfg.rw41To42Bcd = static_cast<std::uint16_t>(
        bcd41Hi * 1000u + bcd41Lo * 100u + bcd42Hi * 10u + bcd42Lo);
    cfg.rw4eRaw = regs[24];
    outCfg = cfg;
    return 0;
}

std::uint8_t rcdGetBitfield(std::uint8_t byteVal, unsigned loBit, unsigned hiBit) {
    if (loBit > 7u || hiBit > 7u || loBit > hiBit) return 0u;
    const unsigned width = hiBit - loBit + 1u;
    const unsigned mask = (width >= 8u) ? 0xFFu : ((1u << width) - 1u);
    return static_cast<std::uint8_t>((byteVal >> loBit) & mask);
}

std::uint8_t rcdSetBitfield(std::uint8_t byteVal, unsigned loBit, unsigned hiBit, std::uint8_t fieldVal) {
    if (loBit > 7u || hiBit > 7u || loBit > hiBit) return byteVal;
    const unsigned width = hiBit - loBit + 1u;
    const unsigned mask = (width >= 8u) ? 0xFFu : ((1u << width) - 1u);
    const unsigned shiftedMask = (mask << loBit) & 0xFFu;
    const unsigned cleared = static_cast<unsigned>(byteVal) & (~shiftedMask);
    const unsigned inserted = (static_cast<unsigned>(fieldVal) & mask) << loBit;
    return static_cast<std::uint8_t>((cleared | inserted) & 0xFFu);
}

std::vector<std::uint8_t> discoverDdr5RcdAddresses(R8SmbusI2cTransport &bus,
                                                   S06ExecutionPolicy policy) {
    std::vector<std::uint8_t> found;
    for (unsigned addr = 0xB0u; addr <= 0xBEu; addr += 2u) {
        const std::uint8_t devAddr = static_cast<std::uint8_t>(addr);
        if (policy == S06ExecutionPolicy::FaithfulElfReplay) {
            // Legacy ELF RCDRW::find_rcds writes 0x80=0x00 to every even 0xB0..0xBE address.
            // Unsafe on live EC SMBus where 0xBC/0xBE are CPU VRMs!
            if (bus.writeByte(devAddr, 0x80u, 0x00u) == 0) {
                found.push_back(devAddr);
            }
        } else {
            // SafeHardwareWrite: strictly read-only address probe (zero SMBus writes).
            if (bus.probeAddress(devAddr) == R8BusProbeStatus::Hit) {
                found.push_back(devAddr);
            }
        }
    }
    return found;
}

int readRcdDword(R8SmbusI2cTransport &bus,
                 std::uint8_t addr,
                 std::uint8_t ch,
                 std::uint8_t page,
                 std::uint8_t reg,
                 std::array<std::uint8_t, 4> &out) {
    out.fill(0u);
    // JESD82-511 4W + 5R = 9 byte transactions.
    int rc = bus.writeByte(addr, 0x80u, 0x00u);
    if (rc == 0) rc = bus.writeByte(addr, 0x00u, ch);
    if (rc == 0) rc = bus.writeByte(addr, 0x00u, page);
    if (rc == 0) rc = bus.writeByte(addr, 0x40u, reg);

    // JESD82-511 5R wire order is [hdr, data[3], data[2], data[1], data[0]] (MSB first),
    // matching ELF RCDRW::ReadRcd (0x295ea0..0x295ef4) and WriteRcd wire order.
    std::uint8_t hdr = 0u;
    if (rc == 0) rc = bus.readByte(addr, 0x80u, hdr);
    if (rc == 0) rc = bus.readByte(addr, 0x00u, out[3]);
    if (rc == 0) rc = bus.readByte(addr, 0x00u, out[2]);
    if (rc == 0) rc = bus.readByte(addr, 0x00u, out[1]);
    if (rc == 0) rc = bus.readByte(addr, 0x40u, out[0]);
    if (rc != 0) out.fill(0u);
    return rc;
}

int writeRcdDword(R8SmbusI2cTransport &bus,
                  std::uint8_t addr,
                  std::uint8_t ch,
                  std::uint8_t page,
                  std::uint8_t reg,
                  const std::uint8_t *data,
                  std::size_t len,
                  S06ExecutionPolicy policy) {
    if (policy == S06ExecutionPolicy::SafeHardwareWrite) {
        // Defeats H14: strictly require 4-byte DWORD payload.
        if (data == nullptr || len != 4u) {
            return -EINVAL;
        }
    }

    // JESD82-511 8W transactions (MSB first: data[3], data[2], data[1], data[0]).
    int rc = bus.writeByte(addr, 0x8Cu, 0x00u);
    if (rc == 0) rc = bus.writeByte(addr, 0x0Cu, ch);
    if (rc == 0) rc = bus.writeByte(addr, 0x0Cu, page);
    if (rc == 0) rc = bus.writeByte(addr, 0x0Cu, reg);
    if (rc == 0) rc = bus.writeByte(addr, 0x0Cu, (data && len > 3u) ? data[3] : 0x00u);
    if (rc == 0) rc = bus.writeByte(addr, 0x0Cu, (data && len > 2u) ? data[2] : 0x00u);
    if (rc == 0) rc = bus.writeByte(addr, 0x0Cu, (data && len > 1u) ? data[1] : 0x00u);
    if (rc == 0) {
        if (policy == S06ExecutionPolicy::FaithfulElfReplay && (!data || len == 0u)) {
            // H14: empty data hits zero-pad branch sending 0x0C (Continue) instead of 0x4C (Stop)!
            rc = bus.writeByte(addr, 0x0Cu, 0x00u);
        } else {
            rc = bus.writeByte(addr, 0x4Cu, (data && len > 0u) ? data[0] : 0x00u);
        }
    }
    return rc;
}

int readRcdFullSnapshot(R8SmbusI2cTransport &bus, std::uint8_t addr, Ddr5RcdSnapshot &out) {
    out = Ddr5RcdSnapshot();
    // Vectors 0..1: ChA & ChB Common Space PG0 RW00..RW5F (24 DWORDs = 96B each).
    for (std::uint8_t ch = 0u; ch < 2u; ++ch) {
        for (std::uint8_t off = 0u; off < 96u; off = static_cast<std::uint8_t>(off + 4u)) {
            std::array<std::uint8_t, 4> dw{{}};
            const int rc = readRcdDword(bus, addr, ch, 0u, off, dw);
            if (rc != 0) return rc;
            for (std::size_t k = 0; k < 4u; ++k) out.chCommon[ch][off + k] = dw[k];
        }
    }
    // Match ELF RCDRW::get_contents (0x296170): mirror 12 shared/broadcast common registers ChA -> ChB.
    static const std::uint8_t kRcdSharedCommonRegs[12] = {
        0x00u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u,
        0x06u, 0x07u, 0x10u, 0x27u, 0x2Au, 0x30u
    };
    for (std::size_t i = 0; i < 12u; ++i) {
        const std::uint8_t r = kRcdSharedCommonRegs[i];
        out.chCommon[1][r] = out.chCommon[0][r];
    }
    // Vectors 2..13: ChA PG0..PG5 then ChB PG0..PG5 RW60..RW7F (8 DWORDs = 32B each; D10-R10-05).
    for (std::uint8_t ch = 0u; ch < 2u; ++ch) {
        for (std::uint8_t pg = 0u; pg < 6u; ++pg) {
            for (std::uint8_t off = 0u; off < 32u; off = static_cast<std::uint8_t>(off + 4u)) {
                std::array<std::uint8_t, 4> dw{{}};
                const int rc = readRcdDword(bus, addr, ch, pg, static_cast<std::uint8_t>(0x60u + off), dw);
                if (rc != 0) return rc;
                for (std::size_t k = 0; k < 4u; ++k) out.chPaged[ch][pg][off + k] = dw[k];
            }
        }
    }
    return 0;
}

int writeRcdFullSnapshot(R8SmbusI2cTransport &bus,
                         std::uint8_t addr,
                         Ddr5RcdSnapshot snap,
                         S06ExecutionPolicy policy) {
    // Built-in RW04 Command-Space safety guard: NEVER fire an accidental RCD command on bulk write.
    snap.chCommon[0][4] = 0x00u;
    snap.chCommon[1][4] = 0x00u;

    for (std::uint8_t ch = 0u; ch < 2u; ++ch) {
        for (std::uint8_t off = 0u; off < 96u; off = static_cast<std::uint8_t>(off + 4u)) {
            const int rc = writeRcdDword(bus, addr, ch, 0u, off, &snap.chCommon[ch][off], 4u, policy);
            if (rc != 0) return rc;
        }
    }
    // Match ELF RCDRW::set_contents (0x2a78e0): ChA PG0..PG5 then ChB PG0..PG5 (D10-R10-05).
    for (std::uint8_t ch = 0u; ch < 2u; ++ch) {
        for (std::uint8_t pg = 0u; pg < 6u; ++pg) {
            for (std::uint8_t off = 0u; off < 32u; off = static_cast<std::uint8_t>(off + 4u)) {
                const int rc = writeRcdDword(bus, addr, ch, pg,
                                             static_cast<std::uint8_t>(0x60u + off),
                                             &snap.chPaged[ch][pg][off], 4u, policy);
                if (rc != 0) return rc;
            }
        }
    }
    return 0;
}

int executeRcdCommand(R8SmbusI2cTransport &bus, std::uint8_t addr, std::uint8_t cmd) {
    std::array<std::uint8_t, 4> dw{{}};
    const int rc = readRcdDword(bus, addr, 0u, 0u, 0x04u, dw);
    if (rc != 0) return rc;
    dw[0] = cmd;
    return writeRcdDword(bus, addr, 0u, 0u, 0x04u, dw.data(), 4u, S06ExecutionPolicy::SafeHardwareWrite);
}

int enableRcdErrorCounter(R8SmbusI2cTransport &bus, std::uint8_t addr, std::uint8_t ch) {
    if (ch > 1u) return -EINVAL;
    std::array<std::uint8_t, 4> dw{{}};
    const int rc = readRcdDword(bus, addr, ch, 0u, 0x31u, dw);
    if (rc != 0) return rc;
    dw[0] = static_cast<std::uint8_t>(dw[0] | 0x04u);
    return writeRcdDword(bus, addr, ch, 0u, 0x31u, dw.data(), 4u, S06ExecutionPolicy::SafeHardwareWrite);
}

int readRcdDfeErrors(R8SmbusI2cTransport &bus,
                     std::uint8_t addr,
                     std::array<std::uint16_t, 8> &chAOut,
                     std::array<std::uint16_t, 8> &chBOut) {
    chAOut.fill(0u);
    chBOut.fill(0u);
    for (std::uint8_t ch = 0u; ch < 2u; ++ch) {
        int rc = enableRcdErrorCounter(bus, addr, ch);
        if (rc != 0) return rc;
        std::array<std::uint16_t, 8> &dst = (ch == 0u) ? chAOut : chBOut;
        // Verified via Capstone on ELF _ZN5RCDRW10get_errors (0x2a5390):
        // DDR5 RCD PG2 RW60 is a hardware auto-incrementing DFE error FIFO (8 reads @ 0x60).
        for (std::size_t pin = 0; pin < 8u; ++pin) {
            std::array<std::uint8_t, 4> dw{{}};
            rc = readRcdDword(bus, addr, ch, 2u, 0x60u, dw);
            if (rc != 0) return rc;
            dst[pin] = readLe16(dw.data());
        }
    }
    return 0;
}

std::string formatRcdDumpText(std::uint8_t addr, const Ddr5RcdSnapshot &snap) {
    std::ostringstream os;
    os << "RCD " << formatHexAddr(addr) << "\n";
    for (std::uint8_t ch = 0u; ch < 2u; ++ch) {
        os << "CH" << (ch == 0u ? "A" : "B") << " PG0 RW00..RW5F:";
        for (std::size_t i = 0; i < snap.chCommon[ch].size(); ++i) {
            if ((i % 16u) == 0u) os << "\n  " << formatHexByte(static_cast<std::uint8_t>(i)) << ":";
            os << " " << formatHexByte(snap.chCommon[ch][i]);
        }
        os << "\n";
    }
    for (std::uint8_t ch = 0u; ch < 2u; ++ch) {
        for (std::uint8_t pg = 0u; pg < 6u; ++pg) {
            os << "CH" << (ch == 0u ? "A" : "B") << " PG" << static_cast<unsigned>(pg) << " RW60..RW7F:";
            for (std::size_t i = 0; i < snap.chPaged[ch][pg].size(); ++i) {
                if ((i % 16u) == 0u) os << "\n  " << formatHexByte(static_cast<std::uint8_t>(0x60u + i)) << ":";
                os << " " << formatHexByte(snap.chPaged[ch][pg][i]);
            }
            os << "\n";
        }
    }
    return os.str();
}

RcdPanelCoordinator::RcdPanelCoordinator()
    : running_{{false, false, false, false}}, errorWindowOpen_(false) {
    lastChA_.fill(0u);
    lastChB_.fill(0u);
}

void RcdPanelCoordinator::setWorkerRunning(unsigned workerIdx, bool running) {
    if (workerIdx < 4u) running_[workerIdx] = running;
}

void RcdPanelCoordinator::setErrorWindowOpen(bool open) {
    errorWindowOpen_ = open;
}

int RcdPanelCoordinator::runWorkingThreadRead(R8SmbusI2cTransport &bus,
                                              std::uint8_t addr,
                                              Ddr5RcdSnapshot &out) {
    running_[0] = true;
    const int rc = readRcdFullSnapshot(bus, addr, out);
    running_[0] = false;
    return rc;
}

int RcdPanelCoordinator::runWritingThreadWrite(R8SmbusI2cTransport &bus,
                                               std::uint8_t addr,
                                               const Ddr5RcdSnapshot &snap,
                                               S06ExecutionPolicy policy) {
    running_[1] = true;
    const int rc = writeRcdFullSnapshot(bus, addr, snap, policy);
    running_[1] = false;
    return rc;
}

int RcdPanelCoordinator::runDumperThread(R8SmbusI2cTransport &bus,
                                         const std::vector<std::uint8_t> &addrs,
                                         std::string &dumpTextOut) {
    running_[2] = true;
    std::ostringstream os;
    for (std::size_t i = 0; i < addrs.size(); ++i) {
        Ddr5RcdSnapshot snap;
        const int rc = readRcdFullSnapshot(bus, addrs[i], snap);
        if (rc != 0) {
            running_[2] = false;
            return rc;
        }
        os << formatRcdDumpText(addrs[i], snap);
    }
    dumpTextOut = os.str();
    running_[2] = false;
    return 0;
}

int RcdPanelCoordinator::runErrorThreadPoll(R8SmbusI2cTransport &bus, std::uint8_t addr) {
    running_[3] = true;
    const int rc = readRcdDfeErrors(bus, addr, lastChA_, lastChB_);
    running_[3] = false;
    return rc;
}

RcdWorkerShutdownReport RcdPanelCoordinator::closeAllBounded(R8Clock &clock,
                                                             unsigned maxPollsPerWorker,
                                                             std::uint32_t pollDelayUs) {
    RcdWorkerShutdownReport rep;
    const unsigned cap = maxPollsPerWorker == 0u ? 1u : maxPollsPerWorker;
    for (unsigned idx = 0; idx < 4u; ++idx) {
        if (idx == 3u && !errorWindowOpen_) continue;
        unsigned p = 0u;
        while (running_[idx] && p < cap) {
            ++p;
            ++rep.polls;
            const int drc = clock.delayUs(pollDelayUs);
            if (drc != 0) {
                rep.error = drc;
                return rep;
            }
        }
        if (running_[idx]) {
            rep.timedOut = true;
            rep.error = -ETIMEDOUT;
            return rep;
        }
    }
    if (errorWindowOpen_) {
        errorWindowOpen_ = false;
        rep.errorWindowClosed = true;
    }
    return rep;
}

// ============================================================================
// 4. Subsystem 4: DIMM Flex 1/2/3
// ============================================================================

std::uint8_t dimmFlexTempEcReg(DimmFlexGen gen, const std::string &boardProduct) {
    switch (gen) {
    case DimmFlexGen::AdlFlex1:
        return 0x02u;
    case DimmFlexGen::ArlFlex2:
        return (boardProduct.find("STRIX") != std::string::npos) ? 0x05u : 0x02u;
    case DimmFlexGen::NvlFlex3:
        return 0x0Du;
    default:
        return 0x02u;
    }
}

int readDimmFlexStatus(R8EcTransport &ec,
                       DimmFlexGen gen,
                       const std::string &boardProduct,
                       DimmFlexStatus &out) {
    std::uint8_t c1 = 0u, c5 = 0u, c6 = 0u, c7 = 0u, temp = 0u;
    int rc = ec.readEcRamByte(1u, 0xC1u, c1);
    if (rc == 0) rc = ec.readEcRamByte(1u, 0xC5u, c5);
    if (rc == 0) rc = ec.readEcRamByte(1u, 0xC6u, c6);
    if (rc == 0) rc = ec.readEcRamByte(1u, 0xC7u, c7);
    if (rc == 0) rc = ec.readEcRamByte(1u, dimmFlexTempEcReg(gen, boardProduct), temp);
    if (rc != 0) return rc;

    out.enabled = ((c1 & 0x01u) != 0u);
    out.activeLevel = (c5 == 0xFFu) ? 0xFFu : static_cast<std::uint8_t>(c5 + 1u);
    out.thresholdL1C = c6;
    out.thresholdL2C = c7;
    out.temperatureC = temp;
    return 0;
}

int setDimmFlexEnable(R8EcTransport &ec, bool enable) {
    return ec.writeEcRamByte(1u, 0xC1u, enable ? 0x01u : 0x00u);
}

int setDimmFlexThresholds(R8EcTransport &ec, std::uint8_t l1C, std::uint8_t l2C) {
    int rc = ec.writeEcRamByte(1u, 0xC6u, l1C);
    if (rc == 0) rc = ec.writeEcRamByte(1u, 0xC7u, l2C);
    return rc;
}

std::string encodeDimmFlexProfileCsv(const std::vector<std::uint32_t> &timings) {
    std::ostringstream os;
    for (std::size_t i = 0; i < timings.size(); ++i) {
        if (i != 0u) os << ",";
        os << timings[i];
    }
    return os.str();
}

int decodeDimmFlexProfileTable(const std::string &csv,
                               std::vector<std::vector<std::uint32_t>> &rowsOut) {
    rowsOut.clear();
    if (csv.find('\0') != std::string::npos) return -EINVAL;

    std::size_t linePos = 0u;
    while (linePos <= csv.size()) {
        const std::size_t nl = csv.find('\n', linePos);
        std::string line = trimAscii(
            nl == std::string::npos ? csv.substr(linePos) : csv.substr(linePos, nl - linePos));
        if (!line.empty()) {
            // Real dimm_flex mem_profile.sav rows terminate with a single trailing comma.
            if (line.back() == ',') {
                line.pop_back();
                line = trimAscii(line);
                if (line.empty()) {
                    rowsOut.clear();
                    return -EINVAL;
                }
            }
            std::vector<std::uint32_t> row;
            std::size_t pos = 0u;
            while (pos <= line.size()) {
                const std::size_t comma = line.find(',', pos);
                const std::string tok = trimAscii(
                    comma == std::string::npos ? line.substr(pos) : line.substr(pos, comma - pos));
                if (tok.empty()) {
                    rowsOut.clear();
                    return -EINVAL;
                }
                std::uint64_t acc = 0u;
                for (std::size_t i = 0; i < tok.size(); ++i) {
                    if (tok[i] < '0' || tok[i] > '9') {
                        rowsOut.clear();
                        return -EINVAL;
                    }
                    acc = acc * 10u + static_cast<std::uint64_t>(tok[i] - '0');
                    if (acc > 0xFFFFFFFFULL) {
                        rowsOut.clear();
                        return -ERANGE;
                    }
                }
                row.push_back(static_cast<std::uint32_t>(acc));
                if (comma == std::string::npos) break;
                pos = comma + 1u;
            }
            rowsOut.push_back(row);
        }
        if (nl == std::string::npos) break;
        linePos = nl + 1u;
    }
    if (rowsOut.empty()) return -EINVAL;
    return 0;
}

int decodeDimmFlexProfileCsv(const std::string &csv, std::vector<std::uint32_t> &out) {
    out.clear();
    std::vector<std::vector<std::uint32_t>> rows;
    const int rc = decodeDimmFlexProfileTable(csv, rows);
    if (rc != 0) return rc;
    for (std::size_t r = 0; r < rows.size(); ++r) {
        out.insert(out.end(), rows[r].begin(), rows[r].end());
    }
    return 0;
}

DimmFlexWorkerCoordinator::DimmFlexWorkerCoordinator(DimmFlexGen gen, S06ExecutionPolicy policy)
    : gen_(gen), policy_(policy), comboIndex_(0), stopRequested_(false), workerBusy_(false) {}

DimmFlexStopReport DimmFlexWorkerCoordinator::stopAndWaitBounded(R8Clock &clock,
                                                                 unsigned maxPolls,
                                                                 std::uint32_t pollDelayUs) {
    DimmFlexStopReport rep;
    stopRequested_.store(true);
    const unsigned cap = maxPolls == 0u ? 1u : maxPolls;
    while (workerBusy_.load() && rep.polls < cap) {
        ++rep.polls;
        const int drc = clock.delayUs(pollDelayUs);
        if (drc != 0) {
            rep.error = drc;
            return rep;
        }
    }
    if (workerBusy_.load()) {
        // Defeats H15: never spins forever at 100% CPU; witness hazard in replay mode.
        if (policy_ == S06ExecutionPolicy::FaithfulElfReplay) {
            rep.spinDeadlockHazardWitnessed = true;
        }
        rep.error = -ETIMEDOUT;
    }
    return rep;
}

// ============================================================================
// 5. Subsystem 5: Memory Timings (ARL / NVL / GNR)
// ============================================================================

int resolveIntelMchbar(R8LowLevelBus &bus, bool isNvl, std::uint64_t &mchbarOut) {
    mchbarOut = 0u;
    std::uint32_t pciId = 0u;
    int rc = bus.pciRead(0u, 0u, 0u, 0x00u, 4, pciId);
    if (rc != 0) return rc;
    if (pciId == 0xFFFFFFFFu || static_cast<std::uint16_t>(pciId & 0xFFFFu) != 0x8086u) {
        return -ENODEV;
    }
    std::uint32_t lo = 0u;
    rc = bus.pciRead(0u, 0u, 0u, 0x48u, 4, lo);
    if (rc != 0) return rc;
    if (lo == 0xFFFFFFFFu) return -ENODEV;
    std::uint64_t base = static_cast<std::uint64_t>(lo & ~1u);
    if (isNvl) {
        std::uint32_t hi = 0u;
        rc = bus.pciRead(0u, 0u, 0u, 0x4Cu, 4, hi);
        if (rc != 0) return rc;
        if (hi == 0xFFFFFFFFu) return -ENODEV;
        base |= (static_cast<std::uint64_t>(hi) << 32u);
    }
    if (base == 0u) return -ENODEV;
    mchbarOut = base;
    return 0;
}

int readDynamicFreqSagv(R8LowLevelBus &bus,
                        const NvlSagvConfig &cfg,
                        S06ExecutionPolicy policy,
                        std::uint8_t &pointOut) {
    pointOut = 0u;
    if (policy == S06ExecutionPolicy::SafeHardwareWrite && cfg.mchbar == 0u) {
        return -EINVAL;
    }

    // H01: SafeHardwareWrite ALWAYS composes mchbar + 0x5da4; FaithfulElfReplay
    // reproduces RW_MMIO::Wr_MMIO missing-base_addr defect (writes physical 0x5da4).
    int rc = (policy == S06ExecutionPolicy::FaithfulElfReplay)
                 ? bus.memWrite(0x5DA4u, 4, 0x80000022u)
                 : r8MmioWrite(bus, cfg.mchbar, 0x5DA4u, 4, 0x80000022u);
    if (rc != 0) return rc;

    const unsigned limit = cfg.maxDynamicFreqPolls == 0u ? 1u : cfg.maxDynamicFreqPolls;
    bool ready = false;
    for (unsigned i = 0; i < limit; ++i) {
        std::uint64_t st = 0u;
        rc = r8MmioRead(bus, cfg.mchbar, 0x5DA4u, 4, st);
        if (rc != 0) return rc;
        if ((st & 0x80000000ULL) == 0u) {
            ready = true;
            break;
        }
        const int drc = bus.clock().delayUs(cfg.pollDelayUs);
        if (drc != 0) return drc;
    }
    if (!ready) return -ETIMEDOUT;

    std::uint64_t data = 0u;
    rc = r8MmioRead(bus, cfg.mchbar, 0x5DA0u, 4, data);
    if (rc != 0) return rc;
    pointOut = static_cast<std::uint8_t>(data & 0xFFu);
    return 0;
}

int writeDynamicFreqSagv(R8LowLevelBus &bus,
                         const NvlSagvConfig &cfg,
                         S06ExecutionPolicy policy,
                         std::uint8_t point) {
    if (policy == S06ExecutionPolicy::SafeHardwareWrite && cfg.mchbar == 0u) {
        return -EINVAL;
    }

    int rc = 0;
    if (policy == S06ExecutionPolicy::FaithfulElfReplay) {
        // H01: Missing base_addr on Wr_MMIO writes physical 0x5da0 and 0x5da4.
        rc = bus.memWrite(0x5DA0u, 4, point);
        if (rc == 0) rc = bus.memWrite(0x5DA4u, 4, 0x80000122u);
    } else {
        rc = r8MmioWrite(bus, cfg.mchbar, 0x5DA0u, 4, point);
        if (rc == 0) rc = r8MmioWrite(bus, cfg.mchbar, 0x5DA4u, 4, 0x80000122u);
    }
    if (rc != 0) return rc;

    const unsigned limit = cfg.maxDynamicFreqPolls == 0u ? 1u : cfg.maxDynamicFreqPolls;
    for (unsigned i = 0; i < limit; ++i) {
        std::uint64_t st = 0u;
        rc = r8MmioRead(bus, cfg.mchbar, 0x5DA4u, 4, st);
        if (rc != 0) return rc;
        if ((st & 0x80000000ULL) == 0u) return 0;
        const int drc = bus.clock().delayUs(cfg.pollDelayUs);
        if (drc != 0) return drc;
    }
    return -ETIMEDOUT;
}

int readNvlTimingMailbox(R8LowLevelBus &bus,
                         const NvlSagvConfig &cfg,
                         std::uint8_t reg,
                         std::uint8_t target,
                         int shift,
                         std::uint64_t mask,
                         S06ExecutionPolicy policy,
                         std::uint32_t &out,
                         bool *sagvSwitchedOut) {
    out = 0u;
    if (sagvSwitchedOut) *sagvSwitchedOut = false;
    if (shift < 0 || shift >= 64) return -EINVAL;

    std::uint8_t curPt = 0u;
    int rc = readDynamicFreqSagv(bus, cfg, policy, curPt);
    if (rc != 0) return rc;

    const std::uint8_t reqPt = static_cast<std::uint8_t>(target >> 5u);
    bool switched = false;
    if (reqPt == curPt) {
        const std::uint8_t altPt = (curPt == 3u) ? 1u : static_cast<std::uint8_t>(curPt + 1u);
        rc = writeDynamicFreqSagv(bus, cfg, policy, altPt);
        if (rc != 0) return rc;
        switched = true;
        if (sagvSwitchedOut) *sagvSwitchedOut = true;
    }

    const std::uint32_t hi =
        0x8000001Eu | (static_cast<std::uint32_t>(reg) << 8u) | (static_cast<std::uint32_t>(target) << 16u);
    rc = bus.msrWrite(0u, 0x150u, static_cast<std::uint64_t>(hi) << 32u);

    std::uint64_t raw = 0u;
    if (rc == 0) {
        rc = pollOcMailboxMsr(bus, cfg.maxMsrPolls, cfg.pollDelayUs, raw);
    }
    if (rc == 0) {
        // R8 Delta #2 (0x24e792): one extra Rdmsr(0x150) after poll completion.
        rc = bus.msrRead(0u, 0x150u, raw);
    }

    if (switched) {
        const int restoreRc = writeDynamicFreqSagv(bus, cfg, policy, curPt);
        if (rc == 0 && restoreRc != 0) rc = restoreRc;
    }
    if (rc != 0) return rc;

    out = static_cast<std::uint32_t>((raw >> static_cast<unsigned>(shift)) & mask);
    return 0;
}

std::uint32_t encodeGear2Timing(std::uint32_t value) {
    // Exact match to ELF ((u + 1) - ((u & 1) == 0)) >> 1 = ceil(u / 2), overflow-safe.
    return (value >> 1u) + (value & 1u);
}

std::uint32_t encodeGeardownTimingValue(std::uint32_t value, bool geardownEnabled) {
    return geardownEnabled ? encodeGear2Timing(value) : value;
}

int writeTimingMailbox(R8LowLevelBus &bus,
                       bool isNvl,
                       unsigned uiIndex,
                       std::uint8_t reg,
                       std::uint8_t target,
                       int shift,
                       std::uint64_t mask,
                       std::uint32_t value,
                       S06ExecutionPolicy policy,
                       bool &skippedOut,
                       unsigned maxMsrPolls,
                       bool geardownEnabled) {
    skippedOut = false;
    if (shift < 0 || shift >= 32 || mask == 0u) return -EINVAL;

    // R8 Delta #4 (0x686dd6): NVL silently skips UI index 0x3D (61 = tRPPB).
    if (isNvl && uiIndex == 0x3Du) {
        skippedOut = true;
        return 0;
    }

    // D10-R10-02: apply GearDown ceil(v/2) scaling, then reject/saturate overflow instead of wrapping.
    std::uint32_t effectiveVal = encodeGeardownTimingValue(value, geardownEnabled);
    if (static_cast<std::uint64_t>(effectiveVal) > mask) {
        if (policy == S06ExecutionPolicy::SafeHardwareWrite) {
            return -ERANGE;
        }
        effectiveVal = static_cast<std::uint32_t>(mask & 0xFFFFFFFFULL);
    }

    // Read-modify-write via OC Mailbox MSR 0x150 (0x8000001E read, 0x8000001F write).
    const std::uint32_t rdHi =
        0x8000001Eu | (static_cast<std::uint32_t>(reg) << 8u) | (static_cast<std::uint32_t>(target) << 16u);
    int rc = bus.msrWrite(0u, 0x150u, static_cast<std::uint64_t>(rdHi) << 32u);
    std::uint64_t oldMsr = 0u;
    if (rc == 0) rc = pollOcMailboxMsr(bus, maxMsrPolls, 1u, oldMsr);
    if (rc == 0 && isNvl) {
        // D10-R10-02 / nvl_memtime::on_pushButton_clicked (0x686aa0): extra Rdmsr(0x150) after GET poll.
        rc = bus.msrRead(0u, 0x150u, oldMsr);
    }
    if (rc != 0) return rc;

    const std::uint32_t oldLo = static_cast<std::uint32_t>(oldMsr & 0xFFFFFFFFULL);
    const std::uint32_t shiftedMask = static_cast<std::uint32_t>((mask << static_cast<unsigned>(shift)) & 0xFFFFFFFFULL);
    const std::uint32_t newLo =
        (oldLo & (~shiftedMask)) |
        static_cast<std::uint32_t>(((static_cast<std::uint64_t>(effectiveVal) & mask) << static_cast<unsigned>(shift)) & 0xFFFFFFFFULL);

    const std::uint32_t wrHi =
        0x8000001Fu | (static_cast<std::uint32_t>(reg) << 8u) | (static_cast<std::uint32_t>(target) << 16u);
    const std::uint64_t wrMsr = (static_cast<std::uint64_t>(wrHi) << 32u) | static_cast<std::uint64_t>(newLo);
    rc = bus.msrWrite(0u, 0x150u, wrMsr);
    if (rc != 0) return rc;

    // H16: ARL FaithfulElfReplay omits post-write MSR 0x150 busy poll; NVL & SafeHardwareWrite always poll.
    if (isNvl || policy == S06ExecutionPolicy::SafeHardwareWrite) {
        std::uint64_t st = 0u;
        rc = pollOcMailboxMsr(bus, maxMsrPolls, 1u, st);
        if (rc == 0 && isNvl) {
            rc = bus.msrRead(0u, 0x150u, st); // NVL extra Rdmsr(0x150)
        }
    }
    return rc;
}

int writeSplitTrdpdenMailbox(R8LowLevelBus &bus,
                             bool isNvl,
                             std::uint8_t loReg,
                             std::uint8_t loTarget,
                             int loShift,
                             std::uint64_t loMask,
                             std::uint8_t hiReg,
                             std::uint8_t hiTarget,
                             int hiShift,
                             std::uint64_t hiMask,
                             unsigned hiShiftValue,
                             std::uint32_t combinedValue,
                             S06ExecutionPolicy policy,
                             unsigned maxMsrPolls,
                             bool geardownEnabled) {
    if (hiShiftValue >= 32u || loMask == 0u || hiMask == 0u) return -EINVAL;
    std::uint64_t effectiveVal = encodeGeardownTimingValue(combinedValue, geardownEnabled);
    const std::uint64_t maxCombined = loMask | (hiMask << hiShiftValue);
    if (effectiveVal > maxCombined) {
        if (policy == S06ExecutionPolicy::SafeHardwareWrite) {
            return -ERANGE;
        }
        effectiveVal = maxCombined;
    }

    bool skippedLo = false;
    bool skippedHi = false;
    const std::uint32_t loPart = static_cast<std::uint32_t>(effectiveVal & loMask);
    const std::uint32_t hiPart = static_cast<std::uint32_t>((effectiveVal >> hiShiftValue) & hiMask);
    int rc = writeTimingMailbox(bus, isNvl, 0x21u, loReg, loTarget, loShift, loMask, loPart, policy, skippedLo, maxMsrPolls, false);
    if (rc == 0) {
        rc = writeTimingMailbox(bus, isNvl, 0x21u, hiReg, hiTarget, hiShift, hiMask, hiPart, policy, skippedHi, maxMsrPolls, false);
    }
    return rc;
}

int writeRtlIolMailbox(R8LowLevelBus &bus,
                       bool isNvl,
                       std::uint8_t mc,
                       std::uint8_t ch,
                       const std::array<std::uint8_t, 4> &rtlBytes,
                       const std::array<std::uint8_t, 8> &iolNibbles,
                       S06ExecutionPolicy policy,
                       unsigned maxMsrPolls) {
    if (mc > 1u || ch > 1u) return -EINVAL;
    const std::uint32_t slotShift = static_cast<std::uint32_t>(mc * 2u + ch + 1u) << 16u;

    std::uint32_t rtlLo = 0u;
    for (unsigned i = 0; i < 4u; ++i) {
        rtlLo |= static_cast<std::uint32_t>(rtlBytes[i]) << (i * 8u);
    }
    std::uint32_t iolLo = 0u;
    for (unsigned i = 0; i < 8u; ++i) {
        if (policy == S06ExecutionPolicy::SafeHardwareWrite && iolNibbles[i] > 0x0Fu) {
            return -ERANGE;
        }
        const std::uint32_t nib = (iolNibbles[i] > 0x0Fu) ? 0x0Fu : static_cast<std::uint32_t>(iolNibbles[i]);
        iolLo |= nib << (i * 4u);
    }

    const std::uint32_t rtlHi = 0x8000101Fu | slotShift;
    const std::uint32_t iolHi = (isNvl ? 0x8000111Fu : 0x8000121Fu) | slotShift;

    int rc = bus.msrWrite(0u, 0x150u, (static_cast<std::uint64_t>(rtlHi) << 32u) | rtlLo);
    if (rc == 0 && (isNvl || policy == S06ExecutionPolicy::SafeHardwareWrite)) {
        std::uint64_t st = 0u;
        rc = pollOcMailboxMsr(bus, maxMsrPolls, 1u, st);
        if (rc == 0 && isNvl) rc = bus.msrRead(0u, 0x150u, st);
    }
    if (rc != 0) return rc;

    rc = bus.msrWrite(0u, 0x150u, (static_cast<std::uint64_t>(iolHi) << 32u) | iolLo);
    if (rc == 0 && (isNvl || policy == S06ExecutionPolicy::SafeHardwareWrite)) {
        std::uint64_t st = 0u;
        rc = pollOcMailboxMsr(bus, maxMsrPolls, 1u, st);
        if (rc == 0 && isNvl) rc = bus.msrRead(0u, 0x150u, st);
    }
    return rc;
}

std::string formatNvlTimingValue(unsigned uiIndex, std::uint64_t rawValue, bool r8Format) {
    // R8 Delta #3 (0x6836d7..0x683795): UI index 5 (CR): 0 -> "1", non-zero -> "2".
    if (r8Format && uiIndex == 5u) {
        return (rawValue == 0u) ? "1" : "2";
    }
    return std::to_string(rawValue);
}

bool decodeOdtMatrixEnabled(std::uint32_t mchbarE088, bool isNvl) {
    return isNvl ? ((mchbarE088 & 0x00000100u) != 0u)
                 : ((mchbarE088 & 0x01000000u) != 0u);
}

bool decodeNvlGeardownEnabled(std::uint32_t mchbarE088) {
    return (mchbarE088 & 0x00000001u) != 0u;
}

int readIntelMemoryFreqReg(R8LowLevelBus &bus, std::uint64_t mchbar, std::uint32_t &out) {
    out = 0u;
    if (mchbar == 0u) return -EINVAL;
    std::uint64_t v = 0u;
    const int rc = r8MmioRead(bus, mchbar, 0x13D98u, 4, v);
    if (rc == 0) out = static_cast<std::uint32_t>(v & 0xFFFFFFFFULL);
    return rc;
}

std::uint64_t computeGnrActualTiming(const std::string &fieldName,
                                     std::uint64_t raw,
                                     int cmdRate) {
    const std::uint64_t cr = (cmdRate > 0) ? static_cast<std::uint64_t>(cmdRate) : 0u;
    if (fieldName == "T_CL" || fieldName == "T_RCD_WR" ||
        fieldName == "T_RCD_RD" || fieldName == "T_RAS") {
        return raw * 2u;
    }
    if (fieldName == "T_RP") {
        return raw * 2u + cr;
    }
    if (fieldName == "T_RTP") {
        return (raw >= cr) ? (raw - cr) : 0u;
    }
    if (fieldName == "T_FAW") {
        return raw + 4u;
    }
    if (fieldName == "T_RRD_L" || fieldName == "T_RRD_S") {
        return raw + 2u;
    }
    if (fieldName == "CMD_RATE") {
        return cr;
    }
    return raw;
}

int readGnrChannelTrainingRegs(R8LowLevelBus &bus,
                               std::uint64_t mcBar,
                               GnrChannelTrainingRegs &out) {
    out = GnrChannelTrainingRegs();
    if (mcBar == 0u) return -EINVAL;
    for (std::size_t i = 0; i < 4u; ++i) {
        std::uint64_t v = 0u;
        int rc = r8MmioRead(bus, mcBar, 0x3F10u + 4u * i, 4, v);
        if (rc != 0) return rc;
        out.rtl[i] = static_cast<std::uint32_t>(v & 0xFFFFFFFFULL);

        rc = r8MmioRead(bus, mcBar, 0x3F30u + 4u * i, 4, v);
        if (rc != 0) return rc;
        out.iol[i] = static_cast<std::uint32_t>(v & 0xFFFFFFFFULL);

        rc = r8MmioRead(bus, mcBar, 0x3F40u + 4u * i, 4, v);
        if (rc != 0) return rc;
        out.iocomp[i] = static_cast<std::uint32_t>(v & 0xFFFFFFFFULL);
    }
    return 0;
}

SprImcDimmSlot::SprImcDimmSlot()
    : mc(0u), channel(0u), slot(0u), populated(false), ranks(0u), dimmmtrRaw(0u) {}

SprImcController::SprImcController()
    : index(0u),
      enabled(false),
      clockGated(false),
      barRegRaw(0u),
      memBar(0u),
      mcmtrRaw(0u),
      closePage(false),
      eccEnabled(false),
      normalMode(false),
      dimmSlots() {}

SprImcTopology::SprImcTopology()
    : uboxBus(0u),
      uboxPciId(0u),
      mmioBaseReg(0u),
      mmioBase(0u),
      mcs(),
      populatedDimms(),
      eccEnabled(false) {}

int readSprImcTopology(R8LowLevelBus &bus, SprImcTopology &out) {
    out = SprImcTopology();
    const int chk = bus.checkpoint();
    if (chk != 0) return chk;

    static const unsigned kUncoreBuses[4] = {0xFEu, 0x7Eu, 0x3Eu, 0x1Eu};
    bool foundUbox = false;
    unsigned uboxBus = 0u;
    std::uint32_t uboxPciId = 0u;
    for (std::size_t i = 0; i < 4u; ++i) {
        std::uint32_t id = 0u;
        const int rc = bus.pciRead(kUncoreBuses[i], 0u, 1u, 0x00u, 4, id);
        if (rc == 0 && id == 0x32518086u) {
            foundUbox = true;
            uboxBus = kUncoreBuses[i];
            uboxPciId = id;
            break;
        }
    }
    if (!foundUbox) return -ENODEV;

    std::uint32_t d0 = 0u;
    int rc = bus.pciRead(uboxBus, 0u, 1u, 0xD0u, 4, d0);
    if (rc != 0) return rc;
    if (d0 == 0xFFFFFFFFu) return -ENODEV;
    const std::uint64_t mmioBase = static_cast<std::uint64_t>(d0 & 0x1FFFFFFFu) << 23u;
    if (mmioBase == 0u) return -ENODEV;

    out.uboxBus = static_cast<std::uint8_t>(uboxBus);
    out.uboxPciId = uboxPciId;
    out.mmioBaseReg = d0;
    out.mmioBase = mmioBase;

    for (std::uint8_t mc = 0u; mc < 4u; ++mc) {
        SprImcController &ctrl = out.mcs[mc];
        ctrl.index = mc;

        std::uint32_t barReg = 0u;
        rc = bus.pciRead(uboxBus, 0u, 1u, static_cast<std::uint16_t>(0xD8u + mc * 4u), 4, barReg);
        if (rc != 0) return rc;
        ctrl.barRegRaw = barReg;
        if (barReg == 0xFFFFFFFFu || (barReg & 0x80000000u) == 0u) {
            ctrl.enabled = false;
            continue;
        }
        ctrl.enabled = true;
        ctrl.memBar = mmioBase | (static_cast<std::uint64_t>(barReg & 0x7FFu) << 12u);

        std::uint64_t mcmtr64 = 0u;
        rc = r8MmioRead(bus, ctrl.memBar, 0x20EF8u, 4, mcmtr64);
        if (rc != 0) return rc;
        const std::uint32_t mcmtr = static_cast<std::uint32_t>(mcmtr64 & 0xFFFFFFFFULL);
        ctrl.mcmtrRaw = mcmtr;
        if (mcmtr == 0xFFFFFFFFu) {
            ctrl.clockGated = true;
            continue;
        }
        if (mcmtr != 0u) {
            ctrl.closePage = (mcmtr & 0x01u) != 0u;
            ctrl.eccEnabled = (mcmtr & 0x04u) != 0u;
            ctrl.normalMode = (mcmtr & 0x08u) != 0u;
        }

        bool gated = false;
        for (std::uint8_t ch = 0u; ch < 2u && !gated; ++ch) {
            for (std::uint8_t slot = 0u; slot < 2u; ++slot) {
                const std::uint64_t off =
                    0x2080Cu + static_cast<std::uint64_t>(ch) * 0x8000u +
                    static_cast<std::uint64_t>(slot) * 4u;
                std::uint64_t dimm64 = 0u;
                rc = r8MmioRead(bus, ctrl.memBar, off, 4, dimm64);
                if (rc != 0) return rc;
                const std::uint32_t raw = static_cast<std::uint32_t>(dimm64 & 0xFFFFFFFFULL);

                SprImcDimmSlot &ds = ctrl.dimmSlots[ch][slot];
                ds.mc = mc;
                ds.channel = ch;
                ds.slot = slot;
                ds.dimmmtrRaw = raw;

                if (raw == 0xFFFFFFFFu) {
                    if (ch == 0u && slot == 0u && mcmtr == 0u) {
                        ctrl.clockGated = true;
                        gated = true;
                        break;
                    }
                    ds.populated = false;
                    ds.ranks = 0u;
                } else if ((raw & 0x8000u) != 0u) {
                    ds.populated = true;
                    ds.ranks = static_cast<std::uint8_t>(((raw >> 12u) & 0x03u) + 1u);
                    out.populatedDimms.push_back(ds);
                }
            }
        }
        if (!ctrl.clockGated && ctrl.eccEnabled) {
            out.eccEnabled = true;
        }
    }
    return 0;
}

// ============================================================================
// 6. Subsystem 6: Hidden DRAM Tuners
// ============================================================================

int normalizeDramTunerPathChecked(const std::string &rawPath,
                                  S06ExecutionPolicy policy,
                                  std::string &out) {
    out.clear();
    if (policy == S06ExecutionPolicy::FaithfulElfReplay) {
        out = rawPath;
        return 0;
    }
    if (rawPath.empty()) return -EINVAL;
    std::string norm = rawPath;
    for (std::size_t i = 0; i < norm.size(); ++i) {
        if (norm[i] == '\0') return -EINVAL;
        if (norm[i] == '\\') norm[i] = '/';
    }
    // Reject absolute paths (leading '/' or Windows drive prefix like "C:").
    if (norm[0] == '/' || (norm.size() >= 2u && norm[1] == ':')) {
        return -EINVAL;
    }
    // Reject any ".." path traversal segment.
    std::size_t pos = 0u;
    while (pos <= norm.size()) {
        const std::size_t slash = norm.find('/', pos);
        const std::string seg =
            (slash == std::string::npos) ? norm.substr(pos) : norm.substr(pos, slash - pos);
        if (seg == "..") return -EINVAL;
        if (slash == std::string::npos) break;
        pos = slash + 1u;
    }
    out = norm;
    return 0;
}

std::string normalizeDramTunerPath(const std::string &rawPath, S06ExecutionPolicy policy) {
    std::string out;
    if (normalizeDramTunerPathChecked(rawPath, policy, out) != 0) {
        return std::string();
    }
    return out;
}

int parseMrcRegDefines(const std::string &text, std::vector<MrcRegDefineEntry> &out) {
    out.clear();
    std::istringstream is(text);
    std::string line;
    while (std::getline(is, line)) {
        const std::string t = trimAscii(line);
        if (t.compare(0u, 7u, "#define") != 0) continue;
        if (t.size() == 7u || (t[7] != ' ' && t[7] != '\t')) continue;
        std::istringstream ls(t.substr(7u));
        std::string name;
        std::string valTok;
        if (!(ls >> name >> valTok)) {
            out.clear();
            return -EINVAL;
        }
        std::uint64_t val = 0u;
        const std::uint64_t kMaxU64 = std::numeric_limits<std::uint64_t>::max();
        if (valTok.size() > 2u && valTok[0] == '0' && (valTok[1] == 'x' || valTok[1] == 'X')) {
            for (std::size_t i = 2u; i < valTok.size(); ++i) {
                const char c = valTok[i];
                unsigned d = 16u;
                if (c >= '0' && c <= '9') d = static_cast<unsigned>(c - '0');
                else if (c >= 'a' && c <= 'f') d = static_cast<unsigned>(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') d = static_cast<unsigned>(c - 'A' + 10);
                else {
                    out.clear();
                    return -EINVAL;
                }
                if (val > (kMaxU64 >> 4u)) {
                    out.clear();
                    return -ERANGE;
                }
                val = (val << 4u) | static_cast<std::uint64_t>(d);
            }
        } else {
            for (std::size_t i = 0; i < valTok.size(); ++i) {
                if (valTok[i] < '0' || valTok[i] > '9') {
                    out.clear();
                    return -EINVAL;
                }
                const std::uint64_t d = static_cast<std::uint64_t>(valTok[i] - '0');
                if (val > (kMaxU64 - d) / 10u) {
                    out.clear();
                    return -ERANGE;
                }
                val = val * 10u + d;
            }
        }
        MrcRegDefineEntry entry;
        entry.name = name;
        entry.value = val;
        out.push_back(entry);
    }
    return 0;
}

const std::vector<GnrTunerStringDelta> &gnrSpR8TunerStringDeltas() {
    static const std::vector<GnrTunerStringDelta> kDeltas = {
        {"PDM_CURRENT_STATE_RANK2",
         "PDM_CURRENT_STATE_RANK3", 3u},
        {"CTLE Constant-gm stage gain control (RXBIAS_RXGAIN_CTL)",
         "Rxbias RX Xtalk gain enable (RXBIAS_RX_XTALK_GMCTRL)", 1u},
        {"Tx DQ Delay Adjust (TXDQ_DLY_ADJ)",
         "LDO per nibble delay conrol (LDO_DLY_CTRL)", 1u},
        {"DFE pbias trim (DFE_PBIAS_TRIM)",
         "DFE nbias VOC trim (DFE_NBIAS_VOC_TRIM)", 1u}
    };
    return kDeltas;
}

const std::vector<std::string> &gnrDramTunerTabNames() {
    static const std::vector<std::string> kTabs = {
        "DDRINTF", "DDRCC0", "DDRCC1", "DDRD1", "DDRCLK", "DDRD0"
    };
    return kTabs;
}

const std::vector<std::string> &nvlDramTunerTabNames() {
    static const std::vector<std::string> kTabs = {
        "NVL_GROUP_0", "NVL_GROUP_1", "NVL_GROUP_2", "NVL_GROUP_3"
    };
    return kTabs;
}

// ============================================================================
// 7. Modular Offline Capture Decoders (12 Actions for r84S06Actions())
// ============================================================================

namespace {

using capture_json::Json;
using capture_json::check;

bool jsonBool(const Json &obj, const char *key, bool defVal = false) {
    if (!obj.has(key)) return defVal;
    const auto &v = obj.at(key);
    check(v.kind == Json::Boolean, "Expected JSON boolean");
    return v.text == "true";
}

std::string jsonStr(const Json &obj, const char *key, const std::string &defVal = std::string()) {
    if (!obj.has(key)) return defVal;
    const auto &v = obj.at(key);
    check(v.kind == Json::String, "Expected JSON string");
    return v.text;
}

unsigned jsonUint(const Json &obj, const char *key, unsigned maxVal, unsigned defVal = 0u) {
    if (!obj.has(key)) return defVal;
    return capture_json::uint(obj.at(key), maxVal);
}

std::vector<std::uint8_t> jsonByteArray(const Json &obj, const char *key, std::size_t maxLen) {
    std::vector<std::uint8_t> out;
    if (!obj.has(key)) return out;
    const auto &arr = obj.at(key);
    check(arr.kind == Json::Array && arr.items.size() <= maxLen, "Expected bounded byte array");
    out.reserve(arr.items.size());
    for (std::size_t i = 0; i < arr.items.size(); ++i) {
        out.push_back(static_cast<std::uint8_t>(capture_json::uint(arr.items[i], 255u)));
    }
    return out;
}

S06ExecutionPolicy parsePolicy(const Json &inputs) {
    const std::string p = jsonStr(inputs, "policy", "safe");
    if (p == "safe") return S06ExecutionPolicy::SafeHardwareWrite;
    if (p == "replay") return S06ExecutionPolicy::FaithfulElfReplay;
    check(false, "Expected policy to be \"safe\" or \"replay\"");
    return S06ExecutionPolicy::SafeHardwareWrite;
}

std::string overrideOrDefault(const std::map<std::string, std::string> *edits,
                              const char *key,
                              const std::string &fallback) {
    if (!edits) return fallback;
    const auto it = edits->find(key);
    return (it != edits->end()) ? it->second : fallback;
}

unsigned parseDecimalStrict(const std::string &s, unsigned maxVal) {
    check(!s.empty(), "Expected unsigned decimal integer");
    std::uint64_t acc = 0u;
    for (std::size_t i = 0; i < s.size(); ++i) {
        check(s[i] >= '0' && s[i] <= '9', "Expected decimal digits");
        acc = acc * 10u + static_cast<std::uint64_t>(s[i] - '0');
        check(acc <= maxVal, "Decimal integer out of range");
    }
    return static_cast<unsigned>(acc);
}

void rejectEditsOnReadOnly(const std::map<std::string, std::string> *edits) {
    check(!edits || edits->empty(), "Read-only S06 capture action rejects edits");
}

// Offline deterministic mocks used strictly inside offline capture decoders (zero live hardware).
class OfflineClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override { now_ += us; return 0; }
private:
    std::uint64_t now_ = 0u;
};

class OfflineSmbus final : public R8SmbusI2cTransport {
public:
    std::map<std::uint16_t, std::uint8_t> regs; // (addr << 8) | reg
    std::vector<std::pair<std::uint8_t, std::uint8_t>> writes;
    R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *) override {
        for (const auto &kv : regs) {
            if ((kv.first >> 8u) == address) return R8BusProbeStatus::Hit;
        }
        return R8BusProbeStatus::Miss;
    }
    int readByte(std::uint8_t address, std::uint8_t command, std::uint8_t &out, R8BusStatus *) override {
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(address) << 8u) | command);
        const auto it = regs.find(key);
        out = (it != regs.end()) ? it->second : 0u;
        return 0;
    }
    int writeByte(std::uint8_t address, std::uint8_t command, std::uint8_t value, R8BusStatus *) override {
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(address) << 8u) | command);
        regs[key] = value;
        writes.push_back(std::make_pair(command, value));
        return 0;
    }
    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *) override { out = 0u; return -ENOTSUP; }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *) override { return -ENOTSUP; }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t, std::uint8_t *, std::size_t, R8BusStatus *) override { return -ENOTSUP; }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t, const std::uint8_t *, std::size_t, R8BusStatus *) override { return -ENOTSUP; }
    int resetController() override { return 0; }
};

class OfflineEc final : public R8EcTransport {
public:
    std::map<std::uint16_t, std::uint8_t> ram; // (bank << 8) | off
    int readEcRamByte(std::uint8_t bank, std::uint8_t off, std::uint8_t &out) override {
        const auto it = ram.find(static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | off));
        out = (it != ram.end()) ? it->second : 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t off, std::uint8_t val) override {
        ram[static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | off)] = val;
        return 0;
    }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0u; return -ENOTSUP; }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return -ENOTSUP; }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }
};

class OfflineBus final : public R8LowLevelBus {
public:
    OfflineClock clk;
    std::map<std::uint64_t, std::uint64_t> mem;
    std::map<std::uint32_t, std::uint64_t> msr;
    unsigned ioWriteCount = 0u;
    unsigned msrWriteCount = 0u;
    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0u; return 0; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { ++ioWriteCount; return 0; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0u; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }
    int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
        const auto it = mem.find(phys);
        out = (it != mem.end()) ? it->second : 0u;
        return 0;
    }
    int memWrite(std::uint64_t phys, int, std::uint64_t value) override {
        mem[phys] = value;
        if ((phys & 0xFFFFu) == 0x5DA4u) {
            mem[phys] = value & 0x7FFFFFFFULL; // Immediately clear RUN_BUSY
            if (value == 0x80000122u) {
                const std::uint64_t dataAddr = phys - 4u;
                (void)mem[dataAddr];
            }
        }
        return 0;
    }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override { out = 0u; return 0; }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { return 0; }
    int msrRead(unsigned, std::uint32_t reg, std::uint64_t &out) override {
        const auto it = msr.find(reg);
        out = (it != msr.end()) ? (it->second & 0x7FFFFFFFFFFFFFFFULL) : 0u;
        return 0;
    }
    int msrWrite(unsigned, std::uint32_t reg, std::uint64_t value) override {
        ++msrWriteCount;
        if ((value >> 32u) & 0x1u) {
            msr[reg] = value & 0xFFFFFFFFULL;
        }
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { CpuIdReply r; return r; }
    R8Clock &clock() override { return clk; }
};

class OfflineSpd5118 final : public R8Spd5118Transport {
public:
    OfflineClock clk;
    bool biosWpLocked = false;
    std::uint8_t mr11 = 0u;
    std::uint8_t hwLocked12 = 0u;
    std::uint8_t hwLocked13 = 0u;
    std::array<std::uint8_t, 64> mr;
    std::array<std::uint8_t, 1024> nvm;
    OfflineSpd5118() { mr.fill(0u); nvm.fill(0u); }
    int readHubReg(std::uint8_t, std::uint8_t reg, std::uint8_t &out) override {
        if (reg == 0x0Bu) { out = mr11; return 0; }
        if (reg == 0x0Cu) { out = static_cast<std::uint8_t>(mr[0x0Cu] | hwLocked12); return 0; }
        if (reg == 0x0Du) { out = static_cast<std::uint8_t>(mr[0x0Du] | hwLocked13); return 0; }
        out = (reg < 64u) ? mr[reg] : 0u;
        return 0;
    }
    int writeHubReg(std::uint8_t, std::uint8_t reg, std::uint8_t val) override {
        if (biosWpLocked) return 0;
        if (reg == 0x0Bu) { mr11 = val; return 0; }
        if (reg < 64u) mr[reg] = val;
        return 0;
    }
    int readNvmByte(std::uint8_t, std::uint8_t reg, std::uint8_t &out) override {
        const std::size_t off = static_cast<std::size_t>(mr11 & 0x07u) * 128u + static_cast<std::size_t>(reg & 0x7Fu);
        out = (off < 1024u) ? nvm[off] : 0u;
        return 0;
    }
    int writeNvmByte(std::uint8_t, std::uint8_t reg, std::uint8_t val) override {
        const std::size_t off = static_cast<std::size_t>(mr11 & 0x07u) * 128u + static_cast<std::size_t>(reg & 0x7Fu);
        if (off < 1024u) nvm[off] = val;
        return 0;
    }
    R8Clock &clock() override { return clk; }
};

// Action 1: global / s06-route-dispatch (read-only)
void decodeS06RouteDispatch(const Json &inputs, BoardPanelResult &result,
                            const std::map<std::string, std::string> *edits) {
    rejectEditsOnReadOnly(edits);
    const S06ExecutionPolicy pol = parsePolicy(inputs);
    const std::string mwAction = jsonStr(inputs, "mainwindow_action", "actionDDR5_PMIC");

    S06PlatformContext ctx;
    ctx.isAmd14b5 = jsonBool(inputs, "is_amd_14b5");
    ctx.isAmd14d8 = jsonBool(inputs, "is_amd_14d8");
    ctx.isAmd14e8 = jsonBool(inputs, "is_amd_14e8");
    ctx.isAmd14a4 = jsonBool(inputs, "is_amd_14a4");
    ctx.isShimada = jsonBool(inputs, "is_shimada");
    ctx.isGranite = jsonBool(inputs, "is_granite");
    ctx.isGpt = jsonBool(inputs, "is_gpt");
    ctx.isTr5Es = jsonBool(inputs, "is_tr5_es");
    ctx.isNvl = jsonBool(inputs, "is_nvl");
    ctx.isArl = jsonBool(inputs, "is_arl");
    ctx.isGnrSp = jsonBool(inputs, "is_gnr_sp");
    ctx.isAdl = jsonBool(inputs, "is_adl");
    ctx.isRkl = jsonBool(inputs, "is_rkl");
    ctx.isDdr5 = jsonBool(inputs, "is_ddr5", true);
    ctx.pmicBus2Addrs = jsonByteArray(inputs, "pmic_bus2_addrs", 8u);
    ctx.pmicBus1Addrs = jsonByteArray(inputs, "pmic_bus1_addrs", 8u);
    ctx.rcdBus2Addrs = jsonByteArray(inputs, "rcd_bus2_addrs", 8u);
    ctx.rcdBus1Addrs = jsonByteArray(inputs, "rcd_bus1_addrs", 8u);
    ctx.ckdAddrs = jsonByteArray(inputs, "ckd_addrs", 8u);

    const S06RouteResolution route = resolveS06MainWindowRoute(ctx, mwAction, pol);
    result.panel = "S06 Route Dispatch";
    result.fields.push_back(BoardPanelField("action", "MainWindow Action", mwAction, mwAction));
    result.fields.push_back(BoardPanelField("supported", "Supported",
                                            route.supported ? "1" : "0",
                                            route.supported ? "true" : "false"));
    result.fields.push_back(BoardPanelField("window_count", "Windows Opened",
                                            std::to_string(route.windows.size()),
                                            std::to_string(route.windows.size())));
    for (std::size_t i = 0; i < route.windows.size(); ++i) {
        const auto &w = route.windows[i];
        result.fields.push_back(BoardPanelField(
            "window_" + std::to_string(i), "Window Class",
            w.className, w.className + " (" + w.windowTitle + ")"));
    }
    result.fields.push_back(BoardPanelField("h10_bus2_double_probe", "H10 Bus2 Double-Probe",
                                            route.bus2DoubleProbeWitnessed ? "1" : "0",
                                            route.bus2DoubleProbeWitnessed ? "witnessed" : "clean"));
    result.fields.push_back(BoardPanelField("h13_ckd_wa_leak", "H13 CKD WA Leak",
                                            route.ckdWidgetLeakWitnessed ? "1" : "0",
                                            route.ckdWidgetLeakWitnessed ? "witnessed" : "clean"));
}

// Action 2: global / s06-ddr5-spd-decode (read-only)
void decodeS06Ddr5SpdDecode(const Json &inputs, BoardPanelResult &result,
                            const std::map<std::string, std::string> *edits) {
    rejectEditsOnReadOnly(edits);
    const S06ExecutionPolicy pol = parsePolicy(inputs);
    const std::size_t declaredSize = jsonUint(inputs, "bin_size", 65536u, static_cast<unsigned>(kDdr5SpdBinFileSize));
    const bool hasExpo = jsonBool(inputs, "has_expo", false);
    const bool hasXmp3 = jsonBool(inputs, "has_xmp3", true);
    const std::string rawProfileName = jsonStr(inputs, "xmp_name", "XMP;1");

    Ddr5SpdImage img;
    img.eeprom[0] = 0x30u;
    img.eeprom[1] = 0x11u;
    img.eeprom[2] = 0x12u; // DDR5
    img.eeprom[3] = 0x02u; // UDIMM
    img.eeprom[4] = 0x04u; // 16Gb monolithic
    img.eeprom[6] = 0x20u; // x8
    img.eeprom[192] = 0x11u;
    img.eeprom[234] = 0x00u;
    img.eeprom[235] = 0x22u;
    if (hasXmp3) {
        img.eeprom[0x280u] = 0x0Cu;
        img.eeprom[0x281u] = 0x4Au;
        img.eeprom[0x282u] = 0x30u;
        img.eeprom[0x283u] = 0x01u;
        img.eeprom[0x2C5u] = 0x4Bu; // tCK != 0
        img.eeprom[0x380u] = 0x12u; // non-blank User 1
        img.eeprom[0x385u] = 0x4Bu;
    }
    if (hasExpo) {
        img.eeprom[0x340u] = 'E';
        img.eeprom[0x341u] = 'X';
        img.eeprom[0x342u] = 'P';
        img.eeprom[0x343u] = 'O';
        img.eeprom[0x344u] = 0x10u;
    }
    updateDdr5SpdCrcs(img, pol, /*forWrite=*/false);

    std::vector<std::uint8_t> bin;
    encodeDdr5SpdBin(img, bin);
    if (declaredSize != kDdr5SpdBinFileSize) {
        bin.resize(declaredSize, 0u);
    }
    Ddr5SpdImage decoded;
    const int binRc = decodeDdr5SpdBin(bin, decoded);
    const std::string mappedName = decodeXmpProfileName(
        reinterpret_cast<const std::uint8_t *>(rawProfileName.data()), rawProfileName.size(), pol);

    result.panel = "DDR5 SPD";
    result.fields.push_back(BoardPanelField("bin_status", "0x450 Container Check",
                                            std::to_string(binRc),
                                            binRc == 0 ? "valid (1104 B)" : "File wrong size!"));
    result.fields.push_back(BoardPanelField("base_crc", "Base SPD CRC",
                                            formatHexWord(readLe16(&img.eeprom[0x1FEu])),
                                            formatHexWord(readLe16(&img.eeprom[0x1FEu]))));
    result.fields.push_back(BoardPanelField("xmp_user1_or_expo_crc", "0x3BE..0x3BF CRC",
                                            formatHexWord(readLe16(&img.eeprom[0x3BEu])),
                                            formatHexWord(readLe16(&img.eeprom[0x3BEu]))));
    result.fields.push_back(BoardPanelField("xmp_profile_name", "XMP Profile Name",
                                            rawProfileName, mappedName));
}

// Action 3: global / s06-ddr5-spd-write-plan (editable)
void decodeS06Ddr5SpdWritePlan(const Json &inputs, BoardPanelResult &result,
                               const std::map<std::string, std::string> *edits) {
    const S06ExecutionPolicy pol = parsePolicy(inputs);
    OfflineSpd5118 mock;
    mock.biosWpLocked = jsonBool(inputs, "bios_wp_locked", false);
    mock.mr11 = static_cast<std::uint8_t>(jsonUint(inputs, "initial_mr11", 7u, 0u));
    mock.hwLocked12 = static_cast<std::uint8_t>(jsonUint(inputs, "locked_mr12", 255u, 0u));
    mock.hwLocked13 = static_cast<std::uint8_t>(jsonUint(inputs, "locked_mr13", 255u, 0u));

    SpdWriteOptions opts;
    opts.policy = pol;
    opts.confirmWrite = (overrideOrDefault(edits, "confirm_write",
                                           jsonBool(inputs, "confirm_write", true) ? "1" : "0") == "1");
    opts.leaveWriteProtectOff = (overrideOrDefault(edits, "leave_wp_off",
                                                   jsonBool(inputs, "leave_wp_off", false) ? "1" : "0") == "1");
    opts.writeProtectCriticalParts = jsonBool(inputs, "wp_critical", true);
    opts.isAsusJumperBoard = jsonBool(inputs, "is_asus_jumper_board", false);
    opts.eepromTwrUs = jsonUint(inputs, "twr_us", 100000u, 5000u);

    Ddr5SpdImage img;
    img.eeprom[0] = 0x30u;
    img.eeprom[2] = 0x12u;
    const SpdWriteReport rep = writeDdr5SpdImage(mock, 0xA0u, img, opts);

    result.panel = "DDR5 SPD Write Plan";
    result.fields.push_back(BoardPanelField("error", "Result Code",
                                            std::to_string(rep.error), std::to_string(rep.error)));
    result.fields.push_back(BoardPanelField("bios_write_enabled", "BIOS SPD Write",
                                            rep.biosWriteEnabled ? "1" : "0",
                                            rep.biosWriteEnabled ? "enabled" : "locked"));
    result.fields.push_back(BoardPanelField("bytes_written", "EEPROM Bytes Written",
                                            std::to_string(rep.bytesWritten),
                                            std::to_string(rep.bytesWritten)));
    result.fields.push_back(BoardPanelField("bytes_skipped", "Locked Bytes Skipped",
                                            std::to_string(rep.bytesSkippedLocked),
                                            std::to_string(rep.bytesSkippedLocked)));
    result.fields.push_back(BoardPanelField("twr_elapsed_us", "Elapsed tWR (us)",
                                            std::to_string(mock.clk.nowUs()),
                                            std::to_string(mock.clk.nowUs()) + " us"));
    result.fields.push_back(BoardPanelField("h02_fallthrough", "H02 Fall-Through",
                                            rep.biosLockFallthroughWitnessed ? "1" : "0",
                                            rep.biosLockFallthroughWitnessed ? "witnessed" : "blocked"));
}

// Action 4: global / s06-pmic-telemetry (read-only)
void decodeS06PmicTelemetry(const Json &inputs, BoardPanelResult &result,
                            const std::map<std::string, std::string> *edits) {
    rejectEditsOnReadOnly(edits);
    const S06ExecutionPolicy pol = parsePolicy(inputs);
    const std::uint8_t addr = static_cast<std::uint8_t>(jsonUint(inputs, "addr", 255u, 0x90u));
    const bool renHack = jsonBool(inputs, "ren_hack", false);

    OfflineSmbus smb;
    auto setReg = [&](std::uint8_t reg, std::uint8_t val) {
        smb.regs[static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | reg)] = val;
    };
    setReg(0x3Cu, static_cast<std::uint8_t>(jsonUint(inputs, "r3c", 255u, 0x80u)));
    setReg(0x3Du, static_cast<std::uint8_t>(jsonUint(inputs, "r3d", 255u, 0xB3u)));
    setReg(0x2Fu, static_cast<std::uint8_t>(jsonUint(inputs, "r2f", 255u, 0x04u)));
    setReg(0x2Bu, static_cast<std::uint8_t>(jsonUint(inputs, "r2b", 255u, 0x42u)));
    setReg(0x21u, static_cast<std::uint8_t>(jsonUint(inputs, "r21", 255u, 0x78u))); // 1100mV
    setReg(0x25u, static_cast<std::uint8_t>(jsonUint(inputs, "r25", 255u, 0x78u)));
    setReg(0x27u, static_cast<std::uint8_t>(jsonUint(inputs, "r27", 255u, 0x78u))); // 1800mV
    setReg(0x1Au, static_cast<std::uint8_t>(jsonUint(inputs, "r1a", 255u, 0xAAu)));
    setReg(0x1Bu, static_cast<std::uint8_t>(jsonUint(inputs, "r1b", 255u, 0x54u)));
    setReg(0x31u, static_cast<std::uint8_t>(jsonUint(inputs, "r31", 255u, 0x49u)));
    setReg(0x0Cu, static_cast<std::uint8_t>(jsonUint(inputs, "r0c", 255u, 0x10u))); // 2.0 A
    setReg(0x0Eu, static_cast<std::uint8_t>(jsonUint(inputs, "r0e", 255u, 0x08u))); // 1.0 A
    setReg(0x0Fu, static_cast<std::uint8_t>(jsonUint(inputs, "r0f", 255u, 0x04u))); // 0.5 A
    setReg(0x33u, static_cast<std::uint8_t>(jsonUint(inputs, "r33", 255u, 0x20u))); // 85C

    PmicSettings set;
    PmicTelemetry tel;
    check(readPmicSettings(smb, addr, set) == 0, "Failed offline PMIC settings decode");
    check(readPmicTelemetry(smb, addr, pol, tel) == 0, "Failed offline PMIC telemetry decode");
    const unsigned dispSwa = applyRenesasHackReadMv(set.swaMv, renHack);

    result.panel = "DDR5 PMIC";
    result.fields.push_back(BoardPanelField("vendor", "Vendor",
                                            std::to_string(static_cast<unsigned>(set.vendor)),
                                            pmicVendorName(set.vendor, pol)));
    result.fields.push_back(BoardPanelField("swa_mv", "SWA Setpoint",
                                            std::to_string(dispSwa),
                                            std::to_string(dispSwa) + " mV"));
    result.fields.push_back(BoardPanelField("swa_iout", "SWA Current",
                                            formatDoubleFixed(tel.swaCurrentA, 3),
                                            formatDoubleFixed(tel.swaCurrentA, 3) + " A"));
    result.fields.push_back(BoardPanelField("temp", "Temperature",
                                            std::to_string(tel.tempCode), tel.tempLabel));
    const std::uint8_t r1bAfter =
        smb.regs[static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | 0x1Bu)];
    result.fields.push_back(BoardPanelField("r1b_after", "R1B After Poll",
                                            formatHexAddr(r1bAfter), formatHexAddr(r1bAfter)));
}

// Action 5: global / s06-pmic-apply (editable)
void decodeS06PmicApply(const Json &inputs, BoardPanelResult &result,
                        const std::map<std::string, std::string> *edits) {
    const S06ExecutionPolicy pol = parsePolicy(inputs);
    OfflineEc ec;
    OfflineBus llBus;
    OfflineSmbus smb;

    EcPmic2ApplyRequest req;
    req.slot = static_cast<std::uint8_t>(jsonUint(inputs, "slot", 7u, 0u));
    req.highVMode = jsonBool(inputs, "high_v_mode", false);
    req.swaMv = parseDecimalStrict(
        overrideOrDefault(edits, "swa_mv", std::to_string(jsonUint(inputs, "swa_mv", 5000u, 1100u))), 5000u);
    req.swbMv = parseDecimalStrict(
        overrideOrDefault(edits, "swb_mv", std::to_string(jsonUint(inputs, "swb_mv", 5000u, 1100u))), 5000u);
    req.swcMv = parseDecimalStrict(
        overrideOrDefault(edits, "swc_mv", std::to_string(jsonUint(inputs, "swc_mv", 5000u, 1800u))), 5000u);
    req.requestHardResetCf9 = jsonBool(inputs, "request_hard_reset_cf9", false);
    req.allowHardReset = jsonBool(inputs, "allow_hard_reset", false);
    req.hardResetConfirmed = (overrideOrDefault(edits, "hard_reset_confirmed",
                                                jsonBool(inputs, "hard_reset_confirmed", false) ? "1" : "0") == "1");

    EcPmic2ApplyReport rep;
    const int ecRc = applyEcPmic2(ec, llBus, req, pol, &rep);
    const bool maxoutReq = jsonBool(inputs, "maxout_all_limits", false);
    const bool maxoutConf = (overrideOrDefault(edits, "maxout_confirmed",
                                               jsonBool(inputs, "maxout_confirmed", false) ? "1" : "0") == "1");
    int maxoutRc = 0;
    if (maxoutReq) {
        maxoutRc = executePmicMaxoutAllLimits(smb, 0x90u, maxoutConf, pol);
    }

    result.panel = "DDR5 PMIC Apply";
    result.fields.push_back(BoardPanelField("ec_pmic2_rc", "EC_PMIC2 Result",
                                            std::to_string(ecRc), std::to_string(ecRc)));
    result.fields.push_back(BoardPanelField("cf9_io_writes", "0xCF9 I/O Writes",
                                            std::to_string(llBus.ioWriteCount),
                                            std::to_string(llBus.ioWriteCount)));
    result.fields.push_back(BoardPanelField("maxout_rc", "Maxout Result",
                                            std::to_string(maxoutRc), std::to_string(maxoutRc)));
}

// Action 6: global / s06-ddr5-ckd (editable)
void decodeS06Ddr5Ckd(const Json &inputs, BoardPanelResult &result,
                      const std::map<std::string, std::string> *edits) {
    const std::uint8_t addr = static_cast<std::uint8_t>(jsonUint(inputs, "addr", 255u, 0xB0u));
    const std::vector<std::uint8_t> initRegs = jsonByteArray(inputs, "regs", kDdr5CkdRegCount);
    OfflineSmbus smb;
    std::array<std::uint8_t, 25> arr;
    arr.fill(0u);
    for (std::size_t i = 0; i < initRegs.size() && i < kDdr5CkdRegCount; ++i) {
        arr[i] = initRegs[i];
    }
    if (edits && edits->count("rw00") != 0u) {
        arr[0] = static_cast<std::uint8_t>(parseDecimalStrict(edits->at("rw00"), 255u));
    }
    check(writeDdr5CkdRegs(smb, addr, arr) == 0, "Failed offline CKD write");
    std::array<std::uint8_t, 25> rb;
    check(readDdr5CkdRegs(smb, addr, rb) == 0, "Failed offline CKD readback");

    result.panel = "DDR5 CKD";
    result.fields.push_back(BoardPanelField("addr", "CKD Address", formatHexAddr(addr), formatHexAddr(addr)));
    result.fields.push_back(BoardPanelField("reg_count", "Register Count", "25", "25"));
    result.fields.push_back(BoardPanelField("rw00", "RW00", formatHexAddr(rb[0]), formatHexAddr(rb[0])));
    result.fields.push_back(BoardPanelField("rw4e", "RW4E", formatHexAddr(rb[24]), formatHexAddr(rb[24])));
}

// Action 7: global / s06-ddr5-rcd (editable)
void decodeS06Ddr5Rcd(const Json &inputs, BoardPanelResult &result,
                      const std::map<std::string, std::string> *edits) {
    const S06ExecutionPolicy pol = parsePolicy(inputs);
    const std::uint8_t addr = static_cast<std::uint8_t>(jsonUint(inputs, "addr", 255u, 0xB0u));
    const std::uint8_t rw04Input = static_cast<std::uint8_t>(parseDecimalStrict(
        overrideOrDefault(edits, "rw04", std::to_string(jsonUint(inputs, "rw04", 255u, 0xFFu))), 255u));

    Ddr5RcdSnapshot snap;
    snap.chCommon[0][0] = 0x12u;
    snap.chCommon[0][4] = rw04Input;
    snap.chCommon[1][4] = rw04Input;
    OfflineSmbus smb;
    check(writeRcdFullSnapshot(smb, addr, snap, pol) == 0, "Failed offline RCD snapshot write");

    // Inspect the actual 8W wire stream for ChA PG0 reg 0x04 (2nd DWORD, indices 8..15):
    // byte 15 is Stop 0x4C carrying data[0] (RW04), which MUST be 0x00.
    check(smb.writes.size() >= 16u && smb.writes[15].first == 0x4Cu, "Expected JESD82-511 Stop byte");
    const std::uint8_t wireRw04 = smb.writes[15].second;
    check(wireRw04 == 0x00u, "RW04 bulk-write guard violated");

    Ddr5RcdSnapshot cleanSnap = snap;
    cleanSnap.chCommon[0][4] = wireRw04;
    cleanSnap.chCommon[1][4] = wireRw04;
    const std::string dumpTxt = formatRcdDumpText(addr, cleanSnap);

    result.panel = "DDR5 RCD";
    result.fields.push_back(BoardPanelField("addr", "RCD Address", formatHexAddr(addr), formatHexAddr(addr)));
    result.fields.push_back(BoardPanelField("snapshot_bytes", "Snapshot Size", "576", "576 B"));
    result.fields.push_back(BoardPanelField("rw04_guard", "RW04 Bulk Guard",
                                            formatHexAddr(wireRw04), formatHexAddr(wireRw04) + " (enforced)"));
    result.fields.push_back(BoardPanelField("dump_bytes", "rcd_dump.txt Length",
                                            std::to_string(dumpTxt.size()),
                                            std::to_string(dumpTxt.size()) + " chars"));
}

// Action 8: global / s06-dimm-flex (editable)
void decodeS06DimmFlex(const Json &inputs, BoardPanelResult &result,
                       const std::map<std::string, std::string> *edits) {
    const std::string genStr = jsonStr(inputs, "gen", "nvl");
    DimmFlexGen gen = DimmFlexGen::NvlFlex3;
    if (genStr == "adl") gen = DimmFlexGen::AdlFlex1;
    else if (genStr == "arl") gen = DimmFlexGen::ArlFlex2;
    else if (genStr == "nvl") gen = DimmFlexGen::NvlFlex3;
    else check(false, "Expected gen to be adl, arl, or nvl");

    const std::string boardProduct = jsonStr(inputs, "board_product", "");
    OfflineEc ec;
    ec.ram[0x01C1u] = jsonBool(inputs, "enabled", true) ? 1u : 0u;
    ec.ram[0x01C5u] = static_cast<std::uint8_t>(jsonUint(inputs, "raw_level", 254u, 1u));
    ec.ram[0x01C6u] = static_cast<std::uint8_t>(jsonUint(inputs, "l1_c", 255u, 45u));
    ec.ram[0x01C7u] = static_cast<std::uint8_t>(jsonUint(inputs, "l2_c", 255u, 55u));
    const std::uint8_t tempReg = dimmFlexTempEcReg(gen, boardProduct);
    ec.ram[static_cast<std::uint16_t>(0x0100u | tempReg)] =
        static_cast<std::uint8_t>(jsonUint(inputs, "temp_c", 255u, 42u));

    if (edits) {
        if (edits->count("enabled") != 0u) {
            check(setDimmFlexEnable(ec, edits->at("enabled") == "1") == 0, "EC enable write failed");
        }
        if (edits->count("l1_c") != 0u || edits->count("l2_c") != 0u) {
            const std::uint8_t l1 = static_cast<std::uint8_t>(
                parseDecimalStrict(overrideOrDefault(edits, "l1_c", std::to_string(ec.ram[0x01C6u])), 255u));
            const std::uint8_t l2 = static_cast<std::uint8_t>(
                parseDecimalStrict(overrideOrDefault(edits, "l2_c", std::to_string(ec.ram[0x01C7u])), 255u));
            check(setDimmFlexThresholds(ec, l1, l2) == 0, "EC threshold write failed");
        }
    }

    DimmFlexStatus st;
    check(readDimmFlexStatus(ec, gen, boardProduct, st) == 0, "DIMM Flex status read failed");
    result.panel = "DIMM Flex";
    result.fields.push_back(BoardPanelField("temp_ec_reg", "Temp EC Reg",
                                            formatHexAddr(tempReg), formatHexAddr(tempReg)));
    result.fields.push_back(BoardPanelField("enabled", "Enabled",
                                            st.enabled ? "1" : "0", st.enabled ? "Enabled" : "Disabled"));
    result.fields.push_back(BoardPanelField("active_level", "Active Level",
                                            std::to_string(st.activeLevel), std::to_string(st.activeLevel)));
    result.fields.push_back(BoardPanelField("temp_c", "DIMM Temp",
                                            std::to_string(st.temperatureC),
                                            std::to_string(st.temperatureC) + " C"));
    result.fields.push_back(BoardPanelField("thresholds", "Thresholds L1/L2",
                                            std::to_string(st.thresholdL1C) + "/" + std::to_string(st.thresholdL2C),
                                            std::to_string(st.thresholdL1C) + "C / " + std::to_string(st.thresholdL2C) + "C"));
}

// Action 9: nvl / s06-nvl-memtime (editable)
void decodeS06NvlMemtime(const Json &inputs, BoardPanelResult &result,
                         const std::map<std::string, std::string> *edits) {
    const S06ExecutionPolicy pol = parsePolicy(inputs);
    const unsigned crRaw = jsonUint(inputs, "cr_raw", 255u, 0u);
    const std::uint32_t e088 = jsonUint(inputs, "mchbar_e088", 0xFFFFFFFFu, 0x100u);
    const unsigned writeIdx = parseDecimalStrict(
        overrideOrDefault(edits, "ui_index", std::to_string(jsonUint(inputs, "ui_index", 255u, 0x3Du))), 255u);
    const unsigned writeVal = parseDecimalStrict(
        overrideOrDefault(edits, "value", std::to_string(jsonUint(inputs, "value", 65535u, 20u))), 65535u);

    OfflineBus bus;
    bool skipped = false;
    check(writeTimingMailbox(bus, true, writeIdx, 0x01u, 0x00u, 0, 0xFFu, writeVal, pol, skipped) == 0,
          "NVL timing write failed");

    result.panel = "NVL Mem Timings";
    result.fields.push_back(BoardPanelField("cr_display", "CR (idx 5)",
                                            std::to_string(crRaw), formatNvlTimingValue(5u, crRaw, true)));
    result.fields.push_back(BoardPanelField("odt_matrix", "ODT Matrix",
                                            decodeOdtMatrixEnabled(e088, true) ? "1" : "0",
                                            decodeOdtMatrixEnabled(e088, true) ? "ODT Matrix Enabled" : "ODT Matrix Disabled"));
    result.fields.push_back(BoardPanelField("trppb_skipped", "Write Skipped (0x3D)",
                                            skipped ? "1" : "0", skipped ? "skipped" : "written"));
    result.fields.push_back(BoardPanelField("msr_writes", "MSR 0x150 Writes",
                                            std::to_string(bus.msrWriteCount), std::to_string(bus.msrWriteCount)));
}

// Action 10: arl / s06-arl-memtime (editable)
void decodeS06ArlMemtime(const Json &inputs, BoardPanelResult &result,
                         const std::map<std::string, std::string> *edits) {
    const S06ExecutionPolicy pol = parsePolicy(inputs);
    const std::uint32_t e088 = jsonUint(inputs, "mchbar_e088", 0xFFFFFFFFu, 0x01000000u);
    const bool geardown = jsonBool(inputs, "geardown", false);
    const unsigned trdpdenRaw = parseDecimalStrict(
        overrideOrDefault(edits, "trdpden", std::to_string(jsonUint(inputs, "trdpden", 1023u, 0x5Au))), 1023u);
    const std::uint32_t trdpdenVal = geardown ? encodeGear2Timing(trdpdenRaw) : trdpdenRaw;

    OfflineBus bus;
    check(writeSplitTrdpdenMailbox(bus, false, kTrdpdenLoReg, 0x00u, kTrdpdenLoShift, kTrdpdenLoMask,
                                   kTrdpdenHiReg, 0x00u, kTrdpdenHiShift, kTrdpdenHiMask,
                                   kTrdpdenHiValShift, trdpdenVal, pol) == 0,
          "ARL split tRDPDEN write failed");

    if (jsonBool(inputs, "write_rtl_iol", false)) {
        const std::array<std::uint8_t, 4> rtl{{40u, 42u, 44u, 46u}};
        const std::array<std::uint8_t, 8> iol{{1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u}};
        // ARL RTL/IOL OCMB 0x8000121fu write sequence
        check(writeRtlIolMailbox(bus, false, 0u, 0u, rtl, iol, pol) == 0,
              "ARL RTL/IOL OCMB 0x8000121fu write failed");
    }

    result.panel = "ARL Mem Timings";
    result.fields.push_back(BoardPanelField("odt_matrix", "ODT Matrix",
                                            decodeOdtMatrixEnabled(e088, false) ? "1" : "0",
                                            decodeOdtMatrixEnabled(e088, false) ? "ODT Matrix Enabled" : "ODT Matrix Disabled"));
    result.fields.push_back(BoardPanelField("trdpden", "tRDPDEN (idx 0x21)",
                                            std::to_string(trdpdenVal), std::to_string(trdpdenVal)));
    result.fields.push_back(BoardPanelField("msr_writes", "MSR 0x150 Writes",
                                            std::to_string(bus.msrWriteCount), std::to_string(bus.msrWriteCount)));
}

// Action 11: global / s06-gnr-memtime (read-only)
void decodeS06GnrMemtime(const Json &inputs, BoardPanelResult &result,
                         const std::map<std::string, std::string> *edits) {
    rejectEditsOnReadOnly(edits);
    const int cr = static_cast<int>(jsonUint(inputs, "cmd_rate", 4u, 2u));
    const unsigned rawTcl = jsonUint(inputs, "raw_t_cl", 255u, 20u);
    const unsigned rawTrp = jsonUint(inputs, "raw_t_rp", 255u, 20u);
    const unsigned rawTrtp = jsonUint(inputs, "raw_t_rtp", 255u, 12u);
    const unsigned rawTfaw = jsonUint(inputs, "raw_t_faw", 255u, 32u);

    result.panel = "GNR SP Mem Timings";
    result.fields.push_back(BoardPanelField("T_CL", "T_CL", std::to_string(rawTcl),
                                            std::to_string(computeGnrActualTiming("T_CL", rawTcl, cr))));
    result.fields.push_back(BoardPanelField("T_RP", "T_RP", std::to_string(rawTrp),
                                            std::to_string(computeGnrActualTiming("T_RP", rawTrp, cr))));
    result.fields.push_back(BoardPanelField("T_RTP", "T_RTP", std::to_string(rawTrtp),
                                            std::to_string(computeGnrActualTiming("T_RTP", rawTrtp, cr))));
    result.fields.push_back(BoardPanelField("T_FAW", "T_FAW", std::to_string(rawTfaw),
                                            std::to_string(computeGnrActualTiming("T_FAW", rawTfaw, cr))));
    result.fields.push_back(BoardPanelField("r8_string_deltas", "GNR R8 String Deltas",
                                            std::to_string(gnrSpR8TunerStringDeltas().size()),
                                            gnrSpR8TunerStringDeltas()[0].newR8Label));
}

// Action 12: global / s06-dram-tuners (read-only)
void decodeS06DramTuners(const Json &inputs, BoardPanelResult &result,
                         const std::map<std::string, std::string> *edits) {
    rejectEditsOnReadOnly(edits);
    const S06ExecutionPolicy pol = parsePolicy(inputs);
    const std::string rawPath = jsonStr(inputs, "reg_path", "mrcreg\\adl\\reg1.txt");
    std::string normPath;
    const int pathRc = normalizeDramTunerPathChecked(rawPath, pol, normPath);

    result.panel = "DRAM Tuners";
    result.fields.push_back(BoardPanelField("reg_path", "Normalized Path",
                                            std::to_string(pathRc),
                                            pathRc == 0 ? normPath : "rejected (-EINVAL)"));
    result.fields.push_back(BoardPanelField("gnr_tabs", "GNR SP Tabs",
                                            std::to_string(gnrDramTunerTabNames().size()),
                                            "DDRINTF, DDRCC0, DDRCC1, DDRD1, DDRCLK, DDRD0"));
    result.fields.push_back(BoardPanelField("nvl_tabs", "NVL Tabs",
                                            std::to_string(nvlDramTunerTabNames().size()),
                                            std::to_string(nvlDramTunerTabNames().size())));
}

} // namespace

PanelActionTable r84S06Actions() {
    static const PanelAction kActions[] = {
        {"global", "s06-route-dispatch",      false, decodeS06RouteDispatch},
        {"global", "s06-ddr5-spd-decode",     false, decodeS06Ddr5SpdDecode},
        {"global", "s06-ddr5-spd-write-plan", true,  decodeS06Ddr5SpdWritePlan},
        {"global", "s06-pmic-telemetry",      false, decodeS06PmicTelemetry},
        {"global", "s06-pmic-apply",          true,  decodeS06PmicApply},
        {"global", "s06-ddr5-ckd",            true,  decodeS06Ddr5Ckd},
        {"global", "s06-ddr5-rcd",            true,  decodeS06Ddr5Rcd},
        {"global", "s06-dimm-flex",           true,  decodeS06DimmFlex},
        {"nvl",    "s06-nvl-memtime",         true,  decodeS06NvlMemtime},
        {"arl",    "s06-arl-memtime",         true,  decodeS06ArlMemtime},
        {"global", "s06-gnr-memtime",         false, decodeS06GnrMemtime},
        {"global", "s06-dram-tuners",         false, decodeS06DramTuners}
    };
    return PanelActionTable{kActions, sizeof(kActions) / sizeof(kActions[0])};
}

} } // namespace octool::core
