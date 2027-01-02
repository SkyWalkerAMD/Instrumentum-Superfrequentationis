// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel.h"
#include "board_panel_registry.h"
#include "r8_hw_transport.h"
#include "spd.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace octool { namespace core {

// ============================================================================
// R8.4-S06: Memory / DDR5 Subsystem Core (All 27 Qt Classes + Backends)
//
// Zero-Qt, zero-OS, strict C++11 portable core covering:
//   1. DDR5 SPD       : ddr5_spd, DDR5_SPD_Bin, MB_SMB (Process-Call 0x50),
//                       RW_MMIO_AMD, SMB_WR_I2C_WRITE (255B R8 helper)
//   2. DDR5 PMIC      : pmic, PMIC_Working_Thread{,2}, pmic_amd,
//                       AMD_PMIC_Working_Thread{,2}, pmic_raw, PMIC, PMIC_AMD,
//                       EC_PMIC2 (Bank 1 boot-override + 0xCF9 hard-reset gate)
//   3. DDR5 CKD & RCD : ui_ddr5_ckd, DDR5_CKD, ui_ddr5_rcd,
//                       ui_ddr5_rcd_{Working,Writing,dumper,error}_Thread,
//                       ui_ddr5_rcd_error, RCDRW (JESD82-511 576B + DFE errors)
//   4. DIMM Flex 1/2/3: dimm_flex{,2,3}, dimm_flex{,2,3}_Reader_Thread
//   5. Mem Timings    : arl_memtime, gnr_memtime, nvl_memtime,
//                       GET_DYNAMIC_FREQ / SET_DYNAMIC_FREQ, GNR_SP_MEM_CFG
//   6. DRAM Tuners    : dram_tuners, gnr_dram_tuners, nvl_dram_tuners,
//                       ARL_DRAM_Tuners, NVL_MEM_CFG
// ============================================================================

enum class S06ExecutionPolicy {
    // Product default: fail-closed, bounded polls, clamped voltages, fixed H01-H18.
    SafeHardwareWrite,
    // Offline capture / mock audit ONLY: reproduces documented legacy quirks.
    FaithfulElfReplay
};

// ============================================================================
// 0. Authoritative 27-Class Inventory & 7-Action MainWindow Dispatch
// ============================================================================

struct R84S06ClassInventoryEntry {
    const char *className;
    const char *qtBase;
    std::uint32_t elfSizeOf;
    const char *windowTitle;      // "" for QThread workers
    const char *primaryCtorVa;
    const char *mainWindowAction;
    const char *r8DiffSummary;
};

// Returns all 27 S06 Qt classes verified from octool-linux/octool.
const std::vector<R84S06ClassInventoryEntry> &r84S06ClassInventory();

struct S06PlatformContext {
    bool isAmd14b5 = false;       // PCI 1022:14b5
    bool isAmd14d8 = false;       // PCI 1022:14d8
    bool isAmd14e8 = false;       // PCI 1022:14e8
    bool isAmd14a4 = false;       // PCI 1022:14a4 (Storm Peak TR5)
    bool isShimada = false;       // GLOBAL_IS_SHIMADA (Shimada Peak TR5)
    bool isGranite = false;       // GLOBAL_IS_GRANITE (AM5 Zen5)
    bool isGpt = false;           // GLOBAL_IS_GPT (Strix Halo)
    bool isTr5Es = false;         // is_tr5_es()
    bool isNvl = false;           // GLOBAL_IS_NVL
    bool isArl = false;           // IS_ARL_GLOBAL
    bool isGnrSp = false;         // GLOBAL_IS_GNR_SP
    bool isAdl = false;           // isit_adl()
    bool isRkl = false;           // isit_rkl()
    bool isDdr5 = true;           // isit_ddr5()

    // Discovered bus device addresses for routing simulation:
    std::vector<std::uint8_t> pmicBus2Addrs; // Storm/Shimada Ch A-D (bus=2)
    std::vector<std::uint8_t> pmicBus1Addrs; // Storm/Shimada Ch E-H (bus=1)
    std::vector<std::uint8_t> rcdBus2Addrs;  // RCDRW(2)
    std::vector<std::uint8_t> rcdBus1Addrs;  // RCDRW(1)
    std::vector<std::uint8_t> ckdAddrs;      // DDR5_CKD (0xb0..0xbe)
};

struct S06LaunchedWindow {
    std::string className;
    std::string windowTitle;
    int busIndex = -1;            // 2 = ABCD, 1 = EFGH, -1 = N/A
    int windowIndex = 0;          // 0 or 1 for dual-window pmic_amd
    std::vector<std::uint8_t> probedAddrs;
    bool waQuitOnCloseFalse = true;
    bool waDeleteOnClose = true;
};

struct S06RouteResolution {
    bool supported = false;
    bool disabledDimmTelemetry = false;
    std::string dialogTitle;      // "Not Supported!" when !supported
    std::string dialogText;
    std::vector<S06LaunchedWindow> windows;
    // Audit witness flags for H10, H13, and dimm_flex unconditional fallthrough:
    bool bus2DoubleProbeWitnessed = false;     // H10
    bool ckdWidgetLeakWitnessed = false;       // H13
    bool dimmFlexUncheckedFallthrough = false; // actionDIMM_Flex fallback
};

S06RouteResolution resolveS06MainWindowRoute(const S06PlatformContext &ctx,
                                             const std::string &actionName,
                                             S06ExecutionPolicy policy = S06ExecutionPolicy::SafeHardwareWrite);

// ============================================================================
// 1. Subsystem 1: DDR5 SPD (ddr5_spd, DDR5_SPD_Bin, MB_SMB, RW_MMIO_AMD)
// ============================================================================

static const std::size_t kDdr5SpdMrSize = 64u;
static const std::size_t kDdr5SpdEepromSize = 1024u;
static const std::size_t kDdr5SpdBinFileSize = 8u + kDdr5SpdMrSize + 8u + kDdr5SpdEepromSize; // 0x450 = 1104

struct Ddr5SpdImage {
    std::array<std::uint8_t, 64> mrRegs;
    std::array<std::uint8_t, 1024> eeprom;
    Ddr5SpdImage();
};

// Exact 0x450 (1,104 B) container codec (u64 64 + 64B MR + u64 1024 + 1024B EEPROM).
// Rejects any size != 1104 or bad length headers with -EINVAL.
int decodeDdr5SpdBin(const std::vector<std::uint8_t> &raw, Ddr5SpdImage &out);
int encodeDdr5SpdBin(const Ddr5SpdImage &img, std::vector<std::uint8_t> &out);

// Policy-aware CRC manager (fixes H04 in SafeHardwareWrite; witnesses H04 in Replay).
void updateDdr5SpdCrcs(Ddr5SpdImage &img, S06ExecutionPolicy policy, bool forWrite);

// XMP 3.0 profile name byte mapper (fixes H18 ';'->'j' and '`'->'\'' in SafeHardwareWrite).
char mapXmpProfileNameByte(std::uint8_t b, S06ExecutionPolicy policy);
std::string decodeXmpProfileName(const std::uint8_t *bytes, std::size_t len, S06ExecutionPolicy policy);

// SPD5118 page/register helpers (Intel_Z600_SMBusRegisterSpace_iGetPage/iGetReg).
int spd5118PageForOffset(std::uint32_t offset); // 0..7 or -1 if >= 0x400
int spd5118RegForOffset(std::uint32_t offset);  // 0x80..0xFF or -1 if >= 0x400

// Maps SPD address 0xa0..0xae (even) -> PMIC address 0x90..0x9e (0 if invalid).
std::uint8_t dramPmicPairAddress(std::uint8_t spdAddr);

// R8 Delta #5: MB_SMB::SMB_WR_I2C_WRITE (0x4c91c0, max 255B I2C block write;
// cross-slice provenance: sole ELF caller is vrm2308::wr32 @ 0x2a5faa).
int mbSmbWriteI2cBlock255(R8SmbusI2cTransport &bus,
                          std::uint8_t addr,
                          std::uint8_t reg,
                          const std::vector<std::uint8_t> &data,
                          R8BusStatus *diag = nullptr);

// Transport abstraction supporting Intel Process-Call (0x50, addr+1) quirk & AMD SMBus/I2C.
class R8Spd5118Transport {
public:
    virtual ~R8Spd5118Transport() = default;
    virtual int readHubReg(std::uint8_t addr, std::uint8_t mr, std::uint8_t &out) = 0;
    virtual int writeHubReg(std::uint8_t addr, std::uint8_t mr, std::uint8_t val) = 0;
    virtual int readNvmByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) = 0;
    virtual int writeNvmByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) = 0;
    virtual R8Clock &clock() = 0;
};

// Intel PCH SMBus SPD5118 adapter (MB_SMB: MMIO for NVL/ARL, I/O 0xefa0 for legacy).
// Implements the Intel Process-Call (HST_SA = addr + 1, HST_CNT = 0x50) write quirk.
struct IntelPchSmbusConfig {
    bool isMmio = false;
    std::uint64_t baseAddress = 0xefa0u;
    unsigned maxOuterRetries = 20u;
    unsigned maxInnerPolls = 20u;
    std::uint32_t pollDelayUs = 100u;
};

class IntelPchSpd5118Transport final : public R8Spd5118Transport {
public:
    IntelPchSpd5118Transport(R8LowLevelBus &bus, const IntelPchSmbusConfig &cfg = IntelPchSmbusConfig());

    int readHubReg(std::uint8_t addr, std::uint8_t mr, std::uint8_t &out) override;
    int writeHubReg(std::uint8_t addr, std::uint8_t mr, std::uint8_t val) override;
    int readNvmByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) override;
    int writeNvmByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) override;
    R8Clock &clock() override { return bus_.clock(); }

private:
    int readReg8(std::uint8_t off, std::uint8_t &out);
    int writeReg8(std::uint8_t off, std::uint8_t val);
    int pollComplete();
    int readByteData(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out);
    int writeProcessCallSpd(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val);

    R8LowLevelBus &bus_;
    IntelPchSmbusConfig cfg_;
};

// AMD FCH / DesignWare I2C / ASF SMBus SPD5118 adapter (RW_MMIO_AMD).
// Optional one-time EC mux release EC[bank=0, reg=0x40] = 0 on Storm/Shimada I2C.
class AmdSpd5118Transport final : public R8Spd5118Transport {
public:
    AmdSpd5118Transport(R8SmbusI2cTransport &bus,
                        R8Clock &clk,
                        R8EcTransport *ecMux = nullptr,
                        bool requiresEcMuxRelease = false);

    bool ecMuxReleased() const { return ecMuxReleased_; }

    int readHubReg(std::uint8_t addr, std::uint8_t mr, std::uint8_t &out) override;
    int writeHubReg(std::uint8_t addr, std::uint8_t mr, std::uint8_t val) override;
    int readNvmByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) override;
    int writeNvmByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) override;
    R8Clock &clock() override { return clk_; }

private:
    int ensureMuxReleased();

    R8SmbusI2cTransport &bus_;
    R8Clock &clk_;
    R8EcTransport *ecMux_;
    bool requiresEcMuxRelease_;
    bool ecMuxReleased_;
};

struct SpdReadReport {
    int error = 0;
    unsigned progressPercent = 0; // 100 in SafeHardwareWrite; 98 (1088/1104) in FaithfulElfReplay
    std::vector<std::string> logLines;
};

struct SpdWriteOptions {
    S06ExecutionPolicy policy = S06ExecutionPolicy::SafeHardwareWrite;
    bool leaveWriteProtectOff = false;
    bool writeProtectCriticalParts = true; // blocks 0..9 (0x000..0x27F)
    bool confirmWrite = false;             // MUST be true for SafeHardwareWrite
    bool isAsusJumperBoard = false;        // MAXIMUS / CROSSHA / CIDER hint
    std::uint32_t eepromTwrUs = 5000u;     // 5 ms tWR programming delay in SafeHardwareWrite
};

struct SpdWriteReport {
    int error = 0;
    bool biosWriteEnabled = false;
    bool biosLockFallthroughWitnessed = false; // H02
    bool anyBlockLocked = false;
    std::uint16_t lockedBlockMask = 0;         // bit b = 64B block b locked by MR12/MR13
    std::size_t hubMrRegsBlasted = 0;          // 0 in Safe; 62 in FaithfulElfReplay (H03)
    std::size_t bytesWritten = 0;
    std::size_t bytesSkippedLocked = 0;
    int readbackMismatchOffset = -1;
    std::vector<std::string> logLines;
};

// Checks SPD5118 write-enable via MR11 toggle (fixes H05 when MR11 != 0 in SafeHardwareWrite).
int checkSpd5118WriteEnabled(R8Spd5118Transport &bus,
                             std::uint8_t addr,
                             S06ExecutionPolicy policy,
                             bool &enabledOut);

int readDdr5SpdImage(R8Spd5118Transport &bus,
                     std::uint8_t addr,
                     Ddr5SpdImage &out,
                     S06ExecutionPolicy policy = S06ExecutionPolicy::SafeHardwareWrite,
                     SpdReadReport *reportOut = nullptr);

SpdWriteReport writeDdr5SpdImage(R8Spd5118Transport &bus,
                                 std::uint8_t addr,
                                 Ddr5SpdImage img,
                                 const SpdWriteOptions &opts);

// Models ddr5_spd UI panel session state (file_or_data_loaded guard, Save Current, Load Bin).
class Ddr5SpdSession {
public:
    explicit Ddr5SpdSession(S06ExecutionPolicy policy = S06ExecutionPolicy::SafeHardwareWrite);

    bool isLoaded() const { return loaded_; }
    const Ddr5SpdImage &image() const { return image_; }
    Ddr5SpdImage &mutableImage() { return image_; }
    const std::vector<std::string> &logLines() const { return log_; }

    int loadBinBytes(const std::vector<std::uint8_t> &raw);
    int readFromTarget(R8Spd5118Transport &bus, std::uint8_t addr, SpdReadReport *reportOut = nullptr);
    int saveCurrentBytes(std::vector<std::uint8_t> &rawOut);
    SpdWriteReport writeToTarget(R8Spd5118Transport &bus, std::uint8_t addr, const SpdWriteOptions &opts);
    SpdSnapshot decodeOfflineSnapshot() const;

private:
    S06ExecutionPolicy policy_;
    bool loaded_;
    Ddr5SpdImage image_;
    std::vector<std::string> log_;
};

// ============================================================================
// 2. Subsystem 2: DDR5 PMIC (pmic, pmic_amd, pmic_raw, 4 Threads, EC_PMIC2)
// ============================================================================

enum class PmicVendor : std::uint8_t {
    Unknown = 0,
    Renesas = 1, // R3C=0x80, R3D=0xB3 ("Renasas" sic in ELF; JEP106 Bank 1, ID 0x33)
    Anpec   = 2, // R3C=0x0B, R3D=0x10 ("Anpec"; JEP106 Bank 12, ID 0x10)
    Richtek = 3, // R3C=0x8A, R3D=0x8C ("Richtek"; JEP106 Bank 11, ID 0x0C)
    Gmt     = 4, // R3C=0x0D, R3D=0x85 ("GMT"; JEP106 Bank 14, ID 0x05)
    Mps     = 5  // R3C=0x0B, R3D=0x2A ("MPS"; JEP106 Bank 12, ID 0x2A)
};

struct PmicTelemetry {
    int error = 0;
    unsigned vinBulkMv = 0;
    unsigned v18Mv = 0;
    unsigned v10Mv = 0;
    unsigned swaMv = 0;
    unsigned swbMv = 0;
    unsigned swcMv = 0;
    double swaCurrentA = 0.0;
    double swbCurrentA = 0.0;
    double swcCurrentA = 0.0;
    std::uint8_t tempCode = 0;
    std::string tempLabel; // "<85C", "85C".."135C", ">135C"
    bool sumCurrentClobberWitnessed = false; // H06
};

struct PmicSettings {
    PmicVendor vendor = PmicVendor::Unknown;
    bool secureMode = true;
    unsigned swaStepMv = 5u;
    unsigned swbStepMv = 5u;
    unsigned v18Mv = 1800u;
    unsigned v10Mv = 1000u;
    unsigned swaMv = 1100u;
    unsigned swbMv = 1100u;
    unsigned swcMv = 1800u;
    unsigned fswAKhz = 750u;
    unsigned fswBKhz = 750u;
    unsigned fswCKhz = 750u;
};

PmicVendor decodePmicVendor(std::uint8_t r3c, std::uint8_t r3d);
const char *pmicVendorName(PmicVendor v, S06ExecutionPolicy policy = S06ExecutionPolicy::SafeHardwareWrite);
const char *pmicTempLabel(std::uint8_t r33);

// Renesas High-V Offset Mode (+650 mV readback, quantized -650 mV writeback).
unsigned applyRenesasHackReadMv(unsigned rawMv, bool renHackEnabled);
int encodeRenesasHackWriteMv(unsigned requestedMv,
                             bool renHackEnabled,
                             S06ExecutionPolicy policy,
                             unsigned &hwMvOut);

int setPmicSumCurrent(R8SmbusI2cTransport &bus,
                      std::uint8_t addr,
                      bool enable,
                      S06ExecutionPolicy policy);

int switchPmicAnpecResolution(R8SmbusI2cTransport &bus,
                              std::uint8_t addr,
                              bool highVMode,
                              S06ExecutionPolicy policy);

int readPmicSettings(R8SmbusI2cTransport &bus, std::uint8_t addr, PmicSettings &out);

int readPmicTelemetry(R8SmbusI2cTransport &bus,
                      std::uint8_t addr,
                      S06ExecutionPolicy policy,
                      PmicTelemetry &out,
                      unsigned adcSettleMs = 0u);

int writePmicSettings(R8SmbusI2cTransport &bus,
                      std::uint8_t addr,
                      const PmicSettings &cfg,
                      S06ExecutionPolicy policy);

// Synch All SWA (pushButton_2) / SWB (pushButton_7) across populated DIMMs.
int syncAllPmicRailVoltage(R8SmbusI2cTransport &bus,
                           const std::vector<std::uint8_t> &addrs,
                           bool isSwb,
                           unsigned targetMv,
                           bool renHackEnabled,
                           S06ExecutionPolicy policy);

// 10-register maxout_all_limits (H09: requires maxoutConfirmed == true in SafeHardwareWrite).
int executePmicMaxoutAllLimits(R8SmbusI2cTransport &bus,
                               std::uint8_t addr,
                               bool maxoutConfirmed,
                               S06ExecutionPolicy policy);

// EC_PMIC2 Bank 1 boot-override bridge + Intel pushButton_5 0xCF9 hard-reset gate (H07, H08).
struct EcPmic2ApplyRequest {
    std::uint8_t slot = 0;
    bool highVMode = false;
    bool renHack = false;
    bool renHackVdroop = false;
    std::uint8_t enableMask = 0;
    unsigned swaMv = 1100u;
    unsigned swbMv = 1100u;
    unsigned swcMv = 1800u;
    unsigned v18Mv = 1800u;
    unsigned v10Mv = 1000u;
    unsigned fswAKhz = 750u;
    unsigned fswBKhz = 750u;
    unsigned fswCKhz = 750u;
    double ocpA = 4.0;
    bool triggerPwrgd = false;
    bool triggerPlRst = false;
    bool requestHardResetCf9 = false; // Intel pushButton_5 only
    bool allowHardReset = false;      // Explicit opt-in required alongside hardResetConfirmed (H07)
    bool hardResetConfirmed = false;  // Explicit confirmation required to emit outb(0xCF9, 0x0E)
};

struct EcPmic2ApplyReport {
    int error = 0;
    bool hardResetExecuted = false;
    bool hardResetIntentRecordedOnly = false; // FaithfulElfReplay never fires live 0xCF9 I/O
    bool lowerUnderflowWrappedWitnessed = false; // H08
};

int applyEcPmic2(R8EcTransport &ec,
                 R8LowLevelBus &llBus,
                 const EcPmic2ApplyRequest &req,
                 S06ExecutionPolicy policy,
                 EcPmic2ApplyReport *reportOut = nullptr);

int clearEcPmic2VbootDone(R8EcTransport &ec);
int detectEcPmic2RenHack(R8EcTransport &ec, unsigned maxSlots, bool &renHackActiveOut);

// Models pmic / pmic_amd dual-window worker sessions (PMIC_Working_Thread{,2},
// AMD_PMIC_Working_Thread{,2}) fixing H11 (temperature_main alias & cross-window stop).
class AmdPmicDualBankController {
public:
    static const unsigned kPollIntervalMs = 3000u;

    explicit AmdPmicDualBankController(S06ExecutionPolicy policy = S06ExecutionPolicy::SafeHardwareWrite);

    void configureWindow(unsigned windowIdx, const std::vector<std::uint8_t> &addrs, bool renHack);
    void setTelemetryEnabled(unsigned windowIdx, bool enabled);
    bool isTelemetryEnabled(unsigned windowIdx) const;

    // Worker 1 (AMD_PMIC_Working_Thread / PMIC_Working_Thread): telemetry poll.
    int runTelemetryWorkerPass(unsigned windowIdx, R8SmbusI2cTransport &bus);
    // Worker 2 (AMD_PMIC_Working_Thread2 / PMIC_Working_Thread2): settings refresh (+650 mV ren_hack).
    int runSettingsWorkerPass(unsigned windowIdx, std::size_t dimmIdx, R8SmbusI2cTransport &bus);

    // UI monitor readback (witnesses H11 temperature_main alias in FaithfulElfReplay).
    std::vector<std::string> displayedTemperatures(unsigned windowIdx, bool *aliasWitnessedOut = nullptr) const;
    const std::vector<PmicTelemetry> &windowTelemetry(unsigned windowIdx) const;
    const PmicSettings &windowSelectedSettings(unsigned windowIdx) const;

    // Window close (witnesses H11 clearing both windows' start_tele in FaithfulElfReplay).
    void closeWindow(unsigned windowIdx);

private:
    S06ExecutionPolicy policy_;
    std::array<std::vector<std::uint8_t>, 2> addrs_;
    std::array<bool, 2> renHack_;
    std::array<bool, 2> telemetryRunning_;
    std::array<std::vector<PmicTelemetry>, 2> telemetry_;
    std::array<std::vector<std::string>, 2> temperatures_;
    std::array<PmicSettings, 2> selectedSettings_;
};

// Models pmic_raw register viewer/editor (fixing H12 double-call quirk in SafeHardwareWrite).
class PmicRawController {
public:
    explicit PmicRawController(S06ExecutionPolicy policy = S06ExecutionPolicy::SafeHardwareWrite);

    std::size_t maxSupportedDimms() const;
    const std::vector<std::uint8_t> &cachedRegisters() const { return registers_; }
    bool earlyReturnClearWitnessed() const { return earlyReturnWitnessed_; }

    int refreshRegisters(R8SmbusI2cTransport &bus, std::uint8_t addr, std::size_t regCount = 0x40u);
    int writeRawRegister(R8SmbusI2cTransport &bus, std::uint8_t addr, std::uint8_t reg, std::uint8_t val);

private:
    S06ExecutionPolicy policy_;
    std::vector<std::uint8_t> registers_;
    bool earlyReturnWitnessed_;
};

// ============================================================================
// 3. Subsystem 3: DDR5 CKD (25B @ 0xB0..0xBE) & RCD (JESD82-511 576B + DFE)
// ============================================================================

static const std::size_t kDdr5CkdRegCount = 25u;
extern const std::uint8_t kDdr5CkdRegOffsets[kDdr5CkdRegCount]; // 0x00..0x07, 0x28..0x29, 0x40..0x4E

std::vector<std::uint8_t> discoverDdr5CkdAddresses(R8SmbusI2cTransport &bus,
                                                   const std::vector<std::uint8_t> &spdAddrs);
int readDdr5CkdRegs(R8SmbusI2cTransport &bus,
                    std::uint8_t addr,
                    std::array<std::uint8_t, 25> &out);
int writeDdr5CkdRegs(R8SmbusI2cTransport &bus,
                     std::uint8_t addr,
                     const std::array<std::uint8_t, 25> &regs);

// Structured DDR5 CKD bit-packing helper (F19: RW00[7:4] inverted QCK polarity & RW40..42 BCD).
struct Ddr5CkdConfig {
    std::uint8_t rw00HostMode = 0u;           // RW00[1:0]
    std::uint8_t rw00PllMode = 0u;            // RW00[3:2]
    std::array<bool, 4> qckEnabled;           // RW00[4..7]: true=Enabled (UI combo idx 0), false=Disabled (idx 1)
    std::array<bool, 4> rw01OutputBits;       // RW01[3:0]
    std::array<std::uint8_t, 4> rw02Fields;   // RW02[1:0], [3:2], [5:4], [7:6]
    std::uint8_t rw03LoField = 0u;            // RW03[1:0]
    std::uint8_t rw03HiField = 0u;            // RW03[5:4]
    std::array<std::uint8_t, 4> rw04To07Fields; // RW04..RW07[4:0]
    bool rw28Bit0 = false;                    // RW28[0]
    bool rw28Bit1 = false;                    // RW28[1]
    bool rw28Bit7 = false;                    // RW28[7]
    bool rw29Bit0 = false;                    // RW29[0]
    bool rw29Bit1 = false;                    // RW29[1]
    std::uint8_t rw40Bcd = 0u;                // RW40 2-digit BCD (0..99)
    std::uint16_t rw41To42Bcd = 0u;           // RW41..RW42 4-digit BCD (0..9999)
    std::uint8_t rw4eRaw = 0u;                // RW4E raw byte
    Ddr5CkdConfig();
};

inline bool ckdQckEnabledFromComboIndex(int comboIdx) { return comboIdx == 0; }
inline int ckdQckComboIndexFromEnabled(bool enabled) { return enabled ? 0 : 1; }

int packDdr5CkdConfig(const Ddr5CkdConfig &cfg,
                      const std::array<std::uint8_t, 25> &baseRegs,
                      std::array<std::uint8_t, 25> &outRegs);

int unpackDdr5CkdConfig(const std::array<std::uint8_t, 25> &regs,
                        Ddr5CkdConfig &outCfg);

struct Ddr5RcdSnapshot {
    std::array<std::uint8_t, 96> chCommon[2];   // ChA/ChB PG0 RW00..RW5F (2 x 96B)
    std::array<std::uint8_t, 32> chPaged[2][6]; // ChA/ChB PG0..PG5 RW60..RW7F (12 x 32B)
    Ddr5RcdSnapshot();
};

// Bitfield helpers matching ui_ddr5_rcd::getval (0x526aa0) / setval (0x526af0).
std::uint8_t rcdGetBitfield(std::uint8_t byteVal, unsigned loBit, unsigned hiBit);
std::uint8_t rcdSetBitfield(std::uint8_t byteVal, unsigned loBit, unsigned hiBit, std::uint8_t fieldVal);

std::vector<std::uint8_t> discoverDdr5RcdAddresses(
    R8SmbusI2cTransport &bus,
    S06ExecutionPolicy policy = S06ExecutionPolicy::SafeHardwareWrite);

int readRcdDword(R8SmbusI2cTransport &bus,
                 std::uint8_t addr,
                 std::uint8_t ch,
                 std::uint8_t page,
                 std::uint8_t reg,
                 std::array<std::uint8_t, 4> &out);

// Fixes H14 in SafeHardwareWrite (rejects len != 4 with -EINVAL).
int writeRcdDword(R8SmbusI2cTransport &bus,
                  std::uint8_t addr,
                  std::uint8_t ch,
                  std::uint8_t page,
                  std::uint8_t reg,
                  const std::uint8_t *data,
                  std::size_t len,
                  S06ExecutionPolicy policy = S06ExecutionPolicy::SafeHardwareWrite);

int readRcdFullSnapshot(R8SmbusI2cTransport &bus, std::uint8_t addr, Ddr5RcdSnapshot &out);

// Forces RW04 (Command Space, chCommon[0/1][4]) = 0x00 during bulk write.
int writeRcdFullSnapshot(R8SmbusI2cTransport &bus,
                         std::uint8_t addr,
                         Ddr5RcdSnapshot snap,
                         S06ExecutionPolicy policy = S06ExecutionPolicy::SafeHardwareWrite);

int executeRcdCommand(R8SmbusI2cTransport &bus, std::uint8_t addr, std::uint8_t cmd);

int enableRcdErrorCounter(R8SmbusI2cTransport &bus, std::uint8_t addr, std::uint8_t ch);

int readRcdDfeErrors(R8SmbusI2cTransport &bus,
                     std::uint8_t addr,
                     std::array<std::uint16_t, 8> &chAOut,
                     std::array<std::uint16_t, 8> &chBOut);

std::string formatRcdDumpText(std::uint8_t addr, const Ddr5RcdSnapshot &snap);

// Models ui_ddr5_rcd + 4 embedded threads + ui_ddr5_rcd_error bounded lifecycle.
struct RcdWorkerShutdownReport {
    int error = 0;
    unsigned polls = 0;
    bool errorWindowClosed = false;
    bool timedOut = false;
};

class RcdPanelCoordinator {
public:
    static const unsigned kPollIntervalMs = 500u;

    RcdPanelCoordinator();

    void setWorkerRunning(unsigned workerIdx, bool running); // 0=Work,1=Write,2=Dump,3=Err
    void setErrorWindowOpen(bool open);
    bool isErrorWindowOpen() const { return errorWindowOpen_; }
    const std::array<std::uint16_t, 8> &lastChAErrors() const { return lastChA_; }
    const std::array<std::uint16_t, 8> &lastChBErrors() const { return lastChB_; }

    int runWorkingThreadRead(R8SmbusI2cTransport &bus, std::uint8_t addr, Ddr5RcdSnapshot &out);
    int runWritingThreadWrite(R8SmbusI2cTransport &bus, std::uint8_t addr,
                              const Ddr5RcdSnapshot &snap, S06ExecutionPolicy policy);
    int runDumperThread(R8SmbusI2cTransport &bus, const std::vector<std::uint8_t> &addrs,
                        std::string &dumpTextOut);
    int runErrorThreadPoll(R8SmbusI2cTransport &bus, std::uint8_t addr);

    RcdWorkerShutdownReport closeAllBounded(R8Clock &clock,
                                            unsigned maxPollsPerWorker = 1000u,
                                            std::uint32_t pollDelayUs = 1000u);

private:
    std::array<bool, 4> running_;
    bool errorWindowOpen_;
    std::array<std::uint16_t, 8> lastChA_;
    std::array<std::uint16_t, 8> lastChB_;
};

// ============================================================================
// 4. Subsystem 4: DIMM Flex 1/2/3 (dimm_flex{,2,3} + 3 Embedded Reader Threads)
// ============================================================================

enum class DimmFlexGen {
    AdlFlex1,
    ArlFlex2,
    NvlFlex3
};

struct DimmFlexStatus {
    bool enabled = false;
    std::uint8_t temperatureC = 0;
    std::uint8_t activeLevel = 1u; // raw EC[1, 0xc5] + 1
    std::uint8_t thresholdL1C = 0;
    std::uint8_t thresholdL2C = 0;
};

std::uint8_t dimmFlexTempEcReg(DimmFlexGen gen, const std::string &boardProduct);
int readDimmFlexStatus(R8EcTransport &ec,
                       DimmFlexGen gen,
                       const std::string &boardProduct,
                       DimmFlexStatus &out);
int setDimmFlexEnable(R8EcTransport &ec, bool enable);
int setDimmFlexThresholds(R8EcTransport &ec, std::uint8_t l1C, std::uint8_t l2C);

// CSV .sav profile codec for dimm_flex (mem_profile.sav).
// Supports single-row and multi-row files with optional trailing comma per line.
std::string encodeDimmFlexProfileCsv(const std::vector<std::uint32_t> &timings);
int decodeDimmFlexProfileTable(const std::string &csv,
                               std::vector<std::vector<std::uint32_t>> &rowsOut);
int decodeDimmFlexProfileCsv(const std::string &csv, std::vector<std::uint32_t> &out);

// Bounded worker shutdown & UI-thread combo snapshot (fixes H15 spin-wait deadlock & UI race).
struct DimmFlexStopReport {
    int error = 0;
    unsigned polls = 0;
    bool spinDeadlockHazardWitnessed = false; // H15
};

class DimmFlexWorkerCoordinator {
public:
    static const unsigned kPollIntervalMs = 1000u;

    explicit DimmFlexWorkerCoordinator(DimmFlexGen gen,
                                       S06ExecutionPolicy policy = S06ExecutionPolicy::SafeHardwareWrite);

    DimmFlexGen generation() const { return gen_; }
    void snapshotComboIndexOnUiThread(int index) { comboIndex_.store(index); }
    int comboIndexSnapshot() const { return comboIndex_.load(); }
    void setWorkerBusyForTest(bool busy) { workerBusy_.store(busy); }
    bool isStopRequested() const { return stopRequested_.load(); }
    bool isWorkerBusy() const { return workerBusy_.load(); }

    // Stops reader thread with finite bound (returns -ETIMEDOUT if stuck, never hangs).
    DimmFlexStopReport stopAndWaitBounded(R8Clock &clock,
                                          unsigned maxPolls = 5000u,
                                          std::uint32_t pollDelayUs = 1000u);

private:
    DimmFlexGen gen_;
    S06ExecutionPolicy policy_;
    std::atomic<int> comboIndex_;
    std::atomic<bool> stopRequested_;
    std::atomic<bool> workerBusy_;
};

// ============================================================================
// 5. Subsystem 5: Memory Timings (arl_memtime, nvl_memtime, gnr_memtime)
// ============================================================================

struct NvlSagvConfig {
    std::uint64_t mchbar = 0;
    unsigned maxDynamicFreqPolls = 200u; // GET_DYNAMIC_FREQ 0xc8
    unsigned maxMsrPolls = 100u;         // getval_frommem2 0x64
    std::uint32_t pollDelayUs = 1u;
};

// Resolves MCHBAR from PCI 0:0:0 + 0x48 (and +0x4c high dword when isNvl).
// Verifies Intel host bridge vendor (PCI 0:0:0 & 0xFFFF == 0x8086) BEFORE
// reading 0x48/0x4C, refusing non-Intel hosts with -ENODEV.
int resolveIntelMchbar(R8LowLevelBus &bus, bool isNvl, std::uint64_t &mchbarOut);

// R8 Delta #1 + H01: GET_DYNAMIC_FREQ (0x241f00) & SET_DYNAMIC_FREQ (0x242000).
int readDynamicFreqSagv(R8LowLevelBus &bus,
                        const NvlSagvConfig &cfg,
                        S06ExecutionPolicy policy,
                        std::uint8_t &pointOut);

int writeDynamicFreqSagv(R8LowLevelBus &bus,
                         const NvlSagvConfig &cfg,
                         S06ExecutionPolicy policy,
                         std::uint8_t point);

// R8 Delta #2: NVL_MEMTWEAKIT_Timings::getval_frommem2 (SAGV switch + extra Rdmsr + restore).
int readNvlTimingMailbox(R8LowLevelBus &bus,
                         const NvlSagvConfig &cfg,
                         std::uint8_t reg,
                         std::uint8_t target,
                         int shift,
                         std::uint64_t mask,
                         S06ExecutionPolicy policy,
                         std::uint32_t &out,
                         bool *sagvSwitchedOut = nullptr);

// Authoritative ARL/NVL Split tRDPDEN (UI index 0x21, 10-bit) bitfield layout:
//   Low  5 bits: OCMB reg 6 bits [31:27] (shift 27, mask 0x1F)
//   High 5 bits: OCMB reg 7 bits [4:0]   (shift 0,  mask 0x1F, hiValShift 5)
static const std::uint8_t kTrdpdenLoReg = 0x06u;
static const int kTrdpdenLoShift = 27;
static const std::uint64_t kTrdpdenLoMask = 0x1Fu;
static const std::uint8_t kTrdpdenHiReg = 0x07u;
static const int kTrdpdenHiShift = 0;
static const std::uint64_t kTrdpdenHiMask = 0x1Fu;
static const unsigned kTrdpdenHiValShift = 5u;

// GearDown / Gear-2 timing write encoder: ceil(value / 2) matching ELF ((u + 1) - ((u & 1) == 0)) >> 1.
std::uint32_t encodeGear2Timing(std::uint32_t value);
std::uint32_t encodeGeardownTimingValue(std::uint32_t value, bool geardownEnabled);

// R8 Delta #4 + H16: ARL / NVL OC Mailbox (MSR 0x150) timing write.
// Skips uiIndex == 0x3d (61 = tRPPB) on NVL. Bounds busy poll in SafeHardwareWrite.
// Rejects value > mask with -ERANGE in SafeHardwareWrite (saturates to mask in Replay).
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
                       unsigned maxMsrPolls = 100u,
                       bool geardownEnabled = false);

// Split-bitfield write for UI index 0x21 (33 = tRDPDEN) on ARL & NVL.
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
                             unsigned maxMsrPolls = 100u,
                             bool geardownEnabled = false);

// ARL / NVL per-MC/Channel RTL & IOL OCMB write (0x8000101F + 0x8000121F ARL / 0x8000111F NVL).
int writeRtlIolMailbox(R8LowLevelBus &bus,
                       bool isNvl,
                       std::uint8_t mc,
                       std::uint8_t ch,
                       const std::array<std::uint8_t, 4> &rtlBytes,
                       const std::array<std::uint8_t, 8> &iolNibbles,
                       S06ExecutionPolicy policy,
                       unsigned maxMsrPolls = 100u);

// R8 Delta #3: nvl_memtime::refresh() CR index 5 ("1" if 0, "2" if non-zero).
std::string formatNvlTimingValue(unsigned uiIndex, std::uint64_t rawValue, bool r8Format = true);

// ODT Matrix indicator (MCHBAR + 0xe088): bit 8 on NVL, bit 24 on ARL.
bool decodeOdtMatrixEnabled(std::uint32_t mchbarE088, bool isNvl);
bool decodeNvlGeardownEnabled(std::uint32_t mchbarE088);

// Reads MCHBAR + 0x13d98 memory frequency word.
int readIntelMemoryFreqReg(R8LowLevelBus &bus, std::uint64_t mchbar, std::uint32_t &out);

// GNR_SP_MEM_CFG::get_actual_timing (0x2486d0) exact timing formulas.
std::uint64_t computeGnrActualTiming(const std::string &fieldName,
                                     std::uint64_t raw,
                                     int cmdRate);

// GNR-SP MC channel training registers: RTL (0x3f10..0x3f1c), IOL (0x3f30..0x3f3c), IOCOMP (0x3f40..0x3f4c).
struct GnrChannelTrainingRegs {
    std::array<std::uint32_t, 4> rtl;
    std::array<std::uint32_t, 4> iol;
    std::array<std::uint32_t, 4> iocomp;
    GnrChannelTrainingRegs();
};

int readGnrChannelTrainingRegs(R8LowLevelBus &bus,
                               std::uint64_t mcBar,
                               GnrChannelTrainingRegs &out);

// SPR-WS / EMR read-only IMC topology via uncore UBOX 8086:3251 ({0xFE, 0x7E, 0x3E, 0x1E}:00.1).
// Decodes public MMIO_BASE (0xD0), MEM0..3_BAR (0xD8..0xE4), MCMTR (+0x20EF8),
// and DIMMMTR (+0x2080C/+0x20810, Ch1 +0x8000). Never touches client MCHBAR or writes hardware.
struct SprImcDimmSlot {
    std::uint8_t mc;
    std::uint8_t channel;
    std::uint8_t slot;
    bool populated;
    std::uint8_t ranks;
    std::uint32_t dimmmtrRaw;
    SprImcDimmSlot();
};

struct SprImcController {
    std::uint8_t index;
    bool enabled;
    bool clockGated;
    std::uint32_t barRegRaw;
    std::uint64_t memBar;
    std::uint32_t mcmtrRaw;
    bool closePage;
    bool eccEnabled;
    bool normalMode;
    std::array<std::array<SprImcDimmSlot, 2>, 2> dimmSlots;
    SprImcController();
};

struct SprImcTopology {
    std::uint8_t uboxBus;
    std::uint32_t uboxPciId;
    std::uint32_t mmioBaseReg;
    std::uint64_t mmioBase;
    std::array<SprImcController, 4> mcs;
    std::vector<SprImcDimmSlot> populatedDimms;
    bool eccEnabled;
    SprImcTopology();
};

int readSprImcTopology(R8LowLevelBus &bus, SprImcTopology &out);

// ============================================================================
// 6. Subsystem 6: Hidden DRAM Tuners (dram_tuners, gnr_dram_tuners, nvl_dram_tuners)
// ============================================================================

// Fixes H17 Windows backslash paths (mrcreg\adl\reg*.txt -> mrcreg/adl/reg*.txt)
// and rejects absolute paths / ".." traversal in SafeHardwareWrite.
std::string normalizeDramTunerPath(const std::string &rawPath, S06ExecutionPolicy policy);
int normalizeDramTunerPathChecked(const std::string &rawPath,
                                  S06ExecutionPolicy policy,
                                  std::string &out);

struct MrcRegDefineEntry {
    std::string name;
    std::uint64_t value = 0;
};

int parseMrcRegDefines(const std::string &text, std::vector<MrcRegDefineEntry> &out);

// R8 Delta #6: GNR_SP_MEM_CFG 4 updated tuner strings + 6 read-only tabs.
struct GnrTunerStringDelta {
    const char *oldLabel;
    const char *newR8Label;
    unsigned occurrences;
};

const std::vector<GnrTunerStringDelta> &gnrSpR8TunerStringDeltas();
const std::vector<std::string> &gnrDramTunerTabNames(); // 6 tabs: DDRINTF..DDRD0
const std::vector<std::string> &nvlDramTunerTabNames(); // 4 tabs

// ============================================================================
// 7. Modular Board Panel Registry Hook (12 Offline Capture Actions)
// ============================================================================
// Exact signature matching gui/core/board_panel.cpp::findR8PanelAction:
//   using RegistryFn = PanelActionTable (*)();
PanelActionTable r84S06Actions();

} } // namespace octool::core
