// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel.h"
#include "board_panel_registry.h"
#include "r8_hw_transport.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace octool { namespace core {

class R8SysfsTransport;

// ============================================================================
// R8.4-S01: Low-Level RW_* Debug Tools Core (Zero-Qt, Strict C++11)
//
// Covers all 8 S01 classes disassembled from octool-linux/octool:
//   1. rw_msr        (actionRW_MSR)
//   2. rw_ioport     (actionRW_IOPort)
//   3. rw_pci        (actionRW_PCI)
//   4. rw_memory     (actionRW_Memory)
//   5. rw_ecram      (actionRW_ECRAM)
//   6. rw_ocmb       (actionRW_OCMB, Client / SPR)
//   7. rw_ocmb_gnr   (actionRW_OCMB, GNR-SP / NVL)
//   8. rw_biosmb     (actionRW_PCODE_MB)
// ============================================================================

// Execution mode separating safe live product execution (default) from
// deterministic quirk-witness replay of the original Linux ELF binary.
enum class R84S01Mode {
    SafeHardwareWrite,
    FaithfulElfReplay
};

struct R84S01Status {
    int error = 0;            // 0 or negative -errno
    int resumeError = 0;      // EC arbitration startEc() error if applicable
    bool writeAttempted = false;
    bool showsDialog = false;
    std::string dialogTitle;
    std::string dialogText;
    std::string detail;
};

struct R84S01PresetEntry {
    const char *label;
    std::uint8_t value;
    const char *hexText;
};

// Strict hexadecimal parser: trims ASCII whitespace, rejects empty/signed/
// trailing-garbage input with -EINVAL and overflow (> maxValue) with -ERANGE.
int r84ParseHexStrict(const std::string &text,
                      std::uint64_t &out,
                      std::uint64_t maxValue,
                      bool allow0xPrefix = true);

// Legacy Qt QString::toLong/toULong/toUInt(&ok, 16) witness parser used in
// FaithfulElfReplay where original slots ignored ok (invalid -> 0).
std::uint64_t r84ParseHexLegacyQt(const std::string &text,
                                  bool signed64Limit,
                                  bool &okOut);

std::string r84FormatHexUpper(std::uint64_t value, unsigned minDigits);
std::string r84FormatHexLowerUnpadded(std::uint32_t value);

// ============================================================================
// 1. rw_msr (MSR Read/Write Debug Tool)
// ============================================================================

struct R84RwMsrCoreReading {
    unsigned physCore = 0;
    unsigned logicalCpu = 0;
    std::uint32_t edx = 0;
    std::uint32_t eax = 0;
    int error = 0;
};

struct R84RwMsrRefreshResult {
    R84S01Status status;
    std::uint32_t msrAddress = 0;
    int selectedComboIndex = 0;
    unsigned coresReadCount = 0;
    std::vector<R84RwMsrCoreReading> readings;
    std::string formattedDump;
    bool autoFilled = false;
    int autoFillSourceCore = -1;
    std::string autoFillEdxHex;
    std::string autoFillEaxHex;
    bool legacyAutoFillShiftWitnessed = false;
    bool legacyFirstFillStuckWitnessed = false;
    bool legacyUnfilteredReadWitnessed = false;
};

struct R84RwMsrWriteResult {
    R84S01Status status;
    std::uint32_t msrAddress = 0;
    std::uint32_t edx = 0;
    std::uint32_t eax = 0;
    unsigned coresWritten = 0;
    int firstBusError = 0;
};

class R84RwMsrController {
public:
    static const unsigned kPollIntervalMs = 500u;

    R84RwMsrController(R8LowLevelBus &bus,
                       const std::vector<unsigned> &physicalCoreLogicalIds,
                       R84S01Mode mode = R84S01Mode::SafeHardwareWrite);

    const char *windowTitle() const { return "RW MSR"; }
    R84S01Mode mode() const { return mode_; }
    std::size_t physicalCoreCount() const { return coreLogicalIds_.size(); }
    std::vector<std::string> comboItems() const;

    bool pollingActive() const { return pollingActive_; }
    bool firstFillPending() const { return firstFill_; }
    unsigned activeTimerConnections() const { return activeTimerConnections_; }
    bool duplicateTimerConnectWitnessed() const { return activeTimerConnections_ > 1u; }
    std::uint32_t activeMsrAddress() const { return msrAddress_; }

    // Equivalent to on_pushButton_clicked ("Read").
    R84S01Status startRead(const std::string &msrHex, int comboIndex = 0);

    // Equivalent to refreshit() timer slot.
    R84RwMsrRefreshResult refresh(int comboIndex = 0);

    // Equivalent to on_pushButton_2_clicked ("Write").
    R84RwMsrWriteResult write(const std::string &msrHex,
                              const std::string &edxHex,
                              const std::string &eaxHex,
                              int comboIndex = 0);

    // Explicit teardown (original closeEvent was a 5B no-op).
    void close();

private:
    R8LowLevelBus &bus_;
    std::vector<unsigned> coreLogicalIds_;
    R84S01Mode mode_;
    std::uint32_t msrAddress_;
    bool firstFill_;
    bool pollingActive_;
    unsigned activeTimerConnections_;
};

// ============================================================================
// 2. rw_ioport (I/O Port Read/Write Debug Tool)
// ============================================================================

enum class R84IoWidth {
    Byte = 1,
    Word = 2
};

struct R84RwIoPortConfig {
    R84S01Mode mode = R84S01Mode::SafeHardwareWrite;
    // Safe default: single-port read ONLY (eliminates speculative 256-port
    // read side-effect hazard on EC/ACPI/SMBus/SIO ports).
    bool allowRangeScan256 = false;
};

struct R84RwIoPortRefreshResult {
    R84S01Status status;
    std::uint16_t basePort = 0;
    R84IoWidth width = R84IoWidth::Word;
    unsigned portsReadCount = 0;
    std::vector<std::uint16_t> values;
    std::string formattedDump;
    bool autoFilled = false;
    std::string autoFillValueHex;
    bool legacySpeculativeScanWitnessed = false;
    bool legacyWraparoundWitnessed = false;
};

struct R84RwIoPortWriteResult {
    R84S01Status status;
    std::uint16_t port = 0;
    R84IoWidth width = R84IoWidth::Word;
    std::uint16_t value = 0;
    int firstBusError = 0;
};

class R84RwIoPortController {
public:
    static const unsigned kPollIntervalMs = 2000u;

    explicit R84RwIoPortController(R8LowLevelBus &bus,
                                   const R84RwIoPortConfig &config = R84RwIoPortConfig());

    const char *windowTitle() const { return "RW IOPort"; }
    const R84RwIoPortConfig &config() const { return config_; }
    void setAllowRangeScan256(bool allow) { config_.allowRangeScan256 = allow; }

    bool pollingActive() const { return pollingActive_; }
    unsigned activeTimerConnections() const { return activeTimerConnections_; }
    bool duplicateTimerConnectWitnessed() const { return activeTimerConnections_ > 1u; }

    R84S01Status startRead(const std::string &portHex, R84IoWidth width = R84IoWidth::Word);
    R84RwIoPortRefreshResult refresh(R84IoWidth width = R84IoWidth::Word);
    R84RwIoPortWriteResult write(const std::string &portHex,
                                 const std::string &valueHex,
                                 R84IoWidth width = R84IoWidth::Word);
    void close();

private:
    R8LowLevelBus &bus_;
    R84RwIoPortConfig config_;
    std::uint16_t basePort_;
    bool firstFill_;
    bool pollingActive_;
    unsigned activeTimerConnections_;
};

// ============================================================================
// 3. rw_pci (PCI Configuration Space Debug Tool)
// ============================================================================

struct R84PciDeviceEntry {
    std::uint8_t bus = 0;
    std::uint8_t device = 0;
    std::uint8_t function = 0;
    std::uint16_t vendorId = 0;
    std::uint16_t deviceId = 0;

    std::uint32_t packedBdf() const {
        return (static_cast<std::uint32_t>(bus) << 8u) |
               ((static_cast<std::uint32_t>(device) & 0x1Fu) << 3u) |
               (static_cast<std::uint32_t>(function) & 0x07u);
    }
};

struct R84RwPciConfig {
    R84S01Mode mode = R84S01Mode::SafeHardwareWrite;
    // False = legacy 256-byte PCI config space (0x00..0xFC).
    // True  = PCIe ECAM extended 4096-byte config space (0x000..0xFFC).
    bool allowExtendedConfig4k = false;
};

struct R84RwPciRefreshResult {
    R84S01Status status;
    int deviceIndex = -1;
    std::uint16_t windowBaseOffset = 0;
    std::array<std::uint32_t, 64> dwords{};
    unsigned dwordsRead = 0;
    std::string formattedDump;
    bool legacyEmptyIndexFaultWitnessed = false;
};

struct R84RwPciWriteResult {
    R84S01Status status;
    int deviceIndex = -1;
    std::uint16_t offset = 0;
    std::uint32_t value = 0;
    int firstBusError = 0;
    bool legacyEmptyIndexFaultWitnessed = false;
    bool legacyOffsetTruncatedWitnessed = false;
};

class R84RwPciController {
public:
    static const unsigned kPollIntervalMs = 2000u;

    R84RwPciController(R8LowLevelBus &bus,
                       const std::vector<R84PciDeviceEntry> &devices,
                       const R84RwPciConfig &config = R84RwPciConfig());

    const char *windowTitle() const { return "RW PCI"; }
    const R84RwPciConfig &config() const { return config_; }
    const std::vector<R84PciDeviceEntry> &devices() const { return devices_; }
    std::vector<std::string> comboItems() const;

    bool pollingActive() const { return pollingActive_; }

    R84RwPciRefreshResult refresh(int deviceIndex, std::uint16_t windowBaseOffset = 0u);
    R84RwPciWriteResult write(int deviceIndex,
                              const std::string &offsetHex,
                              const std::string &valueHex);
    void close();

private:
    R8LowLevelBus &bus_;
    std::vector<R84PciDeviceEntry> devices_;
    R84RwPciConfig config_;
    bool pollingActive_;
};

// ============================================================================
// 4. rw_memory (Physical Memory / MMIO Debug Tool -- CRITICAL Write Hazard Fix)
// ============================================================================

struct R84RwMemoryConfig {
    R84S01Mode mode = R84S01Mode::SafeHardwareWrite;
    // Safe default: reject reads/writes targeting physical address 0x00000000
    // unless explicitly authorized.
    bool allowPhysicalZero = false;
};

struct R84RwMemoryRefreshResult {
    R84S01Status status;
    std::uint64_t baseAddress = 0;
    std::array<std::uint32_t, 64> dwords{};
    unsigned dwordsRead = 0;
    std::string formattedDump;
    bool autoFilled = false;
    std::string autoFillValueHex;
    bool legacySignedLongOverflowWitnessed = false;
};

struct R84RwMemoryWriteResult {
    R84S01Status status;
    std::uint64_t baseAddress = 0;
    std::uint64_t offset = 0;
    std::uint64_t writtenPhysAddress = 0;
    int writtenWidth = 0; // 4 or 8
    std::uint64_t requestedValue = 0;
    std::uint64_t writtenValue = 0;
    int firstBusError = 0;
    bool legacySignedLongOverflowWitnessed = false;
    bool legacyPhysZeroHazardWitnessed = false;
    bool legacyUpper32TruncatedWitnessed = false;
};

class R84RwMemoryController {
public:
    static const unsigned kPollIntervalMs = 2000u;

    explicit R84RwMemoryController(R8LowLevelBus &bus,
                                   const R84RwMemoryConfig &config = R84RwMemoryConfig());

    const char *windowTitle() const { return "RW Memory"; }
    const R84RwMemoryConfig &config() const { return config_; }
    bool pollingActive() const { return pollingActive_; }
    std::uint64_t activeBaseAddress() const { return baseAddress_; }

    R84S01Status startRead(const std::string &addressHex);
    R84RwMemoryRefreshResult refresh();

    // explicitWidth: 0 = auto (8 if value > 0xFFFFFFFF else 4), or 4 / 8.
    // Routes exclusively through r8MmioWrite(bus_, base, offset, width, val)
    // in SafeHardwareWrite, eliminating the RW_MMIO::Wr_MMIO* phys-0x0 hazard
    // and Linux /dev/mem Write_MMIO64 upper-32-bit truncation.
    R84RwMemoryWriteResult write(const std::string &addressHex,
                                 const std::string &valueHex,
                                 const std::string &offsetHex = "0",
                                 int explicitWidth = 0);
    void close();

private:
    R8LowLevelBus &bus_;
    R84RwMemoryConfig config_;
    std::uint64_t baseAddress_;
    bool firstFill_;
    bool pollingActive_;
    bool signedLongOverflowOnRead_;
};

// ============================================================================
// 5. rw_ecram (Embedded Controller Banked RAM Debug Tool)
// ============================================================================

// Self-contained bounded ACPI EC 0x66/0x62 adapter layered over R8LowLevelBus
// and R8EcLimits (zero infinite spins, explicit bank select on every access,
// ref-counted stopEc/startEc arbitration).
class R84BoundedEcPortAdapter final : public R8EcTransport {
public:
    explicit R84BoundedEcPortAdapter(R8LowLevelBus &bus,
                                     const R8EcLimits &limits = R8EcLimits(),
                                     std::uint16_t cmdPort = 0x66u,
                                     std::uint16_t dataPort = 0x62u);

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override;
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override;
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override;
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override;
    int stopEc() override;
    int startEc() override;
    int readEcI2c(std::uint8_t addr, std::uint8_t reg,
                  std::uint8_t *buf, std::size_t len) override;
    int writeEcI2c(std::uint8_t addr, std::uint8_t reg,
                   const std::uint8_t *buf, std::size_t len) override;

    unsigned stopDepth() const { return stopDepth_; }
    unsigned bankSelectCount() const { return bankSelectCount_; }

private:
    int waitIbfClear();
    int waitObfRead(std::uint8_t &out);
    int selectBank(std::uint8_t bank);

    R8LowLevelBus &bus_;
    R8EcLimits limits_;
    std::uint16_t cmdPort_;
    std::uint16_t dataPort_;
    unsigned stopDepth_;
    unsigned bankSelectCount_;
};

struct R84RwEcRamRefreshResult {
    R84S01Status status;
    std::uint8_t bank = 0;
    std::array<std::uint8_t, 256> bytes{};
    unsigned bytesRead = 0;
    std::string formattedDump;
    bool autoFilled = false;
    std::string autoFillValueHex;
    bool arbitrated = false;
    bool legacyStaleBankSkipWitnessed = false;
    bool legacyUnarbitratedAccessWitnessed = false;
};

struct R84RwEcRamWriteResult {
    R84S01Status status;
    std::uint8_t bank = 0;
    std::uint8_t offset = 0;
    std::uint8_t value = 0;
    bool arbitrated = false;
    bool legacyUnarbitratedAccessWitnessed = false;
};

class R84RwEcRamController {
public:
    static const unsigned kPollIntervalMs = 2000u;

    explicit R84RwEcRamController(R8EcTransport &ec,
                                  R84S01Mode mode = R84S01Mode::SafeHardwareWrite);

    // SafeHardwareWrite fixes the original copy-paste title ("RW IOPort" -> "RW ECRAM").
    const char *windowTitle() const;
    R84S01Mode mode() const { return mode_; }
    bool pollingActive() const { return pollingActive_; }

    R84RwEcRamRefreshResult refresh(const std::string &bankHex = "0",
                                    const std::string &autoFillOffsetHex = "0");
    R84RwEcRamWriteResult write(const std::string &bankHex,
                                const std::string &offsetHex,
                                const std::string &valueHex);
    void close();

private:
    R8EcTransport &ec_;
    R84S01Mode mode_;
    bool firstFill_;
    std::uint8_t cachedBank_;
    bool pollingActive_;
};

// ============================================================================
// 6 & 7. rw_ocmb & rw_ocmb_gnr (Intel Overclocking Mailbox MSR 0x150)
// ============================================================================

enum class R84OcmbVariant {
    Client, // rw_ocmb (!GNR && !NVL && !SPR): 31 cmds, 9 domains
    Spr,    // rw_ocmb (!GNR && !NVL &&  SPR): 31 cmds, 11 domains
    GnrSp,  // rw_ocmb_gnr (GLOBAL_IS_GNR_SP):  33 cmds, 11 domains
    Nvl     // rw_ocmb_gnr (GLOBAL_IS_NVL):     39 cmds, 8 domains
};

struct R84OcmbInstanceEntry {
    unsigned die;
    unsigned core;
    std::uint16_t instanceId;

    R84OcmbInstanceEntry(unsigned d = 0u, unsigned c = 0u, std::uint16_t id = 0u)
        : die(d), core(c), instanceId(id) {}
};

struct R84RwOcmbConfig {
    R84OcmbVariant variant = R84OcmbVariant::Client;
    R84S01Mode mode = R84S01Mode::SafeHardwareWrite;
    unsigned maxBusyPolls = 1000u;
    std::uint32_t pollDelayUs = 10u;
};

struct R84RwOcmbResult {
    R84S01Status status;
    R84OcmbVariant variant = R84OcmbVariant::Client;
    bool isWrite = false;
    std::uint32_t encodedEdx = 0;
    std::uint32_t requestEax = 0;
    std::uint32_t responseEax = 0;
    std::uint32_t responseEdx = 0;
    std::uint8_t completionCode = 0;
    std::string completionName;
    std::string completionLabel; // "Completion Code 0x<hex>: <NAME>"
    std::string dataHex;
    unsigned coresTransacted = 0;
    unsigned busyPolls = 0;
    bool legacyInfiniteSpinWitnessed = false;
    bool legacyCmdUnmaskedBleedWitnessed = false;
};

// Routing predicate matching MainWindow::actionRW_OCMB (0x907ca0).
R84OcmbVariant r84SelectOcmbVariant(bool isGnrSp, bool isNvl, bool isSpr);
bool r84IsGnrOrNvlOcmb(R84OcmbVariant variant);

const std::vector<R84S01PresetEntry> &r84OcmbCommandPresets(R84OcmbVariant variant);
const std::vector<R84S01PresetEntry> &r84OcmbDomainPresets(R84OcmbVariant variant);
std::vector<std::string> r84OcmbParam2Presets(
    R84OcmbVariant variant,
    const std::vector<R84OcmbInstanceEntry> &dynamicInstances = std::vector<R84OcmbInstanceEntry>());

// Exact 22-code jump table shared by rw_ocmb (0x16872ac) & rw_ocmb_gnr (0x1687964).
const char *r84DecodeOcmbCompletionName(std::uint8_t code);
std::string r84FormatOcmbCompletion(std::uint8_t code);

// Bitfield encoder for MSR 0x150 EDX:
//   Client/SPR: 0x80000000 | (cmd & 0xFF) | ((p1 & 0xFF) << 8) | ((p2 & 0xFF) << 16)
//   GNR/NVL SafeHardwareWrite: 0x80000000 | (cmd & 0xFF) | ((p1 & 0x1F) << 8) | ((p2 & 0x1FFF) << 13)
//   GNR/NVL FaithfulElfReplay: preserves unmasked cmd bleed witness.
std::uint32_t r84EncodeOcmbEdx(R84OcmbVariant variant,
                               std::uint32_t cmd,
                               std::uint32_t param1,
                               std::uint32_t param2,
                               R84S01Mode mode = R84S01Mode::SafeHardwareWrite);

class R84RwOcmbController {
public:
    static const std::uint32_t kMsrOcMailbox = 0x150u;
    static const std::uint32_t kRunBusyBit = 0x80000000u;

    R84RwOcmbController(R8LowLevelBus &bus,
                        const std::vector<unsigned> &physicalCoreLogicalIds,
                        const R84RwOcmbConfig &config = R84RwOcmbConfig());

    const char *windowTitle() const { return "RW OCMB"; }
    const char *className() const {
        return r84IsGnrOrNvlOcmb(config_.variant) ? "rw_ocmb_gnr" : "rw_ocmb";
    }
    const R84RwOcmbConfig &config() const { return config_; }
    std::vector<std::string> coreComboItems() const;

    R84RwOcmbResult read(const std::string &cmdHex,
                         const std::string &param1Hex,
                         const std::string &param2Hex,
                         int coreComboIndex = 0);

    R84RwOcmbResult write(const std::string &cmdHex,
                          const std::string &param1Hex,
                          const std::string &param2Hex,
                          const std::string &dataHex,
                          int coreComboIndex = 0);

private:
    int transactCore(unsigned logicalCpu,
                     std::uint32_t eaxIn,
                     std::uint32_t edxIn,
                     std::uint32_t &eaxOut,
                     std::uint32_t &edxOut,
                     unsigned &pollsOut,
                     bool &legacySpinWitnessed);

    R8LowLevelBus &bus_;
    std::vector<unsigned> coreLogicalIds_;
    R84RwOcmbConfig config_;
};

// ============================================================================
// 8. rw_biosmb (Intel BIOS / PCODE Mailbox -- MSR 0x607/608, GNR-SP & SPR PCI)
// ============================================================================

enum class R84BiosMbTransport {
    Msr607_608,     // Non-GNR-SP (MSR 0x607 interface, 0x608 data)
    GnrSpPunitPcie, // GNR-SP Punit PCIe (reg 0x194 interface, 0x190 data)
    SprPcuCr1Pci    // SPR PCU CR1 PCI 8086:3259 (reg 0x90 interface, 0x8C data)
};

struct R84RwBiosMbConfig {
    R84BiosMbTransport transport = R84BiosMbTransport::Msr607_608;
    R84S01Mode mode = R84S01Mode::SafeHardwareWrite;
    bool isNvl = false;
    unsigned msrCpu = 0u;
    unsigned punitBus = 0u;
    unsigned punitDevice = 30u;
    unsigned punitFunction = 1u;
    unsigned maxGnrBusyPolls = 100u;     // Matches gnr_punit_pcie 0x64 poll cap
    unsigned maxMsrBusyPolls = 1000u;    // Bounded poll replacing blind usleep(1000)
    std::uint32_t pollDelayUs = 10u;
    std::uint32_t legacyFixedSleepUs = 1000u;
};

struct R84RwBiosMbResult {
    R84S01Status status;
    R84BiosMbTransport transport = R84BiosMbTransport::Msr607_608;
    bool isWrite = false;
    std::uint32_t encodedInterface = 0;
    std::uint32_t requestData = 0;
    std::uint32_t responseData = 0;
    std::uint32_t rawStatusWord = 0;
    std::uint8_t rawCompletionCode = 0;
    std::uint8_t displayedCompletionCode = 0;
    std::string completionName;
    std::string completionLabel; // "Completion Code 0x<hex>: <NAME>"
    std::string dataHex;
    unsigned busyPolls = 0;
    std::uint64_t elapsedDelayUs = 0;
    bool legacyBoolInversionWitnessed = false;
    bool legacyBlindSleepBusyWitnessed = false;
};

// Exact verified preset tables from rw_biosmb::rw_biosmb (0x6b2750):
//   - 34 BIOS/PCODE/VR commands
//   - 76 subcommands
//   - Client (9) / NVL (8) Param2 domain presets
const std::vector<R84S01PresetEntry> &r84BiosMbCommandPresets();
const std::vector<R84S01PresetEntry> &r84BiosMbSubcommandPresets();
const std::vector<R84S01PresetEntry> &r84BiosMbParam2Presets(bool isNvl);

// Exact 11-code jump table from rw_biosmb::parse_completion (0x1660270).
const char *r84DecodeBiosMbCompletionName(std::uint8_t code);
std::string r84FormatBiosMbCompletion(std::uint8_t code);

std::uint32_t r84EncodeBiosMbInterface(std::uint8_t cmd,
                                       std::uint8_t param1,
                                       std::uint8_t param2);

class R84RwBiosMbController {
public:
    static const std::uint32_t kMsrBiosMbInterface = 0x607u;
    static const std::uint32_t kMsrBiosMbData = 0x608u;
    static const std::uint16_t kPunitRegData = 0x190u;
    static const std::uint16_t kPunitRegInterface = 0x194u;
    static const std::uint16_t kSprPcuCr1Vendor = 0x8086u;
    static const std::uint16_t kSprPcuCr1Device = 0x3259u;
    static const std::uint16_t kSprBiosMbData = 0x8Cu;
    static const std::uint16_t kSprBiosMbInterface = 0x90u;
    static const std::uint32_t kRunBusyBit = 0x80000000u;

    static int discoverSprPcuCr1(R8LowLevelBus &bus,
                                 R8SysfsTransport *pciSysfs,
                                 unsigned &busOut,
                                 unsigned &devOut,
                                 unsigned &fnOut);

    explicit R84RwBiosMbController(R8LowLevelBus &bus,
                                   const R84RwBiosMbConfig &config = R84RwBiosMbConfig());

    const char *windowTitle() const { return "RW BIOS MB"; }
    const R84RwBiosMbConfig &config() const { return config_; }

    R84RwBiosMbResult read(const std::string &cmdHex,
                           const std::string &param1Hex,
                           const std::string &param2Hex);

    R84RwBiosMbResult write(const std::string &cmdHex,
                            const std::string &param1Hex,
                            const std::string &param2Hex,
                            const std::string &dataHex);

private:
    R84RwBiosMbResult transactPciMailbox(R84BiosMbTransport tr,
                                         std::uint16_t regData,
                                         std::uint16_t regIface,
                                         const char *label,
                                         bool isWrite,
                                         std::uint32_t iface,
                                         std::uint32_t dataIn);
    R84RwBiosMbResult transactMsr(bool isWrite,
                                  std::uint32_t iface,
                                  std::uint32_t dataIn);

    R8LowLevelBus &bus_;
    R84RwBiosMbConfig config_;
};

// ============================================================================
// 9. Modular Board Panel Registry Hook (by value, matching board_panel.cpp)
// ============================================================================

// Exact signature matching board_panel.cpp::findR8PanelAction:
//   using RegistryFn = PanelActionTable (*)();
PanelActionTable r84S01Actions();

} } // namespace octool::core
