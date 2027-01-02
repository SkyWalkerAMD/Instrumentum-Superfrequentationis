// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel_registry.h"
#include "r8_hw_transport.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace octool { namespace core {

// ============================================================================
// Execution Mode: Safe Live Hardware vs Faithful Linux R8 ELF Replay
// ============================================================================
enum class R84S03Mode {
    // Default for live hardware: fixes all 15 verified legacy quirks, enforces
    // strict bounds/divisor checks, and propagates every transport error.
    SafeHardwareWrite,
    // Offline audit/parity mode: witnesses exact original Linux R8 ELF quirks
    // for differential and mutation-verification proofs.
    FaithfulElfReplay
};

// ============================================================================
// AMD Platform Context, SMU Transport Facade & MainWindow Launch Guards
// ============================================================================
struct R8AmdSmuReply {
    int transportError = 0;       // 0 or negative errno (-ETIMEDOUT, -EIO, -EACCES, -EINVAL)
    std::uint8_t smuStatus = 0;   // 0x01=OK, 0xfc..0xff=SMU error code
    std::uint32_t data = 0;
};

class R8AmdSmuTransport {
public:
    virtual ~R8AmdSmuTransport() = default;
    virtual R8AmdSmuReply biosSmuCmd(std::uint8_t cmd, std::uint64_t arg) = 0;             // smu_cmd2
    virtual R8AmdSmuReply mp1SmuCmd(std::uint8_t cmd, std::uint32_t arg) = 0;              // MP1_C2PMSG
    virtual R8AmdSmuReply testSmcCmd(std::uint32_t arg, std::uint32_t cmd, bool flag) = 0; // TEST_SMC_MSG_Generic
    virtual int setOcMode(bool enable) = 0;
    virtual int setOcVidMv(int mv) = 0;
    virtual int setAllCoreFreqMhz(int mhz) = 0;
    virtual int setPerCcxFreqMhz(int ccx, int mhz) = 0;
    virtual int setPerCoreFreqMhz(int ccd, int ccx, int core, int mhz) = 0;
    virtual int setPboFmaxOffset(std::uint32_t offsetMhz) = 0;
    virtual int setCurveOptAllCore(int value) = 0;
    virtual int setCurveOptPerCore(int ccd, int core, int value) = 0;
    virtual int toggleDynamicMem(bool enable) = 0;
    // Mockable seam for flush_cache_x3d (0x4cfd40): live runs bounded checked
    // scratch flush; tests count invocations without allocating 208 MB.
    virtual int flushCacheX3d() = 0;
};

struct R8AmdPlatformContext {
    bool isAmd = true;
    bool isStrixHalo = false;     // PCI 1022:1507 (NEW R8 is_strix_halo)
    bool isGpt = false;           // 1022:1122 || 1022:1507 || (fam==0xb && 1022:1122)
    bool isShimada = false;       // Shimada Peak (TR5 Zen5)
    bool isGranite = false;       // Granite Ridge (AM5 Zen5)
    bool isPhoenix = false;       // Phoenix APU (1022:14b5)
    bool isRaphael = false;       // Raphael / AM5 (1022:14d8)
    bool isTr5 = false;           // Storm Peak / Shimada Peak TR5 (1022:14a4)
    std::uint8_t familyType = 0;
    std::uint8_t cpuModel = 0;
    unsigned logicalCpus = 16;
    unsigned physicalCores = 8;
    unsigned ccxCount = 2;
    std::uint64_t l3PerCcdBytes = 0; // CPUID 0x8000001D per-CCD L3 cache size (e.g. 96 MiB on X3D)
    std::uint64_t l3TotalBytes = 0;  // Aggregate L3 cache size across detected CCD domains
    bool isX3d = false;              // >= 1 CCD with >= 96 MiB L3 (3D V-Cache)
    bool isDualX3d = false;          // >= 2 CCDs with >= 96 MiB L3 each (e.g. 9950X3D2: 96 MiB x 2 = 192 MiB)
    std::string cpuBrand;
};

// Probes PCI 00:00.0 and CPUID (leaf 1 family/model, 0x80000002..0x80000004 brand,
// 0x80000008/0x8000001E topology, 0x8000001D L3 cache domains) on R8LowLevelBus
// to populate R8 platform flags (is_strix_halo 1022:1507, is_gpt 1022:1122/1507,
// Granite Ridge 1Ah/1022:14d8, Raphael 19h/1022:14d8, Shimada Peak 1Ah/1022:14a4,
// TR5 1022:14a4, Phoenix 1022:14b5) and X3D / dual-X3D L3 cache attributes.
// Falls back smoothly to PCI-ID-only classification when CPUID is unavailable.
int detectAmdPlatformContext(R8LowLevelBus &bus, R8AmdPlatformContext &out);

// Queries CPUID leaf 0x00000001 (and leaf 0 vendor when populated) to detect
// AMD Family 0x1A (Zen 5), which encodes 12-bit FID (`(raw & 0xFFFu) * 5u` MHz)
// in MSR 0xC0010064 and MSR 0xC0010293.
bool isAmdZen5Bus(R8LowLevelBus &bus, unsigned cpu = 0u);

// Exact ELF lock_tsc_all_threads (0x221e80): RMW MSR_HWCR (0xC0010015) |= (1ULL << 21)
// across all logical CPUs [0, logicalCpus).
int lockAmdTscAllThreads(R8LowLevelBus &bus, unsigned logicalCpus);

// Exact ELF Wr_ocvid (0x2235d0) SVI3 / SVI2 VID encoder:
// - Clamps mv to [700, 2400] mV (and SafeHardwareWrite additionally clamps SVI2 <= 1550 mV).
// - SVI3 (Raphael/Granite/Shimada/Phoenix/GPT/Strix Halo): (int)((mv - 245.0) / 5.0).
// - SVI2 (Zen 2/3): (int)((1550.0 - mv) / 6.25).
int encodeAmdOcVidCode(const R8AmdPlatformContext &ctx, int mv,
                       R84S03Mode mode, std::uint32_t &vidOut);

struct R8AmdSmuTraceEntry {
    std::string kind;
    std::uint32_t cmd = 0;
    std::uint64_t arg = 0;
    int transportError = 0;
    std::uint8_t smuStatus = 0;
    std::uint32_t data = 0;
};

// Shared live AMD SMU transport adapter over R8LowLevelBus (PCI 0:0.0 SMN 0xF8/0xFC).
// Used by both GUI (R9D06AmdOcPanel) and CLI (r9-amd-oc). Performs ZERO hardware I/O
// in constructor, zeroes SMU_ARG2..ARG5, calls lockAmdTscAllThreads, encodes SVI3/SVI2
// VID codes, and loops across all 4/8 cores in setPerCcxFreqMhz.
class R8LiveAmdSmuTransport final : public R8AmdSmuTransport {
public:
    R8LiveAmdSmuTransport(R8LowLevelBus &bus,
                          const R8AmdPlatformContext &ctx,
                          R84S03Mode mode = R84S03Mode::SafeHardwareWrite,
                          std::size_t flushWords = 4096u);

    void setPlatformContext(const R8AmdPlatformContext &ctx) { ctx_ = ctx; }
    void setMode(R84S03Mode mode) { mode_ = mode; }
    const R8AmdPlatformContext &platformContext() const { return ctx_; }
    const std::vector<R8AmdSmuTraceEntry> &trace() const { return trace_; }
    void clearTrace() { trace_.clear(); }
    unsigned flushCount() const { return flushCount_; }
    std::int32_t lastFlushChecksum() const { return lastFlushChecksum_; }

    R8AmdSmuReply biosSmuCmd(std::uint8_t cmd, std::uint64_t arg) override;
    R8AmdSmuReply mp1SmuCmd(std::uint8_t cmd, std::uint32_t arg) override;
    R8AmdSmuReply testSmcCmd(std::uint32_t arg, std::uint32_t cmd, bool flag) override;
    int setOcMode(bool enable) override;
    int setOcVidMv(int mv) override;
    int setAllCoreFreqMhz(int mhz) override;
    int setPerCcxFreqMhz(int ccx, int mhz) override;
    int setPerCoreFreqMhz(int ccd, int ccx, int core, int mhz) override;
    int setPboFmaxOffset(std::uint32_t offsetMhz) override;
    int setCurveOptAllCore(int value) override;
    int setCurveOptPerCore(int ccd, int core, int value) override;
    int toggleDynamicMem(bool enable) override;
    int flushCacheX3d() override;

private:
    static int checkReply(const R8AmdSmuReply &rep);
    int smnRead(std::uint32_t addr, std::uint32_t &out);
    int smnWrite(std::uint32_t addr, std::uint32_t val);
    int waitResponse(std::uint32_t respReg, std::uint32_t &respOut);
    R8AmdSmuReply sendMailbox(const char *kind,
                              std::uint32_t msgReg,
                              std::uint32_t respReg,
                              std::uint32_t argReg,
                              std::uint32_t cmd,
                              std::uint64_t arg,
                              bool zeroExtraArgs);

    R8LowLevelBus &bus_;
    R8AmdPlatformContext ctx_;
    R84S03Mode mode_;
    std::size_t flushWords_;
    unsigned flushCount_;
    std::int32_t lastFlushChecksum_;
    std::vector<R8AmdSmuTraceEntry> trace_;
};

// Bounded, allocation-checked replacement for legacy flush_cache_x3d (0x4cfd40).
// In SafeHardwareWrite, caps scratch words at 256 MiB (32 Mi uint64_t words) and
// rejects invalid/OOM counts with -EINVAL/-ENOMEM (never dereferences nullptr).
constexpr std::size_t kAmdX3dFlushElfDefaultWords = 26000000u; // ~198.4 MiB (original ELF 0x4cfd40)
constexpr std::size_t kAmdX3dFlushDualX3dWords = 33554432u;    // 256 MiB (32 Mi words for 192 MiB dual-V-Cache)
constexpr std::size_t kAmdX3dFlushSafeMaxWords = 33554432u;    // 256 MiB safe hard cap
inline std::size_t recommendedFlushCacheX3dWords(const R8AmdPlatformContext &ctx) {
    return ctx.isDualX3d ? kAmdX3dFlushDualX3dWords : kAmdX3dFlushElfDefaultWords;
}
int flushCacheX3dBounded(std::size_t words, R84S03Mode mode, std::int32_t &checksumOut);

// Exact get_amd_smu_failure_code (0x2286c0) strings (preserving trailing spaces
// on 0xfd "BIOSSMC_Result_CmdRejectedPrereq " and 0xfe "BIOSSMC_Result_UnknownCmd ").
std::string formatAmdSmuFailureCode(std::uint8_t status);

// Exact ASUS legacy DRAM voltage 10 mV/step encoder (on_Write_button_{2,3,4}):
// Crosshair VIII (0x22:03), Zenith II AB (0x28:03), Zenith II CD (0x22:02).
std::uint8_t encodeAsusAmdDramVoltageMv(std::uint32_t mv);

// MainWindow S03 launch slot audit (models all 8 slots + mw_prealloc_leak_*).
struct R8MainWindowLaunchResult {
    int error = 0;
    std::string targetPanel;
    bool visibleInMenu = false;
    bool launched = false;
    bool preallocLeakWitnessed = false;
    std::string warningTitle;
    std::string warningText;
};
R8MainWindowLaunchResult evaluateMainWindowS03Launch(const R8AmdPlatformContext &ctx,
                                                     const std::string &actionName,
                                                     R84S03Mode mode);

// ============================================================================
// Strix Halo AMD_PM_LOG (12-Group Raw Decoder) & amd_am3 View Projection
// ============================================================================
struct R8StrixHaloPmSnapshot {
    bool isStrixHalo = false;
    bool versionStoredInCtor = false;      // false in FaithfulElfReplay (skips [rbx+0xcf0]), true in Safe
    bool same_boot_verified = false;       // MUST remain false until live Strix Halo capture
    bool physical_unit_verified = false;   // MUST remain false until live Strix Halo calibration
    std::uint32_t tableVersion = 0;
    std::vector<float> powerThermalRails;  // Group  1: 69 floats @ 0x000..0x114
    std::vector<float> vddCcdTelemetry;    // Group  2: 10 floats @ 0x114..0x13c
    std::vector<float> socTelemetry;       // Group  3:  5 floats @ 0x13c..0x150 (+4B gap at 0x150)
    std::vector<float> residencyThrottle;  // Group  4: 47 floats @ 0x154..0x210 (+0x90B gap 0x210..0x29f)
    std::vector<float> voltageLimits;      // Group  5: 24 floats @ 0x2a0..0x300
    std::vector<float> dfPstatesFabric;    // Group  6: 31 floats @ 0x300..0x37c
    std::vector<float> clocksTarget;       // Group 7a: 14 floats @ 0x4e0..0x518
    std::vector<float> clocksActual;       // Group 7b: 14 floats @ 0x544..0x57c
    std::vector<float> gfxDpm;             // Group  8:  8 floats @ 0x694..0x6b4
    std::vector<float> npuclkDpm;          // Group  9:  8 floats @ 0x6d4..0x6f4
    std::vector<float> peakAggregate;      // Group 10:  5 floats @ 0x8f4..0x908
    std::vector<float> perCcx;             // Group 11:  9 floats @ 0xb6c..0xb90
    std::vector<std::vector<float>> perCore; // Group 12: 17 rows x numCores @ 0xbb0
};

int readStrixHaloPmTable(R8LowLevelBus &bus, std::uint64_t pmPhysBase, unsigned numCores,
                         R84S03Mode mode, R8StrixHaloPmSnapshot &out,
                         std::uint32_t layoutVersion = 0);

struct R8AmdAm3View {
    static constexpr std::size_t kThrottleCap = 32; // cmp rbp, 0x1f; je (0x6e1150)
    bool isDualRailStrixHalo = false;
    bool same_boot_verified = false;
    bool physical_unit_verified = false;
    std::vector<std::string> railLabels;
    std::vector<float> railValues;
    std::vector<float> throttleResidencies; // capped at 32 (CCD0 0..15 + CCD1 16..31; GFX 32..46 excluded)
};

R8AmdAm3View projectAmdAm3View(const R8StrixHaloPmSnapshot &pm);

// R8 GPT Curve Optimizer mailbox helpers (AMD_PM_LOG::set_curve_opt / set_curve_opt_percore)
std::uint32_t packGptPerCoreCurveOptArg(int ccd, int core, int value);
R8AmdSmuReply applyGptCurveOptAllCore(const R8AmdPlatformContext &ctx, int value, R8AmdSmuTransport &smu);
R8AmdSmuReply applyGptCurveOptPerCore(int ccd, int core, int value, R8AmdSmuTransport &smu);

// ============================================================================
// 1. cpufunctions (All 12 Tabs + All 14 R8 Diffs)
// ============================================================================
enum class PerfBiasPreset {
    Defaults,
    Aida,                 // NEW in R8 (0xC00110E9 / 0xC00110EA)
    CinebenchGentle,
    CinebenchAggressive,
    GeekBench3,
    FinalFantasy14,
    Wukong,
    Cyberpunk,
    GpuPi,
    YCruncher25B4Dimm,
    YCruncher25B8Dimm,
    SevenZip4Dimm,
    SevenZip8Dimm,        // NEW in R8 (flush_cache_x3d x2 + 13 MSRs)
    ThreeDMarkCpu,
    YCruncher1B8Dimm,
    YCruncher1B4Dimm
};

enum class AmdHotkeyId { AltA, AltB, AltC };

struct CpuFunctionsStatus {
    int error = 0;
    std::string dialogTitle;
    std::string dialogBody;
    std::vector<std::string> appliedActions;
    bool legacyQuirkWitnessed = false;
    std::string legacyQuirkId;
};

struct PerfBiasMsrWrite {
    std::uint32_t msr;
    std::uint64_t value;
};

// Returns the filtered SMN command list (R8 removes "GfxVidMargin" and appends
// "Strix Halo TDC VDD 0x38").
std::vector<std::string> buildCpuFunctionsSmnCmdList(const std::vector<std::string> &rawList);

// R8 75c193b7 lowered safety OC-mode entry VID from 1450 mV (0x5aa in 44598dc8)
// to 1250 mV (0x4e2) in cpufunctions::on_apply_1_clicked (0x76d55a) &
// cpufunctions::on_pushButton_2_clicked (0x76cd58).
constexpr int kCpuFunctionsLegacyEntryOcVidMv = 1450; // 0x5aa (44598dc8)
constexpr int kCpuFunctionsSafeEntryOcVidMv = 1250;   // 0x4e2 (75c193b7)

// Tab 1: Per CCX OC R8 diffs:
// - apply_3 (0x76ef90): isGpt -> smu_cmd2(0x58,1) + MP1(0x18,1); else f88 ? MP1(0x18,1) : smu_cmd2(0x25,1)
// - apply_4 (0x76f140): PPT/TDC/EDC (*1000) + THM (unscaled) incl. Strix Halo TDC 0x38+0x39+0x3a & THM 0x37-only
// - apply_5 (0x76fa10): GPT Curve Optimizer 0x4c/0x4b
// - apply_7 (0x770370): VRM_PARENT::rd_ocp_warn() + GLOBAL_IS_SHIMADA dual-rail VRM_PARENT(0x781) IMax probe
// - PBO Fmax offset override & pushButton_10 dynamic mem toggle.
CpuFunctionsStatus applyPerCcxOcEnable3(const R8AmdPlatformContext &ctx,
                                        R8AmdSmuTransport &smu);

struct PerCcxOcLimitsRequest {
    bool hasPpt = false;
    std::uint32_t pptW = 0;      // scaled * 1000 -> mW
    bool hasTdc = false;
    std::uint32_t tdcA = 0;      // scaled * 1000 -> mA
    bool hasEdc = false;
    std::uint32_t edcA = 0;      // scaled * 1000 -> mA
    bool hasThm = false;
    std::uint32_t thmC = 0;      // unscaled degC
    bool hasFmax = false;
    std::uint32_t fmaxMhz = 0;   // Field 5: PBO Fmax Boost Clock Override (MP1 0x6d/0x70, non-GPT/Phoenix)
    bool hasScalar = false;
    std::uint32_t scalar = 0;    // Field 6: PBO FIT Limit Scalar (AM5 MP1 0x5b / Legacy BIOSSMC 0x2f)
};
CpuFunctionsStatus applyPerCcxOcLimits(const R8AmdPlatformContext &ctx,
                                       const PerCcxOcLimitsRequest &req,
                                       R8AmdSmuTransport &smu);

CpuFunctionsStatus applyPerCcxOcTdcThm(const R8AmdPlatformContext &ctx,
                                       bool isThmPath, std::uint32_t value,
                                       R8AmdSmuTransport &smu);
CpuFunctionsStatus applyPerCcxOcCurveOpt(const R8AmdPlatformContext &ctx,
                                         bool perCore, int ccd, int core, int value,
                                         R8AmdSmuTransport &smu);
CpuFunctionsStatus applyPerCcxOcFmax(const R8AmdPlatformContext &ctx,
                                     std::uint32_t offsetMhz,
                                     R8AmdSmuTransport &smu);
CpuFunctionsStatus toggleCpuFunctionsDynamicMem(bool &currentState, R8AmdSmuTransport &smu);

// VRM_PARENT::rd_ocp_warn() (0x3d6040 -> vrm192c 0x781..0x784 @ 0x3d5b90 / vrm2206 0x89e @ 0x3d52a0)
int readVrmOcpWarnAmps(std::uint16_t vrmType, std::uint8_t addr,
                       R8SmbusI2cTransport &ecSmb, R8EcTransport *ec,
                       double &ampsOut);

struct PerCcxOcImaxWarnResult {
    int error = 0;
    bool vrmSupported = false;
    bool dualRail = false;
    std::string rail0Label;       // "OC Mode IMax Rail0" on TR5/Shimada dual-rail path
    std::uint8_t rail0Addr = 0;   // probed 0x88 -> 0xac -> 0x84
    std::uint8_t rail1Addr = 0;   // probed 0xa0 -> 0xb0 -> 0x90
    double primaryWarnA = 0.0;
    double rail0WarnA = 0.0;
    double rail1WarnA = 0.0;
    std::vector<std::string> appliedActions;
};
PerCcxOcImaxWarnResult readPerCcxOcImaxRailWarn(const R8AmdPlatformContext &ctx,
                                                std::uint16_t detectedVrmType,
                                                std::uint8_t primaryAddr,
                                                R8SmbusI2cTransport &ecSmb,
                                                R8EcTransport *ec = nullptr);

// Tab 2: One Core Valid
CpuFunctionsStatus applyOneCoreValid(int ccd, int ccx, int core, int freqMhz,
                                     bool setVid, int vidMv, R8AmdSmuTransport &smu);

// Tab 3: SMN Mailbox (subpanel 0=smu_cmd2, 1=MP1_C2PMSG, 2=TEST_SMC_MSG, 3=per-core CSWTCH.945)
CpuFunctionsStatus applySmnMailbox(int tabSubpanel, int comboIdx, const std::string &customCmdHex,
                                   std::uint64_t arg, bool flag, int ccd, int ccx, int core,
                                   R8AmdSmuTransport &smu, R84S03Mode mode);

// Tab 4: Frequency Hot Key (R8 on_amdhk_start_clicked 50ms timer + Linux no-op quirk)
CpuFunctionsStatus triggerAmdHotkey(AmdHotkeyId key, int freqMhz,
                                    R8AmdSmuTransport &smu, R84S03Mode mode);

// Tab 5: Perf Bias (all 16 radio presets incl. R8 AIDA, 7 Zip 8-Dimm, Zen5/Granite Defaults)
std::vector<PerfBiasMsrWrite> perfBiasMsrSequence(const R8AmdPlatformContext &ctx,
                                                  PerfBiasPreset preset,
                                                  bool &needsX3dFlush,
                                                  R84S03Mode mode = R84S03Mode::SafeHardwareWrite);
CpuFunctionsStatus applyPerfBiasPreset(const R8AmdPlatformContext &ctx, PerfBiasPreset preset,
                                       R8LowLevelBus &bus, R8AmdSmuTransport &smu, R84S03Mode mode);

// Tab 6: Skew Ratios (4 quadrant MHz targets across CCX groups)
CpuFunctionsStatus applyQuadrantSkewRatios(const std::array<int, 4> &quadrantMhz,
                                           unsigned ccxCount, R8AmdSmuTransport &smu);

// Tab 7: CCX Profiles (16 CCX MHz + cpufunctions_ccx0_double_write quirk + .sav codec)
CpuFunctionsStatus applyCcxProfile(const std::array<int, 16> &ccxMhz,
                                   R8AmdSmuTransport &smu, R84S03Mode mode);
int parseCcxProfileLines(const std::vector<std::string> &lines, R84S03Mode mode,
                         std::array<int, 16> &outMhz);
std::vector<std::string> serializeCcxProfileLines(const std::array<int, 16> &ccxMhz);

// Tab 8: FCH CGPLL (3 backends: 0=FCH MISC 0x10 LUT, 1=FD0 ClockGen 0xd2 page 1,
// 2=EC-SMBus 0xd2:0x10 read + 12-bit EC RAM Bank 2 0xc3/0xc4 + 0xc0 strobe write)
int readEcClkgenN(R8EcTransport &ec, int &nOut);
int writeEcClkgenN(R8EcTransport &ec, int n,
                   R84S03Mode mode = R84S03Mode::SafeHardwareWrite);
int readFchBclk(int backendMode, R8LowLevelBus &bus, R8SmbusI2cTransport *ecSmb,
                R84S03Mode mode, double &mhzOut, unsigned logicalCpus = 1u);
CpuFunctionsStatus applyFchBclk(int backendMode, double targetMhz, double currentMhz,
                                R8LowLevelBus &bus, R8EcTransport *ec, R8SmbusI2cTransport *ecSmb,
                                R84S03Mode mode = R84S03Mode::SafeHardwareWrite,
                                unsigned logicalCpus = 1u);

// Tab 9: PStates (MSR 0xC0010064..6B RMW + MSR_HWCR 0xC0010015 bit 21 lock_tsc & bit 25 CpbDis;
// Zen 5 isGranite || isShimada || isGpt uses 12-bit FID in bits [11:0] = MHz / 5)
struct AmdPStateConfig {
    unsigned pstateIndex = 0; // 0..7 -> MSR 0xC0010064 + index
    bool enable = true;
    std::uint16_t fid = 0x80; // 8-bit pre-Zen5 (25 MHz step) or 12-bit Zen5 (5 MHz step)
    std::uint8_t did = 8;
    std::uint16_t vid = 0x40; // 8-bit pre-Zen5 (0..255) or 9-bit Zen5 SVI3 (0..511, bit 8 -> MSR bit 32)
    bool cpbEnable = true;
    std::uint32_t targetFreqMhz = 0; // Optional: when >0, encodes MHz/5 (Zen5) or MHz/25 with DID=8 (pre-Zen5)
    std::uint32_t targetVidMv = 0;   // Optional: when >0, encodes via SVI3/SVI2 cal_raw_from_vid
    int iddValue = -1;               // Optional: when >=0 (0..255), writes CpuIddValue [29:22] | IddDiv=1 [30]
};
CpuFunctionsStatus applyAmdPState(const R8AmdPlatformContext &ctx,
                                  const AmdPStateConfig &cfg, R8LowLevelBus &bus);

// Tab 10: SMUIO (bitfield PCI cfg write)
CpuFunctionsStatus applySmuioField(const std::string &valueText,
                                   unsigned busNum, unsigned dev, unsigned fn,
                                   std::uint16_t regOff, unsigned bitPos, unsigned bitWidth,
                                   R8LowLevelBus &bus);

// Tab 11 & 12: CPU SMB & CPU I2C (R8 FCH SMBus controller selector port 0 vs 1 + ASUS DRAM MV)
CpuFunctionsStatus applyCpuSmbusPortOp(int portIndex, bool isWrite, std::uint8_t addr, std::uint8_t reg,
                                       std::uint8_t &value, R8SmbusI2cTransport &smb0, R8SmbusI2cTransport &smb1,
                                       R84S03Mode mode = R84S03Mode::SafeHardwareWrite);
CpuFunctionsStatus applyLegacyAsusDramMv(int railKind, std::uint32_t mv, R8SmbusI2cTransport &smb0);

// Tab-bar refresh dispatcher witnessing cpufunctions_tabbar_noop_slot in Replay
CpuFunctionsStatus dispatchCpuFunctionsTabRefresh(int tabIndex, R84S03Mode mode);

// ============================================================================
// 2. percore_cppc (MSR 0xC0010064 + 0xC00102B3, did==0 guard, dfs==9 fix)
// ============================================================================
struct PercoreCppcState {
    std::uint32_t p0FreqMhz = 0;
    std::uint32_t freqMhz = 0;    // Decoded per-core CPPC Max Freq (25 MHz quantized)
    std::uint8_t maxPerf = 0;     // 0xC00102B3[7:0]
    std::uint8_t nomPerf = 0;     // 0xC00102B3[15:8] (also minPerf in generic CPPC layouts)
    std::uint8_t desPerf = 0;     // 0xC00102B3[23:16]
    std::uint8_t epp = 0;         // 0xC00102B3[31:24]
    bool dfsEq9BugWitnessed = false;
    bool hasMaxPerf = false;      // Explicit write mask: update 0xC00102B3[7:0] (via freqMhz or maxPerf)
    bool hasNomPerf = false;      // Explicit write mask: update 0xC00102B3[15:8] (allows writing 0)
    bool hasDesPerf = false;      // Explicit write mask: update 0xC00102B3[23:16] (allows writing 0)
    bool hasEpp = false;          // Explicit write mask: update 0xC00102B3[31:24] (allows writing 0)
};

int decodePState0FreqMhz(std::uint64_t msrC0010064, R84S03Mode mode,
                         std::uint32_t &mhzOut, bool *dfsEq9BugOut = nullptr,
                         bool isZen5 = false);
int readPercoreCppc(unsigned cpu, R8LowLevelBus &bus, R84S03Mode mode, PercoreCppcState &out);
int writePercoreCppc(unsigned cpu, const PercoreCppcState &in, R8LowLevelBus &bus, R84S03Mode mode);

// ============================================================================
// 3. clkstretch (20-Sample Stretch Detector + Untracked QTimer Leak Fix)
// ============================================================================
struct ClkStretchSample {
    float c0Pct = 0.0f;
    float setGhz = 0.0f;
    float effGhz = 0.0f;
    ClkStretchSample() = default;
    ClkStretchSample(float c0, float set, float eff) : c0Pct(c0), setGhz(set), effGhz(eff) {}
};

class ClkStretchDetector {
public:
    static constexpr std::size_t kTargetSamples = 20;
    enum class State { Idle, Sampling, Complete, Stopped };

    explicit ClkStretchDetector(R84S03Mode mode = R84S03Mode::SafeHardwareWrite);
    void start();
    void stop();
    void reset();
    bool ingest(const ClkStretchSample &sample); // consecutive 20-sample stretch streak (resets on clean sample)
    bool ingestSnapshot(const std::vector<ClkStretchSample> &perCoreSnapshot); // ELF 20/20 consecutive all-core window

    State state() const { return state_; }
    bool stretchDetected() const { return stretchDetected_; }
    std::size_t sampleCount() const { return deltasGhz_.size(); }
    std::size_t windowTickCount() const { return windowTicks_; }
    unsigned activeTimerCount() const { return activeTimers_; }
    unsigned leakedTimerCount() const { return leakedTimers_; }
    double averageStretchMhz() const;

private:
    R84S03Mode mode_;
    State state_;
    bool stretchDetected_;
    unsigned activeTimers_;
    unsigned leakedTimers_;
    std::size_t windowTicks_;
    std::size_t consecutiveStretchTicks_;
    std::vector<double> deltasGhz_;
};

// ============================================================================
// 4. slip (16-CCX OC Slipper: Linux Load Hook + 18-vs-19 Line .sav Fix)
// ============================================================================
struct SlipProfile {
    std::array<int, 16> ccxMhz{{}};
    int loadThresholdPct = 0;
    int tempThresholdC = 0;
    bool manualVoltageMode = false;
    int voltageMv = 0;
    bool legacy18LineBugWitnessed = false;
};

std::vector<std::string> serializeSlipProfileLines(const SlipProfile &cfg, bool includeTempLine = false);
int parseSlipProfileLines(const std::vector<std::string> &lines, R84S03Mode mode, SlipProfile &out);
int stepSlipGovernor(const SlipProfile &cfg, float cpuLoadPct, float tempC,
                     R8AmdSmuTransport &smu, R84S03Mode mode, bool &ocActive,
                     bool *linuxStubTriggeredOut = nullptr,
                     unsigned ccxCount = 0u);

// ============================================================================
// 5. amd_bycore (3-Tab CoreCount / Power / CCX-Temp Governor + CSV Codec)
// ============================================================================
struct ByCoreRuleRow {
    int threshold = 0;
    std::array<int, 4> ccxMhz{{}};
    int ocVidMv = 0;
};

struct ByCoreTelemetry {
    std::vector<float> coreC0Pct;   // loaded if > 30.0f
    float packagePowerW = 0.0f;
    std::array<float, 16> coreTempC{{}};
    unsigned coreCount = 8;
    unsigned ccxCount = 0;          // 0 = legacy 4-cores/CCX fallback; >0 = explicit CCD/CCX count (e.g. 2 on 16C 9950X3D2)
};

struct ByCoreGovernorState {
    std::array<int, 4> prevCcxMhz{{0, 0, 0, 0}};
    int prevVidMv = 0;
    bool ocEnabled = false;
};

int parseByCoreCsv(const std::string &csvText, std::vector<ByCoreRuleRow> &rowsOut);
std::string serializeByCoreCsv(const std::vector<ByCoreRuleRow> &rows);
int evaluateByCoreStep(const std::vector<ByCoreRuleRow> &coreRules,
                       const std::vector<ByCoreRuleRow> &powerRules,
                       const std::vector<ByCoreRuleRow> &tempRules,
                       const ByCoreTelemetry &tele,
                       ByCoreGovernorState &state,
                       R8AmdSmuTransport &smu, std::string &logOut);
int evaluateByCoreStep(const std::vector<ByCoreRuleRow> &coreRules,
                       const std::vector<ByCoreRuleRow> &powerRules,
                       const std::vector<ByCoreRuleRow> &tempRules,
                       const ByCoreTelemetry &tele,
                       R8AmdSmuTransport &smu, std::string &logOut);

// ============================================================================
// 6. xfr_sim (92.0C temp_guard, 41/29-LD calculate_vid, closeEvent Fix)
// ============================================================================
struct XfrSimState {
    bool ocEnabled = false;
    bool xfrLoopConnected = false;
    bool xfrLoop2Connected = false;
    bool thermalTripped = false;
    bool legacyLoop2LeakWitnessed = false;
};

int stepXfrTempGuard(float tempC, XfrSimState &state, R8AmdSmuTransport &smu);
double evaluateXfrVidModel(const std::vector<double> &features, bool gt8Cores, bool &empiricalUnverifiedOut);
double evaluateXfrFreqcModel(const std::vector<double> &features, bool &empiricalUnverifiedOut);
double evaluateXfrVoltcModel(const std::vector<double> &features, bool &empiricalUnverifiedOut);
double evaluateXfrFreq2Model(const std::vector<double> &features, bool &empiricalUnverifiedOut);
void closeXfrSim(XfrSimState &state, R84S03Mode mode, R8AmdSmuTransport *smu = nullptr);

// ============================================================================
// 7-17. amdvf + All 10 QThread Workers
// ============================================================================
enum class AmdVfButton {
    GetMaxFreq = 1,
    GetVolt,
    GetScaling,
    GetSp,
    GetBoostCurve,
    LoopBoostCurve,
    GetAllRoundPerf,
    GetVfBeforeStretch,
    GetVf,
    GetBoth,
    SaveCsv,
    LoopFocusCores,
    TraceVf
};

struct AmdVfButtonDispatch {
    AmdVfButton button = AmdVfButton::GetMaxFreq;
    const char *label = "";
    bool usesRaphaelPath = false;
    bool usesTr5Path = false;
    bool requiresLiveThreads = false;
    const char *helperName = "";
};
AmdVfButtonDispatch resolveAmdVfButtonDispatch(const R8AmdPlatformContext &ctx, AmdVfButton button);
bool isKnownGraniteBrandSku(const std::string &brand);
bool isKnownRaphaelBrandSku(const std::string &brand);

struct AmdVfCoreSample {
    std::uint64_t freqMhz = 0;
    std::uint64_t vidMv = 0;
    bool empirical_model_unverified = true;
};

int decodeAmdMsrC0010293(std::uint64_t rawMsr, AmdVfCoreSample &out,
                         bool isZen5 = false); // rejects did == 0 (pre-Zen5) or fid12 == 0 (Zen5) (-EINVAL)
std::int64_t scaleitFixedPoint(std::int64_t a, std::int64_t b, std::int64_t x);
std::int64_t evalAmdVfLut(const std::vector<std::int64_t> &flatTable,
                          std::size_t rows, std::size_t cols,
                          const std::vector<std::int64_t> &features,
                          std::int64_t key, bool normalized);
double computeAllRoundPerfStepScore(double elapsedSec);               // 1100.431 - 24.34 * elapsedSec
double computeAmdVfCurrentThresh(const std::vector<double> &features, bool &empiricalUnverifiedOut);
double computeAmdVfFreq2c(const std::vector<double> &features, bool &empiricalUnverifiedOut);
double computeAmdVfVoltc(const std::vector<double> &features, bool &empiricalUnverifiedOut);
double computeAmdVfSilQuality(const std::vector<double> &features, bool &empiricalUnverifiedOut);
double computeAmdVfScaling(const std::vector<double> &features, bool &empiricalUnverifiedOut);
std::string serializeAmdVfCsv(const std::vector<std::vector<std::string>> &rows);

struct AmdVfCsvExportResult {
    int error = 0;
    std::string dialogTitle;
    std::string dialogBody;
    std::vector<std::string> writtenFilenames;
    std::vector<std::string> writtenPayloads;
};
AmdVfCsvExportResult exportAmdVfCsvBundle(const std::vector<std::vector<std::string>> &allCoreRows,
                                          const std::vector<std::vector<std::string>> &coRows,
                                          const std::vector<std::vector<std::string>> &perCoreRows);

// All 10 amdvf-owned QThread worker contracts & safe shutdown
enum class AmdVfWorkerKind {
    GroupThread,               // 8:  AMD_VF_Group_Thread (Linux no-op)
    WorkingThread,             // 9:  AMD_VF_Working_Thread (factor64_sievee + atomic threadsLeft)
    WorkingThread2,            // 10: AMD_VF_Working_Thread2 (ICF stressit_cmdstop)
    PercoreReadingThread,      // 11: AMD_VF_percore_Reading_Thread (c0>99, 2 floats)
    PercoreReadingThread2,     // 12: AMD_VF_percore_Reading_Thread2 (c0>99, 3 floats)
    ReaderThread,              // 13: Reader_Thread (c0>92, max freq, dostopit*1000)
    ReaderThreadAff,           // 14: Reader_Thread_aff (c0>92 core list)
    TraceThread,               // 15: Trace_Thread (c0>50, BCLK (0,200), d1.csv)
    WorkingThreadBase,         // 16: Working_Thread (ICF stressit_cmdstop)
    WorkingThreadAff           // 17: Working_Thread_aff (ICF stressit_cmdstop)
};

struct AmdVfWorkerRecord {
    AmdVfWorkerKind kind = AmdVfWorkerKind::WorkingThread;
    bool running = false;
    bool deleted = false;
    bool linuxNoOp = false;
};

struct AmdVfWorkerPool {
    std::vector<AmdVfWorkerRecord> workers;
    std::atomic<int> threadsLeft{0};
    bool primerStopRequested = false;
    unsigned selfDeleteLaterCount = 0;
    unsigned deletedWorkerCount = 0;
    unsigned leakedWorkerCount = 0;

    AmdVfWorkerPool() = default;
    AmdVfWorkerPool(const AmdVfWorkerPool &) = delete;
    AmdVfWorkerPool &operator=(const AmdVfWorkerPool &) = delete;
};

// Executes one deterministic worker step for reading/trace/working threads.
struct AmdVfReaderStepResult {
    bool sampleAccepted = false;
    std::vector<float> tuple;            // {set, eff} or {set, eff, scalar}
    std::vector<unsigned> activeCores;   // for Reader_Thread_aff / Trace_Thread
    double maxFreqMhz = 0.0;             // for Reader_Thread -> dostopit (*1000)
    double clampedBclkMhz = 100.0;       // for Trace_Thread (clamped (0,200))
};
AmdVfReaderStepResult stepAmdVfReaderWorker(AmdVfWorkerKind kind,
                                            const std::vector<float> &coreC0Pct,
                                            const std::vector<float> &coreSetGhz,
                                            const std::vector<float> &coreEffGhz,
                                            unsigned targetCore,
                                            float scalarMetric,
                                            double rawBclkMhz);

// Decrements threadsLeft atomically (fixing amdvf_nonatomic_threads_left).
int completeAmdVfWorkingThread(AmdVfWorkerPool &pool);

// Shuts down all workers: SafeHardwareWrite deletes every worker cleanly
// (leakedWorkerCount==0, selfDeleteLaterCount==0); FaithfulElfReplay witnesses
// amdvf_closeevent_this_deletelater_bug (selfDeleteLaterCount==N, leakedWorkerCount==N).
void shutdownAmdVfWorkers(AmdVfWorkerPool &pool, R84S03Mode mode);

// ============================================================================
// Board Panel Registry Export (matches board_panel_registry.h & board_panel.cpp)
// ============================================================================
PanelActionTable r84S03Actions();

} } // namespace octool::core
