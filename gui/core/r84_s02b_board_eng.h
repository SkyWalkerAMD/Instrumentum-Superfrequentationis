// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel_registry.h"
#include "r8_hw_transport.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

// Compile-time safety invariant (H01): live motherboard EC SPI flashing is
// permanently forbidden. All flashec erase/program operations are strictly
// offline/mock-only and return -EPERM against any non-mock device.
#ifdef OCTOOL_ALLOW_LIVE_EC_FLASH
#error "OCTOOL_ALLOW_LIVE_EC_FLASH is permanently forbidden in R8.4-S02b (H01 brick hazard)."
#endif

namespace octool { namespace core {

// Execution mode distinguishing safe product behavior from read-side legacy ELF
// quirk replay (for differential/audit tests against mock or capture doubles).
// FaithfulElfReplay NEVER re-enables exit(0), heap UAF, infinite spins, or live
// EC SPI flash erase/program.
enum class R84S02bMode {
    SafeHardwareWrite,
    FaithfulElfReplay
};

// Bounded polling configuration preventing H10 infinite busy loops.
struct R84S02bPollLimits {
    unsigned maxPolls = 1000u;
    std::uint32_t pollDelayUs = 10u;
};

// ============================================================================
// Extension Transport Seams (composing gui/core/r8_hw_transport.h)
// ============================================================================

// 1. EC-SMBus 7-protocol transport (used by ecsmb_window, vrm1405, vrm6926, vrm132, vrm2971)
class IR84EcSmbusTransport {
public:
    virtual ~IR84EcSmbusTransport() = default;
    virtual int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out) = 0;
    virtual int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val) = 0;
    virtual int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out) = 0;
    virtual int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val) = 0;
    virtual int readBlock(std::uint8_t addr, std::uint8_t cmd, std::uint8_t count,
                          std::vector<std::uint8_t> &out) = 0;
    virtual int writeBlock(std::uint8_t addr, std::uint8_t cmd,
                           const std::vector<std::uint8_t> &data, std::uint8_t count) = 0;
    virtual int readBlockProcess(std::uint8_t addr, std::uint8_t cmd,
                                 const std::vector<std::uint8_t> &txData, std::uint8_t count,
                                 std::vector<std::uint8_t> &rxOut) = 0;
    virtual int writeBlockProcess(std::uint8_t addr, std::uint8_t cmd,
                                  const std::vector<std::uint8_t> &txData, std::uint8_t count,
                                  std::vector<std::uint8_t> &rxOut) = 0;
    virtual int processCallRead(std::uint8_t addr, std::uint8_t cmd, std::uint16_t writeVal,
                                std::uint16_t &readOut) = 0;
    virtual int processCallWrite(std::uint8_t addr, std::uint8_t cmd, std::uint16_t writeVal,
                                 std::uint16_t &readOut) = 0;
    virtual int quickRead(std::uint8_t addr) = 0;
    virtual int quickWrite(std::uint8_t addr) = 0;
    virtual int receiveByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out) = 0;
    virtual int sendByte(std::uint8_t addr, std::uint8_t cmd) = 0;
};

// 2. PCH SMBus 8-protocol transport (MB_SMB, incl. 32-byte I2C Read & valid address scan)
class IR84PchSmbusTransport {
public:
    virtual ~IR84PchSmbusTransport() = default;
    virtual int scanValidAddresses(std::vector<std::uint8_t> &addrsOut) = 0;
    virtual int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out) = 0;
    virtual int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val) = 0;
    virtual int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out) = 0;
    virtual int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val) = 0;
    virtual int readBlock(std::uint8_t addr, std::uint8_t cmd, std::uint8_t count,
                          std::vector<std::uint8_t> &out) = 0;
    virtual int writeBlock(std::uint8_t addr, std::uint8_t cmd,
                           const std::vector<std::uint8_t> &data, std::uint8_t count) = 0;
    virtual int readBlockProcess(std::uint8_t addr, std::uint8_t cmd,
                                 const std::vector<std::uint8_t> &txData, std::uint8_t count,
                                 std::vector<std::uint8_t> &rxOut) = 0;
    virtual int writeBlockProcess(std::uint8_t addr, std::uint8_t cmd,
                                  const std::vector<std::uint8_t> &txData, std::uint8_t count,
                                  std::vector<std::uint8_t> &rxOut) = 0;
    virtual int processCallRead(std::uint8_t addr, std::uint8_t cmd, std::uint16_t writeVal,
                                std::uint16_t &readOut) = 0;
    virtual int processCallWrite(std::uint8_t addr, std::uint8_t cmd, std::uint16_t writeVal,
                                 std::uint16_t &readOut) = 0;
    virtual int quickRead(std::uint8_t addr) = 0;
    virtual int quickWrite(std::uint8_t addr) = 0;
    virtual int receiveByte(std::uint8_t addr, std::uint8_t &out) = 0;
    virtual int sendByte(std::uint8_t addr, std::uint8_t cmd) = 0;
    virtual int i2cRead(std::uint8_t addr, std::uint8_t cmd, std::uint16_t len,
                        std::vector<std::uint8_t> &out) = 0;
};

// 3. Nuvoton SuperIO (0x2E/0x2F, LDN 0x0B HWM 0x295/0x296, Bank 0..7) + SIO_SMB (CR 0x62/63)
class IR84SioTransport {
public:
    virtual ~IR84SioTransport() = default;
    virtual int readConfigReg(std::uint8_t ldn, std::uint8_t reg, std::uint8_t &out) = 0;
    virtual int writeConfigReg(std::uint8_t ldn, std::uint8_t reg, std::uint8_t val) = 0;
    virtual int readHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t &out) = 0;
    virtual int writeHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t val) = 0;
    virtual std::uint16_t smbBase() const = 0;
    virtual int readSioSmbCfg(std::uint8_t offset, std::uint8_t &out) = 0;
    virtual int writeSioSmbCfg(std::uint8_t offset, std::uint8_t val) = 0;
    virtual int readSioSmbByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) = 0;
    virtual int writeSioSmbByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) = 0;
    virtual int readSioSmbWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t &out) = 0;
    virtual int writeSioSmbWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t val) = 0;
    virtual int readSioSmbBlock4(std::uint8_t addr, std::uint8_t reg, std::uint32_t &out) = 0;
    virtual int scanSioSmbAddresses(std::vector<std::uint8_t> &addrsOut) = 0;
};

// 4. PECI over SIO Bank 0x07 (SIO_PECI)
struct R84PeciReply {
    int error = 0;
    std::uint8_t completionCode = 0; // 0x40=Pass, 0x80/81=Timeout, 0x82=Sleep, 0x90=Invalid, 0x91=FW Err
    std::uint32_t eax = 0;
    std::uint32_t edx = 0;
    std::uint8_t fcsStatus = 0;
    unsigned shotsExecuted = 0;
};

class IR84PeciTransport {
public:
    virtual ~IR84PeciTransport() = default;
    virtual int stopEcPeci() = 0;
    virtual int enableVirtualTemp() = 0;
    virtual R84PeciReply customRead(std::uint8_t addr, std::uint8_t cmd,
                                    const std::vector<std::uint8_t> &wrData,
                                    std::uint8_t rdLen) = 0;
    virtual R84PeciReply customWrite(std::uint8_t addr, std::uint8_t cmd,
                                     const std::vector<std::uint8_t> &wrData) = 0;
    // D05-02: Optional explicit wrLen / rdLen entry points (default delegates for mock compatibility).
    virtual R84PeciReply customReadWithWrLen(std::uint8_t addr, std::uint8_t cmd,
                                             const std::vector<std::uint8_t> &wrData,
                                             int explicitWrLen,
                                             std::uint8_t rdLen) {
        (void)explicitWrLen;
        return customRead(addr, cmd, wrData, rdLen);
    }
    virtual R84PeciReply customWriteWithLengths(std::uint8_t addr, std::uint8_t cmd,
                                                const std::vector<std::uint8_t> &wrData,
                                                int explicitWrLen,
                                                std::uint8_t rdLen = 1u) {
        (void)explicitWrLen;
        (void)rdLen;
        return customWrite(addr, cmd, wrData);
    }
    virtual R84PeciReply getDib(std::uint8_t addr) = 0;
    virtual int getTempC(std::uint8_t addr, int &tempC) = 0;
    virtual int readFcsStatus(std::uint8_t &fcsOut) = 0;
};

// 5. AMD SB-RMI over SIO LDN 0x0B CR 0x66/67 (SIO_SB_RMI)
struct R84SbRmiReply {
    int error = 0;
    std::uint8_t statusCode = 0; // 0x00, 0x11, 0x22, 0x40..45, 0x81
    std::string statusText;
    std::vector<std::uint8_t> payload;
    unsigned attempts = 0;
    bool legacyInvertedAlTriggered = false;
};

class IR84SbRmiTransport {
public:
    virtual ~IR84SbRmiTransport() = default;
    virtual int toggleTsiAgents(std::uint8_t mask) = 0;
    virtual int readRegByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) = 0;
    virtual int writeRegByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) = 0;
    virtual R84SbRmiReply mailboxCmd(std::uint8_t addr, std::uint8_t cmd,
                                     const std::array<std::uint8_t, 4> &dataIn,
                                     R84S02bMode mode) = 0;
    virtual R84SbRmiReply processCall(std::uint8_t addr, std::uint8_t cmd,
                                      const std::vector<std::uint8_t> &wrData) = 0;
    virtual int scanValidAddresses(std::vector<std::uint8_t> &addrsOut) = 0;
};

// 6. USB Oscilloscope (Artery AT32 VID 0x2E3C / PID 0x5740, 0.8058608 mV/LSB)
class IR84UsbOscTransport {
public:
    static constexpr std::uint16_t kUsbVid = 0x2E3Cu;
    static constexpr std::uint16_t kUsbPid = 0x5740u;
    static constexpr double kMvPerLsb = 0.8058608;
    virtual ~IR84UsbOscTransport() = default;
    virtual int probeComPort(int &portOut) = 0; // returns -ENODEV if absent (NEVER exit(0)!)
    virtual int openPort(int port) = 0;
    virtual int setSampleRate(double rate, std::uint32_t *prescalerOut = nullptr) = 0;
    virtual int readChannel1Mv(std::size_t sampleCount, std::vector<int> &samplesMv) = 0;
    virtual int closePort() = 0;
};

// 7. Legacy VRM Family Seam (vrm1405, vrm1405b, vrm6926, vrm132, vrm2971)
enum class R84LegacyVrmType { Unknown, Vrm1405, Vrm1405bPch, Vrm6926, Vrm132, Vrm2971 };

struct R84VrmTelemetry {
    double voutMv = 0.0;
    double ioutA = 0.0;
    double poutW = 0.0;
    double tempC = 0.0;
    double vinMv = 0.0;
    double iinA = 0.0;
    double pinW = 0.0;
};

class IR84LegacyVrmBackend {
public:
    virtual ~IR84LegacyVrmBackend() = default;
    virtual int checkVrmCode() const = 0;
    virtual R84LegacyVrmType detectType() const = 0;
    virtual int readStatusTable(std::vector<std::pair<std::string, std::uint32_t>> &out) = 0;
    virtual int writeStatusEntry(std::size_t index, std::uint32_t value) = 0;
    virtual int readSaTelemetry(R84VrmTelemetry &out) = 0;
    virtual int mps2971SetLoadline(int level1To8) = 0;
    virtual int mps2971SetVcoreMv(int mv1To2000) = 0;
    virtual int mps2971DisableOcp() = 0;
    virtual int mps2971DisableOtp() = 0;
};

// 8. STRICTLY MOCK/OFFLINE-ONLY Virtual 128 KB EC SPI Flash Seam (H01)
class IR84VirtualFlashDevice {
public:
    static constexpr std::size_t kEcFlashSizeBytes = 131072u; // 512 * 256 B
    static constexpr std::size_t kPageSizeBytes = 256u;
    virtual ~IR84VirtualFlashDevice() = default;
    // MUST return true ONLY for offline/in-memory mock devices.
    // Live hardware backends MUST return false and reject all erase/program ops with -EPERM.
    virtual bool isOfflineMockDevice() const = 0;
    virtual int readCurrentVersion(std::string &verOut, std::uint8_t &brdOut) = 0;
    virtual int readImage128k(std::vector<std::uint8_t> &out) = 0;
    virtual int eraseAndProgram128k(const std::vector<std::uint8_t> &image,
                                    const std::string &overrideVer,
                                    int overrideBrd /* -1 = keep */,
                                    bool setDontUpdateFlag) = 0;
};

// ============================================================================
// Concrete Low-Level Protocol Engines (R8LowLevelBus -> SIO / PECI / SB-RMI / PCH)
// ============================================================================

// Low-level Nuvoton SIO (0x2E/0x2F + HWM 0x295/0x296 + SIO_SMB 0xB00) over R8LowLevelBus.
// Fixes H07 (Wr_Smb_Word missing high byte at base+0x01) and H10 (bounded status polls).
class R84SioLowLevelTransport : public IR84SioTransport {
public:
    static constexpr std::uint16_t kSioIdxPort = 0x2Eu;
    static constexpr std::uint16_t kSioDataPort = 0x2Fu;
    static constexpr std::uint8_t kHwmLdn = 0x0Bu;
    static constexpr std::uint8_t kHwmBankReg = 0x4Eu;
    static constexpr std::uint16_t kDefaultHwmBase = 0x290u;
    static constexpr std::uint16_t kDefaultSmbBase = 0x0B00u;
    // Exact Nuvoton SIO SMBus Bank-0 register map (nct_sio 0x948915 / SIO_SMB 0x4c4e80).
    static constexpr std::uint8_t kSmbRegData0 = 0x00u;
    static constexpr std::uint8_t kSmbRegData1OrLen = 0x01u;
    static constexpr std::uint8_t kSmbRegProtocol = 0x02u;
    static constexpr std::uint8_t kSmbRegCmd = 0x03u;
    static constexpr std::uint8_t kSmbRegCtrl = 0x04u;
    static constexpr std::uint8_t kSmbRegSlaveAddr = 0x05u;
    static constexpr std::uint8_t kSmbRegErrStatus = 0x09u;
    static constexpr std::uint8_t kSmbRegBusyStatus = 0x0Eu;
    static constexpr std::uint8_t kSmbRegBankSelect = 0x0Fu;

    R84SioLowLevelTransport(R8LowLevelBus &bus,
                            R84S02bMode mode = R84S02bMode::SafeHardwareWrite,
                            R84S02bPollLimits limits = R84S02bPollLimits());

    int initialize(bool amdPciQuirkPresent = false);
    std::uint16_t hwmBase() const { return hwmBase_; }
    std::uint16_t smbBase() const override { return smbBase_; }

    int readConfigReg(std::uint8_t ldn, std::uint8_t reg, std::uint8_t &out) override;
    int writeConfigReg(std::uint8_t ldn, std::uint8_t reg, std::uint8_t val) override;
    int readHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t &out) override;
    int writeHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t val) override;
    int readSioSmbCfg(std::uint8_t offset, std::uint8_t &out) override;
    int writeSioSmbCfg(std::uint8_t offset, std::uint8_t val) override;
    int readSioSmbByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) override;
    int writeSioSmbByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) override;
    int readSioSmbWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t &out) override;
    int writeSioSmbWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t val) override;
    int readSioSmbBlock4(std::uint8_t addr, std::uint8_t reg, std::uint32_t &out) override;
    int scanSioSmbAddresses(std::vector<std::uint8_t> &addrsOut) override;

private:
    int enterEf();
    int exitEf();
    int enterSmbEf();
    int selectSmbBank(std::uint8_t bank);
    int startSmbAndWait();
    int waitSmbReady();

    R8LowLevelBus &bus_;
    R84S02bMode mode_;
    R84S02bPollLimits limits_;
    std::uint16_t hwmBase_;
    std::uint16_t smbBase_;
};

// Concrete SIO Bank 0x07 PECI transport (SIO_PECI) over IR84SioTransport + R8EcTransport.
class R84SioPeciTransport : public IR84PeciTransport {
public:
    static constexpr std::uint8_t kPeciBank = 0x07u;
    static constexpr std::uint8_t kDefaultClientAddr = 0x30u;
    static constexpr std::uint8_t kMaxWrLen = 14u;
    static constexpr std::uint8_t kMaxRdLen = 9u;
    static constexpr unsigned kMaxManualCmdPolls = 60u;
    static constexpr std::uint32_t kManualCmdPollDelayUs = 5000u;

    R84SioPeciTransport(IR84SioTransport &sio,
                        R8EcTransport *ec,
                        R8Clock &clock,
                        R84S02bPollLimits limits = R84S02bPollLimits());

    static std::uint8_t encodeHostIdByte(std::uint8_t raw);

    int stopEcPeci() override;
    int enableVirtualTemp() override;
    R84PeciReply customRead(std::uint8_t addr, std::uint8_t cmd,
                            const std::vector<std::uint8_t> &wrData,
                            std::uint8_t rdLen) override;
    R84PeciReply customWrite(std::uint8_t addr, std::uint8_t cmd,
                             const std::vector<std::uint8_t> &wrData) override;
    R84PeciReply customReadWithWrLen(std::uint8_t addr, std::uint8_t cmd,
                                     const std::vector<std::uint8_t> &wrData,
                                     int explicitWrLen,
                                     std::uint8_t rdLen) override;
    R84PeciReply customWriteWithLengths(std::uint8_t addr, std::uint8_t cmd,
                                        const std::vector<std::uint8_t> &wrData,
                                        int explicitWrLen,
                                        std::uint8_t rdLen = 1u) override;
    R84PeciReply getDib(std::uint8_t addr) override;
    int getTempC(std::uint8_t addr, int &tempC) override;
    int readFcsStatus(std::uint8_t &fcsOut) override;

private:
    int waitManualCmdComplete(std::uint8_t preCtrl);

    IR84SioTransport &sio_;
    R8EcTransport *ec_;
    R8Clock &clock_;
    R84S02bPollLimits limits_;
};

// Concrete SIO SB-RMI transport (SIO_SB_RMI) over R8LowLevelBus + IR84SioTransport.
// Fixes H08 (Wr_sb_rmi_reg inverted al check on reg 0x37) and enforces bounded 10x retries.
class R84SioSbRmiTransport : public IR84SbRmiTransport {
public:
    static constexpr unsigned kMaxProcessCallRetries = 10u;
    static constexpr unsigned kMaxMailboxPolls = 300u;

    R84SioSbRmiTransport(R8LowLevelBus &bus,
                         IR84SioTransport &sio,
                         R84S02bPollLimits limits = R84S02bPollLimits());

    int initialize();
    std::uint16_t smbBase() const { return smbBase_; }

    int toggleTsiAgents(std::uint8_t mask) override;
    int readRegByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) override;
    int writeRegByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) override;
    R84SbRmiReply mailboxCmd(std::uint8_t addr, std::uint8_t cmd,
                             const std::array<std::uint8_t, 4> &dataIn,
                             R84S02bMode mode) override;
    R84SbRmiReply processCall(std::uint8_t addr, std::uint8_t cmd,
                              const std::vector<std::uint8_t> &wrData) override;
    int scanValidAddresses(std::vector<std::uint8_t> &addrsOut) override;

private:
    int selectBank(std::uint8_t bank);
    int startAndWait();
    int waitReady();

    R8LowLevelBus &bus_;
    IR84SioTransport &sio_;
    R84S02bPollLimits limits_;
    std::uint16_t smbBase_;
};

// Bounded PCH MB_SMB I2C Read helper (fixes H10 unbounded loop with zero busy/error checks).
int r84PchSmbusI2cReadBounded(R8LowLevelBus &bus,
                              std::uint16_t ioBase,
                              std::uint8_t addr,
                              std::uint8_t cmd,
                              std::uint16_t len,
                              std::vector<std::uint8_t> &out,
                              const R84S02bPollLimits &limits = R84S02bPollLimits());

// D05-05: Full EC-SMBus Bank-0 mailbox protocol helpers (opcodes 0x02/0x03/0x04/0x05/0x0C/0x0D).
int r84EcSmbusQuickRead(R8EcTransport &ec,
                        R8Clock &clock,
                        std::uint8_t addr,
                        const R84S02bPollLimits &limits = R84S02bPollLimits());
int r84EcSmbusQuickWrite(R8EcTransport &ec,
                         R8Clock &clock,
                         std::uint8_t addr,
                         const R84S02bPollLimits &limits = R84S02bPollLimits());
int r84EcSmbusReceiveByte(R8EcTransport &ec,
                          R8Clock &clock,
                          std::uint8_t addr,
                          std::uint8_t cmd,
                          std::uint8_t &out,
                          const R84S02bPollLimits &limits = R84S02bPollLimits());
int r84EcSmbusSendByte(R8EcTransport &ec,
                       R8Clock &clock,
                       std::uint8_t addr,
                       std::uint8_t cmd,
                       const R84S02bPollLimits &limits = R84S02bPollLimits());
int r84EcSmbusProcessCall(R8EcTransport &ec,
                          R8Clock &clock,
                          std::uint8_t addr,
                          std::uint8_t cmd,
                          std::uint16_t writeVal,
                          std::uint16_t &readOut,
                          const R84S02bPollLimits &limits = R84S02bPollLimits());
int r84EcSmbusBlockProcess(R8EcTransport &ec,
                           R8Clock &clock,
                           std::uint8_t addr,
                           std::uint8_t cmd,
                           const std::vector<std::uint8_t> &txData,
                           std::uint8_t count,
                           std::vector<std::uint8_t> &rxOut,
                           const R84S02bPollLimits &limits = R84S02bPollLimits());

// D05-05: Full Intel PCH MB_SMB protocol helpers (Port I/O or MMIO).
struct R84PchSmbusBusEndpoint {
    bool useMmio = false;
    std::uint16_t ioBase = 0xEFA0u;
    std::uint64_t mmioBase = 0u;
};

int r84PchSmbusQuick(R8LowLevelBus &bus,
                     const R84PchSmbusBusEndpoint &ep,
                     std::uint8_t addr,
                     bool isRead,
                     const R84S02bPollLimits &limits = R84S02bPollLimits());
int r84PchSmbusReceiveByte(R8LowLevelBus &bus,
                           const R84PchSmbusBusEndpoint &ep,
                           std::uint8_t addr,
                           std::uint8_t &out,
                           const R84S02bPollLimits &limits = R84S02bPollLimits());
int r84PchSmbusSendByte(R8LowLevelBus &bus,
                        const R84PchSmbusBusEndpoint &ep,
                        std::uint8_t addr,
                        std::uint8_t cmd,
                        const R84S02bPollLimits &limits = R84S02bPollLimits());
int r84PchSmbusProcessCall(R8LowLevelBus &bus,
                           const R84PchSmbusBusEndpoint &ep,
                           std::uint8_t addr,
                           std::uint8_t cmd,
                           std::uint16_t writeVal,
                           std::uint16_t &readOut,
                           const R84S02bPollLimits &limits = R84S02bPollLimits());
int r84PchSmbusBlockProcess(R8LowLevelBus &bus,
                            const R84PchSmbusBusEndpoint &ep,
                            std::uint8_t addr,
                            std::uint8_t cmd,
                            const std::vector<std::uint8_t> &txData,
                            std::uint8_t count,
                            std::vector<std::uint8_t> &rxOut,
                            const R84S02bPollLimits &limits = R84S02bPollLimits());

// ============================================================================
// Group A: ecsmb_window, pchsmbus, nct_sio, peci, sbrmi2
// ============================================================================

enum class R84EcSmbusProtocol {
    Byte = 0,
    Word = 1,
    Block = 2,
    BlockProcess = 3,
    ProcessCall = 4,
    Quick = 5,
    SendRecByte = 6
};

struct R84EcSmbusTransferResult {
    int error = 0;
    std::uint16_t value = 0;
    std::vector<std::uint8_t> blockBytes;
    std::string formattedValue;
    std::string statusText;
};

// 1. ecsmb_window ("EC SMBUS")
class R84EcSmbusController {
public:
    static constexpr std::size_t kBlockSize = 32u;

    R84EcSmbusController(R8EcTransport &ec, IR84EcSmbusTransport &smbus);

    const std::array<std::uint8_t, kBlockSize> &blockBuffer() const { return blockRw_; }
    const std::vector<std::uint8_t> &validAddresses() const { return validAddresses_; }

    // Safe single-pass row overwrite (fixes H12 negative-row out_of_range & H14 toggle-clear).
    int setBlockByte(int row, std::uint8_t value);
    std::vector<std::string> formatBlockRows() const;

    R84EcSmbusTransferResult readTransfer(int port1Or2,
                                          R84EcSmbusProtocol protocol,
                                          std::uint8_t addr,
                                          std::uint8_t cmd,
                                          int blockCount /* <=0 defaults to 8 */,
                                          std::uint16_t processWriteWord,
                                          bool hexFormat);
    R84EcSmbusTransferResult writeTransfer(int port1Or2,
                                           R84EcSmbusProtocol protocol,
                                           std::uint8_t addr,
                                           std::uint8_t cmd,
                                           int blockCount,
                                           std::uint16_t value);
    // Clears previous list before scanning even 0x02..0xfe (fixes H12 append-without-clear).
    int populateValidAddresses(int port1Or2, std::vector<std::uint8_t> &out);

private:
    int selectPort(int port1Or2);

    R8EcTransport &ec_;
    IR84EcSmbusTransport &smbus_;
    std::array<std::uint8_t, kBlockSize> blockRw_;
    std::vector<std::uint8_t> validAddresses_;
};

enum class R84PchSmbusProtocol {
    Byte = 0,
    Word = 1,
    Block = 2,
    BlockProcess = 3,
    ProcessCall = 4,
    Quick = 5,
    SendRecByte = 6,
    I2cRead = 7
};

struct R84PchSmbusTransferResult {
    int error = 0;
    std::uint16_t value = 0;
    std::vector<std::uint8_t> blockBytes;
    std::string formattedValue;
    std::string statusText;
    std::vector<std::string> executedOps; // witnesses H06 fallthrough vs single-op
};

// 2. pchsmbus ("PCH SMBUS")
class R84PchSmbusController {
public:
    static constexpr std::size_t kBlockSize = 32u;

    explicit R84PchSmbusController(IR84PchSmbusTransport &pch,
                                   R84S02bMode mode = R84S02bMode::SafeHardwareWrite);

    const std::array<std::uint8_t, kBlockSize> &blockBuffer() const { return blockRw_; }
    int setBlockByte(int row, std::uint8_t value);
    std::vector<std::string> formatBlockRows() const;

    R84PchSmbusTransferResult readTransfer(R84PchSmbusProtocol protocol,
                                           std::uint8_t addr,
                                           std::uint8_t cmd,
                                           int blockCount,
                                           std::uint16_t processWriteWord,
                                           bool hexFormat);
    R84PchSmbusTransferResult writeTransfer(R84PchSmbusProtocol protocol,
                                            std::uint8_t addr,
                                            std::uint8_t cmd,
                                            int blockCount,
                                            std::uint16_t value);
    int populateValidAddresses(std::vector<std::uint8_t> &out);

private:
    IR84PchSmbusTransport &pch_;
    R84S02bMode mode_;
    std::array<std::uint8_t, kBlockSize> blockRw_;
};

// 3. nct_sio ("NCT SIO")
struct R84SioVoltageReading {
    const char *name = nullptr;
    std::uint8_t bank4Reg = 0u;
    unsigned mvPerLsb = 0u;
    std::uint8_t raw = 0u;
    int mv = 0;
    bool nvlOnly = false;
};

struct R84SioTempReading {
    const char *name = nullptr;
    std::uint8_t bank4Reg = 0u;
    int tempC = 0;
};

struct R84NctSioSnapshot {
    int error = 0;
    std::uint16_t smbBase = 0;
    std::string smbBaseHex;
    std::vector<R84SioVoltageReading> voltages; // 17 non-NVL or 22 NVL
    std::vector<R84SioTempReading> temps;       // 6 SIO temps
    bool hasEcCpuTemp = false;
    int ecCpuTempC = 0;
};

enum class R84SioSmbProtocol {
    Byte = 0,
    Word = 1,
    Block = 2
};

struct R84SioSmbCmdInfo {
    std::uint8_t offset;
    const char *name;
};

class R84NctSioController {
public:
    static constexpr std::uint8_t kExpectedVendorIdHi = 0xA3u;

    R84NctSioController(IR84SioTransport &sio,
                        R8EcTransport *ec = nullptr,
                        R84S02bMode mode = R84S02bMode::SafeHardwareWrite);

    static const std::array<R84SioSmbCmdInfo, 18> &smbCommandTable();

    int checkEntryGate(std::string *errorMsgOut = nullptr);
    R84NctSioSnapshot pollTelemetry(bool isNvl, bool isEcPresent, bool isKoop, bool isItAsus);

    int readConfig(std::uint8_t ldn, std::uint8_t reg, std::uint8_t &out);
    int writeConfig(std::uint8_t ldn, std::uint8_t reg, std::uint8_t val);
    int readHwm(std::uint8_t bank, std::uint8_t reg, std::uint8_t &out);
    int writeHwm(std::uint8_t bank, std::uint8_t reg, std::uint8_t val);
    int readSmbCfg(std::uint8_t offset, std::uint8_t &out);
    int writeSmbCfg(std::uint8_t offset, std::uint8_t val);

    int readSmb(R84SioSmbProtocol proto, std::uint8_t addr, std::uint8_t reg,
                std::uint32_t &out, std::string *errorMsgOut = nullptr);
    int writeSmb(R84SioSmbProtocol proto, std::uint8_t addr, std::uint8_t reg,
                 std::uint16_t val, std::string *errorMsgOut = nullptr);
    int populateValidSmbAddresses(std::vector<std::uint8_t> &out);

    // Explicit timer lifecycle (fixes H15 disconnect-without-stop).
    void startPolling() { pollingActive_ = true; }
    void closeAndStopPolling() { pollingActive_ = false; }
    bool isPollingActive() const { return pollingActive_; }

private:
    IR84SioTransport &sio_;
    R8EcTransport *ec_;
    R84S02bMode mode_;
    bool pollingActive_;
};

// 4. peci ("PECI Interface")
enum class R84PeciPresetGroup {
    PkgConfig = 0,
    IaMsr = 1,
    PciConfigLocal = 2,
    PciConfig = 3
};

struct R84PeciPresetParams {
    std::uint8_t wrLen = 0;
    std::uint8_t rdLen = 0;
    std::uint8_t cmd = 0;
};

struct R84PeciFcsDecoded {
    std::uint8_t raw = 0;
    bool hostFcsErr = false;
    bool clientFcsErr = false;
    bool busy = false;
    bool done = false;
    std::string summary;
};

class R84PeciController {
public:
    explicit R84PeciController(IR84PeciTransport &peci,
                               R84S02bMode mode = R84S02bMode::SafeHardwareWrite);

    static const char *decodeCompletionCode(std::uint8_t cc);
    static int completionCodeToErrno(std::uint8_t cc);
    static bool hasFcsError(std::uint8_t raw);
    static R84PeciFcsDecoded decodeFcsStatus(std::uint8_t raw);
    static R84PeciPresetParams presetParams(R84PeciPresetGroup group, bool isWrite);
    static int extractDwordField(std::uint32_t dword, unsigned startBit, unsigned endBit,
                                 std::uint32_t &outVal);

    int initialize();
    R84PeciReply getDib(std::uint8_t addr);
    int getTempC(std::uint8_t addr, int &tempC, unsigned *shotsOut = nullptr);
    R84PeciReply customRead(std::uint8_t addr, std::uint8_t cmd,
                            const std::vector<std::uint8_t> &wrData,
                            std::uint8_t rdLen,
                            int explicitWrLen = -1);
    // Fixes H05: strictly single-shot write!
    R84PeciReply customWrite(std::uint8_t addr, std::uint8_t cmd,
                             const std::vector<std::uint8_t> &wrData,
                             int explicitWrLen = -1,
                             std::uint8_t rdLen = 1u);

    int scanSupportedMsrs(std::uint8_t addr, std::uint16_t startMsr, std::uint16_t endMsr,
                          std::vector<std::uint16_t> &supportedOut,
                          const std::atomic<bool> *cancel = nullptr);
    int scanValidAddresses(std::vector<std::uint8_t> &addrsOut,
                           const std::atomic<bool> *cancel = nullptr);
    int scanValidCommands(std::uint8_t addr, std::vector<std::uint8_t> &cmdsOut,
                          const std::atomic<bool> *cancel = nullptr);

    // Explicit timer lifecycle (fixes H15 5-byte no-op closeEvent).
    void startPolling() { pollingActive_ = true; }
    void closeAndStopPolling() { pollingActive_ = false; }
    bool isPollingActive() const { return pollingActive_; }

private:
    IR84PeciTransport &peci_;
    R84S02bMode mode_;
    bool pollingActive_;
};

// 5. sbrmi2 ("SB RMI")
struct R84SbRmiProcessPreset {
    const char *name;
    std::uint8_t cmd;
    std::uint8_t wrLen;
    std::uint8_t rdLen;
    std::uint8_t op;
};

struct R84SbRmiMailboxPreset {
    const char *name;
    std::uint8_t cmd; // 0x00 for Custom; 0x31,0x32,0x34,0x35,0x36,0x37,0x38 (0x33 skipped)
};

class R84SbRmiController {
public:
    static constexpr std::uint8_t kDefaultAddr = 0x78u;

    R84SbRmiController(IR84SbRmiTransport &sbrmi,
                       R8EcTransport *ec = nullptr,
                       R84S02bMode mode = R84S02bMode::SafeHardwareWrite);

    static const char *decodeStatusCode(std::uint8_t code);
    static const std::array<R84SbRmiProcessPreset, 6> &processCallPresets();
    static const std::array<R84SbRmiMailboxPreset, 8> &mailboxPresets();

    int initialize(); // writes EC[0,0x28] = 0 if ec present
    int toggleTsiAgents(std::uint8_t mask);
    int readByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out);
    int writeByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val);
    R84SbRmiReply sendMailbox(std::uint8_t addr, std::uint8_t cmd,
                              const std::array<std::uint8_t, 4> &dataIn);
    R84SbRmiReply sendProcessCall(std::uint8_t addr, std::uint8_t cmd,
                                  const std::vector<std::uint8_t> &wrData);

    // 7 discovery scanners
    int populateValidAddresses(std::vector<std::uint8_t> &out);
    int scanReadReg(std::uint8_t addr, const std::vector<std::vector<std::uint8_t>> &probes,
                    std::vector<std::size_t> &hitsOut);
    int scanCpuid(std::uint8_t addr, const std::vector<std::vector<std::uint8_t>> &probes,
                  std::vector<std::size_t> &hitsOut);
    int scanLoadReg(std::uint8_t addr, const std::vector<std::vector<std::uint8_t>> &probes,
                    std::vector<std::size_t> &hitsOut);
    int scanWriteReg2Step(std::uint8_t addr,
                          const std::vector<std::pair<std::vector<std::uint8_t>, std::vector<std::uint8_t>>> &probes,
                          std::vector<std::size_t> &hitsOut);
    int probePcieBaseDev(std::uint8_t addr, const std::vector<std::uint8_t> &wrData, bool &matchedOut);
    int scanMailboxCommands(std::uint8_t addr, std::vector<std::uint8_t> &supportedCmdsOut,
                            std::uint8_t firstCmd = 0x00u, std::uint8_t lastCmd = 0xFFu);

private:
    IR84SbRmiTransport &sbrmi_;
    R8EcTransport *ec_;
    R84S02bMode mode_;
};

// ============================================================================
// Group B: clkgen, fivr_vtargets, bios, ezvalues
// ============================================================================

// 6. clkgen ("Clock Gen")
struct R84ClkGenState {
    int error = 0;
    bool isAdlMode = false;
    double nValue = 0.0;
    double divValue = 0.0;
    double bclkMhz = 0.0;
    std::uint8_t rawDivCode = 0;
    std::array<std::uint8_t, 8> rawAdlBytes{{0, 0, 0, 0, 0, 0, 0, 0}};
    std::string detail;
};

class R84ClkGenController {
public:
    static constexpr std::uint8_t kAdlClkI2cAddr = 0xD2u;

    R84ClkGenController(R8EcTransport &ec, bool isAdlMode);

    static int divCal(unsigned code);
    static std::uint8_t divCalBack(int div);
    static int encodeAdlDivPayload(double div, std::array<std::uint8_t, 8> &payloadOut);
    static double decodeAdlDivPayload(const std::array<std::uint8_t, 8> &payload);

    bool isAdlMode() const { return isAdlMode_; }
    R84ClkGenState readState();
    int applyN(std::uint16_t nValue, bool immediate, bool *wasNoOpOut = nullptr);
    int applyDiv(double divValue, bool immediate);

private:
    R8EcTransport &ec_;
    bool isAdlMode_;
};

// 7. fivr_vtargets ("V Targeting")
enum class R84FivrDomain : std::uint8_t {
    Sa1n2 = 0,
    Vccu1n2 = 1,
    Ht31 = 2,
    Ring = 3,
    Core = 4
};

struct R84FivrAdcSpec {
    const char *label;
    const char *rail;
    std::uint8_t hiReg;
    std::uint8_t loReg;
};

struct R84FivrSnapshot {
    int error = 0;
    std::array<double, 5> domainNormalMv{{0.0, 0.0, 0.0, 0.0, 0.0}};
    std::array<double, 5> domainResetMv{{0.0, 0.0, 0.0, 0.0, 0.0}};
    std::array<double, 13> adcMv{{0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};
};

class R84FivrVTargetsController {
public:
    static constexpr double kMvPerLsb = 3.125;

    explicit R84FivrVTargetsController(R8EcTransport &ec);

    static const std::array<const char *, 5> &domainNames();
    static const std::array<R84FivrAdcSpec, 13> &adcChannelSpecs();
    static bool isAllFloatingAdcWords(const std::array<std::uint16_t, 13> &rawWords);
    static double decodeVoltageWord(std::uint16_t rawBe16);
    static std::uint16_t encodeVoltageWord(double mv);

    R84FivrSnapshot refresh();
    int applyDomainTarget(R84FivrDomain domain, double mv, bool resetRegister);

private:
    int readAdcRawWords(std::array<std::uint16_t, 13> &rawOut);

    R8EcTransport &ec_;
};

// 8. bios ("BIOS" -- fixes H04 heap UAF)
class R84BiosCapBuilder {
public:
    void selectFilePath(const std::string &path) { selectedPath_ = path; }
    const std::string &selectedFilePath() const { return selectedPath_; }

    static int buildCapBuffer(const std::vector<std::uint8_t> &capHeader,
                              const std::vector<std::uint8_t> &biosBinary,
                              std::vector<std::uint8_t> &outCap);

    // Holds all std::string paths alive across filebuf/stream open & I/O (zero UAF).
    int convertFilesToCap(const std::string &capHeaderPath,
                          const std::string &outputCapPath,
                          std::size_t *writtenBytesOut = nullptr) const;

private:
    std::string selectedPath_;
};

// 9. ezvalues ("EZ Values" -- fixes H11 32-bit shift UB)
class R84EzValues {
public:
    static int extractBitfield(std::uint32_t dword,
                               unsigned startBit,
                               unsigned endOrWidth,
                               bool useWidth,
                               std::uint32_t &outValue);

    static int insertBitfield(std::uint32_t origDword,
                              std::uint32_t insertValue,
                              unsigned startBit,
                              unsigned endOrWidth,
                              bool useWidth,
                              std::uint32_t &outDword);
};

// ============================================================================
// Group C: rawvrm_window3, vrmread_sa, rawvrm_window4, zenithsoc, mps2971
// ============================================================================

struct R84LegacyVrmStatusSnapshot {
    int error = 0;
    R84LegacyVrmType vrmType = R84LegacyVrmType::Unknown;
    int checkVrmCode = 0;
    std::uint8_t page = 0;
    std::vector<std::pair<std::string, std::uint32_t>> entries;
    std::string detail;
};

// 10. rawvrm_window3 ("Raw SA VRM")
class R84RawVrmSaController {
public:
    explicit R84RawVrmSaController(IR84LegacyVrmBackend &vrm);

    static bool checkBoardGate(const std::string &motherboardProduct);
    static double decodeVrm6926VoutStepMv(std::uint8_t voutModeReg20);

    R84LegacyVrmStatusSnapshot refresh(const std::string &motherboardProduct, std::uint8_t page = 0);
    int writeEntry(const std::string &motherboardProduct, std::size_t index, std::uint32_t value);

private:
    IR84LegacyVrmBackend &vrm_;
};

// 11. vrmread_sa ("VRM" SA Telemetry)
class R84VrmReadSaController {
public:
    explicit R84VrmReadSaController(IR84LegacyVrmBackend &vrm);

    static R84VrmTelemetry computeVrm1405Telemetry(std::uint8_t rawV, std::uint8_t rawI,
                                                   std::uint8_t rawT, std::uint8_t rawVin,
                                                   std::uint8_t rawIin);
    static R84VrmTelemetry computeVrm6926Telemetry(std::uint16_t reg8b, std::int16_t reg8c,
                                                   std::uint16_t reg96, std::uint16_t reg8d,
                                                   std::uint16_t page0Reg88, std::uint16_t page2Reg89,
                                                   std::uint16_t reg97);
    static R84VrmTelemetry computeVrm132Telemetry(std::uint16_t reg8b, std::uint16_t reg8c,
                                                  std::uint16_t reg96, std::uint16_t reg8d,
                                                  std::uint16_t reg88, std::uint16_t reg89,
                                                  std::uint16_t reg97);

    int pollTelemetry(R84VrmTelemetry &out);
    void startPolling() { pollingActive_ = true; }
    void closeAndStopPolling() { pollingActive_ = false; }
    bool isPollingActive() const { return pollingActive_; }

private:
    IR84LegacyVrmBackend &vrm_;
    bool pollingActive_;
};

// 12. rawvrm_window4 ("Raw VRM" -- IR3520 on PCH 0x76, strictly read-only)
class R84Ir3520PchController {
public:
    static constexpr std::uint8_t kPchAddr = 0x76u;
    static constexpr std::uint8_t kIdReg = 0xFCu;
    static constexpr std::uint8_t kExpectedId = 0x49u;
    static constexpr std::size_t kStatusItemCount = 84u;

    R84Ir3520PchController(IR84PchSmbusTransport &pch,
                           R8Clock &clock,
                           IR84LegacyVrmBackend *vrm1405b = nullptr);

    int checkEntryGate(std::string *errorMsgOut = nullptr);
    R84LegacyVrmStatusSnapshot refresh();
    // Read-only enforcement (vrm1405b has zero write methods; H13 dead write button).
    int attemptWrite(std::size_t index, std::uint32_t value) const;

private:
    IR84PchSmbusTransport &pch_;
    R8Clock &clock_;
    IR84LegacyVrmBackend *vrm_;
};

// 13. zenithsoc ("Raw VRM" -- vrm1405 @ EC-SMBus 0x44, 84 items)
class R84ZenithSocVrmController {
public:
    static constexpr std::uint8_t kEcSmbusAddr = 0x44u;
    static constexpr std::size_t kStatusItemCount = 84u;

    explicit R84ZenithSocVrmController(IR84LegacyVrmBackend &vrm1405);

    R84LegacyVrmStatusSnapshot refresh();
    int writeEntry(std::size_t index, std::uint32_t value);

private:
    IR84LegacyVrmBackend &vrm_;
};

// 14. mps2971 ("MPS VRM" -- vrm2971 @ EC-SMBus 0x40, checkvrm() == 4)
class R84Mps2971Controller {
public:
    static constexpr std::uint8_t kDefaultAddr = 0x40u;
    static constexpr int kRequiredCheckVrmCode = 4;

    R84Mps2971Controller(R8EcTransport &ec,
                         IR84EcSmbusTransport &ecSmbus,
                         int checkVrmCode,
                         std::uint8_t addr = kDefaultAddr);

    // Verified .rodata (0x164cbf0) Loadline LUT for levels 1..8:
    // {0x47, 0x3c, 0x35, 0x2b, 0x20, 0x15, 0x0b, 0x00}
    static const std::array<std::uint8_t, 8> &loadlineLut();

    int checkEntryGate(std::string *errorMsgOut = nullptr) const;
    int setLoadline(int level1To8, bool clampInput = true);
    int setVcoreMv(int mv1To2000, bool clampInput = true);
    int disableOcp();
    int disableOtp();

private:
    int stopEcVrmFlag();
    int selectPage(std::uint8_t page);

    R8EcTransport &ec_;
    IR84EcSmbusTransport &ecSmbus_;
    int checkVrmCode_;
    std::uint8_t addr_;
};

// ============================================================================
// Group D: mainwindow4 (USBOSC2), filter, osc_clamp2
// ============================================================================

// 15. mainwindow4 ("USB Oscilloscope")
struct R84UsbOscStats {
    double absLowestMv = 3300.0;
    double absHighestMv = 0.0;
    std::size_t belowHitCount = 0;
    std::size_t aboveHitCount = 0;
    double minThresholdMv = 0.0;
    double maxThresholdMv = 3300.0;
    double mcuSampleRate = 1000.0;
};

struct R84OscCsvTable {
    int error = 0;
    std::string detail;
    std::size_t columnCount = 0;
    std::vector<std::vector<double>> rows;
};

class R84UsbOscController {
public:
    explicit R84UsbOscController(IR84UsbOscTransport &osc);

    // Exact 15-band prescaler table verified from USBOSC2::set_sample_rate (0x80b410).
    static std::uint32_t prescalerForSampleRate(double rate);
    static std::array<std::uint8_t, 7> buildPrescalerPacket(double rate);
    static double rawAdc12ToMv(std::uint16_t raw12);

    static R84OscCsvTable parseCsvDoubles(const std::string &csvText);
    static int validatePlaybackCsv(const R84OscCsvTable &table, std::string *detailOut = nullptr);
    static int validateCompareCsv(const R84OscCsvTable &a, const R84OscCsvTable &b,
                                  std::string *detailOut = nullptr);

    // Returns -ENODEV ("Device not found!") if absent; NEVER calls exit(0) (fixes H03).
    int probeAndOpen(int *portOut = nullptr, std::string *errorMsgOut = nullptr);
    int setSampleRate(double rate, std::uint32_t *prescalerOut = nullptr);
    int acquireChannel1(std::size_t count, std::vector<int> &samplesMvOut);
    int close();

    void clearStats();
    void setThresholds(double minMv, double maxMv);
    void ingestSamples(const std::vector<int> &samplesMv);
    const R84UsbOscStats &stats() const { return stats_; }

private:
    IR84UsbOscTransport &osc_;
    R84UsbOscStats stats_;
    bool opened_;
};

// 16. filter (uninitialized stub widget spawned by mainwindow4::filter_but_changed)
class R84OscFilterStub {
public:
    struct ApplyNotice {
        std::string title;
        std::string message;
    };

    bool setupUiCalled() const { return false; }
    ApplyNotice onApplyClicked() const;
};

// 17. osc_clamp2 ("OSC-Clamp")
struct R84OscClampParams {
    double coldTempMarginC = 3.0;
    double highVoltMarginMv = 20.0;
    double hotTempMarginC = 3.0;
    double lowVoltMarginMv = 20.0;
    int duration = 1;
};

struct R84OscClampCurve {
    int error = 0;
    std::string detail;
    double highVMv = 0.0;
    double lowVMv = 0.0;
    double lowTC = 0.0;
    double highTC = 0.0;

    double ceilHighVmaxMv = 0.0;
    double ceilLowVmaxMv = 0.0;
    double ceilColdTC = 0.0;
    double ceilHotTC = 0.0;

    double floorHighVminMv = 0.0;
    double floorLowVminMv = 0.0;
    double floorColdTC = 0.0;
    double floorHotTC = 0.0;

    std::array<double, 116> ceilingCurveMv{}; // 0..115 C
    std::array<double, 116> floorCurveMv{};   // 0..115 C
};

struct R84OscClampEcWrite {
    std::uint8_t bank = 0u;
    std::uint8_t offset = 0u;
    std::uint8_t value = 0u;
};

class R84OscClampController {
public:
    static constexpr std::uint8_t kEcBank = 1u;
    static constexpr std::uint8_t kIntelBaseOffset = 0x80u;
    static constexpr std::uint8_t kAmdBaseOffset = 0x92u;
    static constexpr double kEcMvPerLsb = 6.25;

    static bool checkBoardGate(const std::string &motherboardProduct);
    static bool isSupportedAmdSmuPciId(std::uint16_t vendor, std::uint16_t device);
    static int scaledDuration(int baseDuration, bool useOsc, bool isAmd);
    static std::uint16_t encodeEcVoltageBe16(double mv);

    static R84OscClampCurve computeVtClampCurve(const std::vector<double> &lightVoltagesMv,
                                                const std::vector<double> &lightTempsC,
                                                const std::vector<double> &heavyVoltagesMv,
                                                const std::vector<double> &heavyTempsC,
                                                const R84OscClampParams &params,
                                                bool usingAdcFallback,
                                                bool isAmd,
                                                R84S02bMode mode = R84S02bMode::SafeHardwareWrite);

    // Programs all 14 EC Bank-1 registers (7 ceiling + 7 floor) at 0x80..0x86 (Intel) or 0x92..0x98 (AMD).
    static int applyDynamicVClamp(R8EcTransport &ec,
                                  const R84OscClampCurve &curve,
                                  bool isAmd,
                                  std::vector<R84OscClampEcWrite> *traceOut = nullptr);
};

// ============================================================================
// Group E: flashec (CRITICAL H01 HARD-BLOCK) & slipstream_ec (H02 OFFLINE-ONLY)
// ============================================================================

// 18. flashec ("Flash EC" -- STRICTLY MOCK/OFFLINE-ONLY)
struct R84FlashEcPatchResult {
    int error = 0;
    std::string detectedVersion;
    std::size_t markerOffset = 0;
    bool usedFastOffset = false;
    std::size_t pagesProgrammed = 0;
    bool readbackVerified = false;
    std::string detail;
};

class R84FlashEcEngine {
public:
    static constexpr std::size_t kImageSizeBytes = IR84VirtualFlashDevice::kEcFlashSizeBytes;
    static constexpr std::size_t kFastMarkerOffsetA = 0xE587u;
    static constexpr std::size_t kFastMarkerOffsetB = 0xF436u;
    static constexpr std::size_t kBrdTypeOffsetA = 0x200Fu;
    static constexpr std::size_t kBrdTypeOffsetB = 0xEC02u;
    static constexpr std::size_t kDontUpdateOffset = 0xEC1Fu;
    static constexpr std::uint8_t kDontUpdateMarker = 0x4Du;

    static constexpr bool isLiveHardwareFlashAllowed() { return false; }

    static int findTargetVersion(const std::vector<std::uint8_t> &image,
                                 std::string &versionOut,
                                 std::size_t *markerOffsetOut = nullptr,
                                 bool *usedFastOffsetOut = nullptr);

    static int patchImageCopy(const std::vector<std::uint8_t> &imageIn,
                              const std::string &overrideVer,
                              int overrideBrd /* -1 = keep */,
                              bool setDontUpdateFlag,
                              std::vector<std::uint8_t> &imageOut,
                              R84FlashEcPatchResult *diagOut = nullptr);

    // Hard-blocked on live hardware: returns -EPERM with 0 writes whenever
    // !device.isOfflineMockDevice()!
    static int saveFromDevice(IR84VirtualFlashDevice &device,
                              std::vector<std::uint8_t> &out128k,
                              std::string *detailOut = nullptr);
    static R84FlashEcPatchResult flashToDevice(IR84VirtualFlashDevice &device,
                                               const std::vector<std::uint8_t> &imageIn,
                                               const std::string &overrideVer,
                                               int overrideBrd /* -1 = keep */,
                                               bool setDontUpdateFlag);
};

// 19. slipstream_ec ("Slip Stream EC" -- OFFLINE/MOCK-ONLY ROM PATCHER)
enum class R84SlipstreamSignature {
    None = 0,
    CortexMSigA = 1,
    CortexMSigB = 2,
    FallbackPrimary = 3,
    FallbackSecondary = 4
};

struct R84SlipstreamResult {
    int error = 0;
    std::size_t ecOffset = 0;
    R84SlipstreamSignature signature = R84SlipstreamSignature::None;
    std::string ecVersion;
    std::uint8_t brdType = 0;
    std::string sha256Hex;
    std::string detail;
};

class R84SlipstreamEcEngine {
public:
    static constexpr std::size_t kStrideBytes = 0x800u;
    static constexpr std::size_t kEcRegionBytes = 0x20000u;
    static constexpr std::size_t kFallbackOffsetPrimary = 0x1060000u;
    static constexpr std::size_t kFallbackOffsetSecondary = 0x1800000u;
    static constexpr std::size_t kVersionScanBegin = 0x200Fu;
    static constexpr std::size_t kVersionScanEnd = 0x2018u;
    static constexpr std::size_t kBrdTypeOffset = 0xEC02u;

    static const std::array<std::uint8_t, 10> &signatureA();
    static const std::array<std::uint8_t, 10> &signatureB();

    static int locateEcRegion(const std::vector<std::uint8_t> &biosImage,
                              std::size_t &ecOffsetOut,
                              R84SlipstreamSignature &sigOut);

    // Bounded extraction (fixes H02 unbounded strlen & missing bounds checks).
    static int readBiosEcMetadata(const std::vector<std::uint8_t> &biosImage,
                                  std::size_t ecOffset,
                                  std::string &versionOut,
                                  std::uint8_t &brdTypeOut);

    static int extractEc128k(const std::vector<std::uint8_t> &biosImage,
                             std::size_t ecOffset,
                             std::vector<std::uint8_t> &ecOut);

    static R84SlipstreamResult slipstreamEc(const std::vector<std::uint8_t> &biosIn,
                                            const std::vector<std::uint8_t> &ecIn,
                                            const std::string &overrideVer,
                                            int overrideBrd /* -1 = keep */,
                                            std::vector<std::uint8_t> &biosOut);

    static std::string computeSha256Hex(const std::uint8_t *data, std::size_t len);
};

// ============================================================================
// Inline MainWindow::on_actionGet_AC_LL_triggered (Action #20)
// ============================================================================

// Exact rd_ec_ll_cometi(checkvrm()) with CSWTCH.1093..1096 tables (mOhm).
double r84ReadEcLlCometi(int checkVrmCode, std::uint8_t ecBank0RegF1, int vrmRdLlCode);

class IR84GetAcLlPlatform {
public:
    virtual ~IR84GetAcLlPlatform() = default;
    virtual bool isAmdCpu() const = 0;
    virtual unsigned logicalCpuCount() const = 0;
    virtual int checkVrmCode() const = 0;
    virtual int readVrmLoadlineCode(int &llCodeOut) = 0;
    virtual int readMsr1AD(std::array<std::uint8_t, 8> &origOut) = 0;
    virtual int writeMsr1AD(const std::array<std::uint8_t, 8> &ratios) = 0;
    virtual int isVrmManualMode(bool &manualOut) = 0;
    virtual int readVrmVcoreMv(int &mvOut) = 0;
    virtual int writeVrmVcoreMv(int mv) = 0;
    virtual int setVrmOffsetMode() = 0;
    virtual int readVrmCurrentA(double &ampsOut) = 0;
    virtual int readSioVcoreRawMv(int &rawMvOut) = 0;
    // Executes the 800-pulse designated_load transient burst concurrently with
    // USBOSC2::get_ll_vmin and getvnc(sio_v, vrm_i).
    virtual int runTransientBurst(unsigned workerThreads,
                                  unsigned pulseCount,
                                  std::vector<int> &oscVminsMvOut,
                                  std::vector<int> &sioVcoresRawMvOut,
                                  std::vector<double> &vrmCurrentsAOut) = 0;
};

struct R84GetAcLlResult {
    int error = 0;
    int restoreError = 0;
    bool isManualMode = false;
    double ecLoadlineMohm = 0.0;
    double idleVAvgMv = 0.0;
    double idleIAvgA = 0.0;
    int targetVMv = 0;
    int minOscMv = 0;
    int minSioRawMv = 0;
    double maxCurrentA = 0.0;
    double dcLl = 0.0;
    double acLl = 0.0;
    unsigned workerThreads = 0;
    unsigned pulseCount = 0;
    bool msrRestored = false;
    bool vrmOffsetRestored = false;
    std::string message;
};

class R84GetAcLlEngine {
public:
    static constexpr unsigned kIdleSampleCount = 50u;
    static constexpr std::uint32_t kIdleSampleSpacingUs = 1000u;
    static constexpr unsigned kDefaultPulseCount = 800u;

    static R84GetAcLlResult run(IR84UsbOscTransport &osc,
                                R8EcTransport &ec,
                                IR84GetAcLlPlatform &platform,
                                R8Clock &clock,
                                const std::atomic<bool> *cancel = nullptr,
                                unsigned pulseCount = kDefaultPulseCount);
};

// ============================================================================
// Modular Board Panel Registry Export (matches board_panel.cpp::findR8PanelAction)
// ============================================================================

PanelActionTable r84S02bActions();

} } // namespace octool::core
