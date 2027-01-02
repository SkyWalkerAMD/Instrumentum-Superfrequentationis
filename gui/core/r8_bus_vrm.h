// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel_registry.h"
#include "r8_hw_transport.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace octool { namespace core {

// Execution mode for R8.2b hardware transports and VRM controllers.
// SafeHardwareWrite (default) fixes every documented write_hazard and legacy_quirk.
// FaithfulElfReplay reproduces selected original ELF calculation/dispatch quirks
// for offline verification and parity tests without causing C++ UB or infinite spins.
enum class R8ExecutionMode {
    SafeHardwareWrite,
    FaithfulElfReplay
};

// ---------------------------------------------------------------------------
// 1. Safe Base+Offset MMIO Window (replaces buggy RW_MMIO::Wr_MMIO* & Write_MMIO64)
// ---------------------------------------------------------------------------
class R8SafeMmioWindow {
public:
    R8SafeMmioWindow(R8LowLevelBus &bus, std::uint64_t baseAddress,
                     std::uint64_t windowSize = 0);

    std::uint64_t baseAddress() const { return baseAddress_; }
    std::uint64_t windowSize() const { return windowSize_; }

    int read8(std::uint64_t offset, std::uint8_t &out) const;
    int read16(std::uint64_t offset, std::uint16_t &out) const;
    int read32(std::uint64_t offset, std::uint32_t &out) const;
    int read64(std::uint64_t offset, std::uint64_t &out) const;

    int write8(std::uint64_t offset, std::uint8_t value) const;
    int write16(std::uint64_t offset, std::uint16_t value) const;
    int write32(std::uint64_t offset, std::uint32_t value) const;
    int write64(std::uint64_t offset, std::uint64_t value) const;

    // Resolves MCHBAR from PCI 0:0.0 offset 0x48 (and 0x4c high dword when isNvl).
    static int resolveMchbar(R8LowLevelBus &bus, bool isNvl, std::uint64_t &outBase);

private:
    int checkBounds(std::uint64_t offset, int width) const;

    R8LowLevelBus &bus_;
    std::uint64_t baseAddress_;
    std::uint64_t windowSize_;
};

// ---------------------------------------------------------------------------
// 2. EC Port 0x66/0x62 Banked Transport & Ref-Counted Arbitration
// ---------------------------------------------------------------------------
struct R8EcPortConfig {
    std::uint16_t cmdPort = 0x66;
    std::uint16_t dataPort = 0x62;
    R8EcLimits limits{};
    unsigned maxReadReissues = 4;
    std::uint32_t obfDelayUs = 30;
    unsigned maxMailboxPolls = 52;
    std::uint32_t mailboxPollDelayUs = 100;
    unsigned maxReplayReissues = 2; // caps poll-51 reissue in FaithfulElfReplay
    R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite;
};

struct R8EcMailboxDiag {
    int error = 0;
    unsigned launches = 0;
    unsigned polls = 0;
    std::uint8_t lastStatus = 0;
    bool poll51Reissued = false;
    bool fellThroughOnTimeout = false;
};

class R8EcPortTransport : public R8EcTransport {
public:
    explicit R8EcPortTransport(R8LowLevelBus &bus,
                               const R8EcPortConfig &config = R8EcPortConfig());

    const R8EcPortConfig &config() const { return config_; }
    unsigned stopDepth() const { return stopDepth_; }
    unsigned stopWriteCount() const { return stopWriteCount_; }
    unsigned startWriteCount() const { return startWriteCount_; }
    R8Clock &clock() { return bus_.clock(); }

    // Direct 0x66/0x62 banked EC RAM access (zero infinite spin, zero heap alloc).
    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override;
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override;
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override;
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override;

    // Reference-counted EC arbitration (EC[4,0]=0 on 0->1, EC[4,0]=2 on 1->0 in Safe mode).
    int stopEc() override;
    int startEc() override;

    // Clears bit 6 of EC[0,0x40] (VRM_PARENT::stopec / vrm2825::stopec preamble).
    int clearEcVrmFlag();

    // EC-proxied I2C commands: opcode 0x31 (Rd_EC_I2C_Cmd) & 0x30 (Wr_EC_I2C_Cmd).
    int readEcI2c(std::uint8_t addr, std::uint8_t reg,
                  std::uint8_t *buf, std::size_t len) override;
    int writeEcI2c(std::uint8_t addr, std::uint8_t reg,
                   const std::uint8_t *buf, std::size_t len) override;

    // EC-proxied SMBus commands (bank 0 opcodes 0x06..0x0b & probe).
    int readEcSmbusByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out,
                        R8EcMailboxDiag *diag = nullptr);
    int writeEcSmbusByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t value,
                         R8EcMailboxDiag *diag = nullptr);
    int readEcSmbusWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t &out,
                        R8EcMailboxDiag *diag = nullptr);
    int writeEcSmbusWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t value,
                         R8EcMailboxDiag *diag = nullptr);
    int readEcSmbusBlock(std::uint8_t addr, std::uint8_t reg,
                         std::uint8_t *buf, std::size_t len,
                         R8EcMailboxDiag *diag = nullptr);
    int writeEcSmbusBlock(std::uint8_t addr, std::uint8_t reg,
                          const std::uint8_t *buf, std::size_t len,
                          R8EcMailboxDiag *diag = nullptr);
    int readEcI2cWithDiag(std::uint8_t addr, std::uint8_t reg,
                          std::uint8_t *buf, std::size_t len,
                          R8EcMailboxDiag *diag);
    int writeEcI2cWithDiag(std::uint8_t addr, std::uint8_t reg,
                           const std::uint8_t *buf, std::size_t len,
                           R8EcMailboxDiag *diag);
    R8BusProbeStatus probeEcSmbus(std::uint8_t addr, R8EcMailboxDiag *diag = nullptr);

private:
    int waitIbfClear();
    int waitObfRead(std::uint8_t &out);
    int selectBank(std::uint8_t bank);
    int pollMailbox(std::uint8_t opcode, std::uint8_t addr, std::uint8_t reg,
                    const std::uint8_t *txBuf, std::size_t txLen,
                    bool writeLenReg, R8EcMailboxDiag &diag);

    R8LowLevelBus &bus_;
    R8EcPortConfig config_;
    unsigned stopDepth_;
    unsigned stopWriteCount_;
    unsigned startWriteCount_;
};

// Adapts R8EcPortTransport (or any R8EcTransport) to R8SmbusI2cTransport.
class R8EcSmbusTransport : public R8SmbusI2cTransport {
public:
    explicit R8EcSmbusTransport(R8EcPortTransport &ec);

    R8EcPortTransport &ec() { return ec_; }

    R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *diag = nullptr) override;
    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, R8BusStatus *diag = nullptr) override;
    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, R8BusStatus *diag = nullptr) override;
    int readWord(std::uint8_t address, std::uint8_t command,
                 std::uint16_t &out, R8BusStatus *diag = nullptr) override;
    int writeWord(std::uint8_t address, std::uint8_t command,
                  std::uint16_t value, R8BusStatus *diag = nullptr) override;
    // Block/I2C ops: uses Rd_EC_I2C_Cmd (0x31) / Wr_EC_I2C_Cmd (0x30) by default.
    int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag = nullptr) override;
    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag = nullptr) override;
    // Explicit EC SMBus Block opcodes 0x0b / 0x0a (used by vrm1356::wr_svid_cmd).
    int readSmbusBlock(std::uint8_t address, std::uint8_t command,
                       std::uint8_t *out, std::size_t outLen, R8BusStatus *diag = nullptr);
    int writeSmbusBlock(std::uint8_t address, std::uint8_t command,
                        const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag = nullptr);
    int resetController() override;

private:
    static void fillDiag(R8BusStatus *diag, const R8EcMailboxDiag &ecDiag);

    R8EcPortTransport &ec_;
};

// ---------------------------------------------------------------------------
// 3. NVL_I2C_MASTER (Synopsys DW_apb_i2c, PCI 80:15.2 / 0x80aa, BAR0 0x2000029b000)
// ---------------------------------------------------------------------------
struct R8NvlI2cMasterConfig {
    static constexpr std::uint16_t DefaultPackedBdf = 0x80aa;
    static constexpr unsigned DefaultPciBus = 0x80;
    static constexpr unsigned DefaultPciDev = 0x15;
    static constexpr unsigned DefaultPciFn = 2;
    static constexpr std::uint64_t DefaultMmioBase = 0x000002000029b000ULL;
    static constexpr std::size_t MaxBlockLength = 512;

    std::uint64_t mmioBase = DefaultMmioBase;
    unsigned pciBus = DefaultPciBus;
    unsigned pciDev = DefaultPciDev;
    unsigned pciFn = DefaultPciFn;
    bool programPciBar0 = false;
    unsigned maxBusyPolls = 11;
    std::uint32_t busyPollDelayUs = 100000;
    unsigned maxDrainPolls = 256;
    unsigned maxTransferPolls = 10000;
    std::uint32_t transferPollDelayUs = 1;
    unsigned maxEnableWaitPolls = 1000;
    R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite;

    static R8NvlI2cMasterConfig fromLegacy(const NvlI2cConfig &cfg);
};

class R8NvlI2cMaster : public R8SmbusI2cTransport {
public:
    explicit R8NvlI2cMaster(R8LowLevelBus &bus,
                            const R8NvlI2cMasterConfig &config = R8NvlI2cMasterConfig());
    R8NvlI2cMaster(R8LowLevelBus &bus, const NvlI2cConfig &legacyConfig);

    const R8NvlI2cMasterConfig &config() const { return config_; }
    std::uint64_t mmioBase() const { return mmio_.baseAddress(); }

    // Optional PCI BAR0/PMCSR/Command setup + DW_apb_i2c config_i2c().
    int initialize();
    int programPciDevice();
    int configI2c();
    int setAddress(std::uint16_t addr8);
    int isBusy(bool &busyOut);
    int isTransmitEmpty(bool &emptyOut);
    int isReceiveNotEmpty(bool &notEmptyOut);
    int checkSuccess(bool &okOut, std::uint32_t *abrtSourceOut = nullptr);
    int clearStatus();
    int resetController() override;

    int txRx(std::uint8_t addr8, const std::uint8_t *tx, std::size_t txLen,
             std::uint8_t *rx, std::size_t rxLen, R8BusStatus *diag = nullptr);

    R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *diag = nullptr) override;
    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, R8BusStatus *diag = nullptr) override;
    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, R8BusStatus *diag = nullptr) override;
    int readWord(std::uint8_t address, std::uint8_t command,
                 std::uint16_t &out, R8BusStatus *diag = nullptr) override;
    int writeWord(std::uint8_t address, std::uint8_t command,
                  std::uint16_t value, R8BusStatus *diag = nullptr) override;
    int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag = nullptr) override;
    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag = nullptr) override;

private:
    int waitDisableComplete();
    int drainRxFifo(unsigned &pollsUsed);

    R8LowLevelBus &bus_;
    R8NvlI2cMasterConfig config_;
    R8SafeMmioWindow mmio_;
};

// ---------------------------------------------------------------------------
// 4. MB_SMB Transport (Intel PCH SMBus: 8086:6e23 NVL / 8086:7f23 ARL MMIO & 0xefa0 Port I/O)
// ---------------------------------------------------------------------------
enum class R8MbSmbAccessMode {
    PortIo,
    Mmio
};

struct R8MbSmbConfig {
    static constexpr std::uint16_t IntelVendorId = 0x8086;
    static constexpr std::uint16_t NvlDeviceId = 0x6e23;
    static constexpr std::uint16_t ArlDeviceId = 0x7f23;
    static constexpr std::uint16_t DefaultIoBase = 0xefa0;
    static constexpr std::size_t MaxBlockLength = 32;

    R8MbSmbAccessMode accessMode = R8MbSmbAccessMode::PortIo;
    std::uint16_t ioBase = DefaultIoBase;
    std::uint64_t mmioBase = 0;
    std::uint16_t pciDeviceId = 0;
    unsigned maxBusyPolls = 21;
    std::uint32_t busyPollDelayUs = 100;
    unsigned maxTransferPolls = 10000;
    std::uint32_t transferPollDelayUs = 10;
    unsigned maxRetries = 1;
    R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite;
};

class R8MbSmbTransport : public R8SmbusI2cTransport {
public:
    explicit R8MbSmbTransport(R8LowLevelBus &bus,
                              const R8MbSmbConfig &config = R8MbSmbConfig());

    // Discovers 8086:6e23 (NVL) or 8086:7f23 (ARL) BAR0 when isNvl/isArl is set,
    // or dynamically probes Intel class 0x0c05 PCH SMBus on PCI (default 0:1f.4)
    // preferring BAR4 I/O (e.g. W790 8086:7aa3 -> 0x0780) or 64-bit BAR0 MMIO,
    // falling back to Port I/O 0xefa0 when no matching controller is found.
    static int discover(R8LowLevelBus &bus, bool isNvl, bool isArl,
                        R8MbSmbConfig &outConfig,
                        unsigned pciBus = 0, unsigned pciDev = 0x1f, unsigned pciFn = 4);

    const R8MbSmbConfig &config() const { return config_; }

    R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *diag = nullptr) override;
    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, R8BusStatus *diag = nullptr) override;
    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, R8BusStatus *diag = nullptr) override;
    int readWord(std::uint8_t address, std::uint8_t command,
                 std::uint16_t &out, R8BusStatus *diag = nullptr) override;
    int writeWord(std::uint8_t address, std::uint8_t command,
                  std::uint16_t value, R8BusStatus *diag = nullptr) override;
    int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag = nullptr) override;
    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag = nullptr) override;
    int resetController() override;

private:
    int regRead8(std::uint8_t reg, std::uint8_t &out);
    int regWrite8(std::uint8_t reg, std::uint8_t value);
    int acquireController(R8BusStatus *diag);
    int startAndWait(std::uint8_t proto, R8BusStatus *diag);
    void cleanupController();

    R8LowLevelBus &bus_;
    R8MbSmbConfig config_;
    R8SafeMmioWindow mmio_;
};

// ---------------------------------------------------------------------------
// 4b. AMD FCH SMBus Transport (PIIX4-compatible Port I/O, RW_MMIO_AMD 0x239b60)
// ---------------------------------------------------------------------------
struct R8AmdFchSmbConfig {
    static constexpr std::uint16_t AmdVendorId = 0x1022u;
    static constexpr std::uint16_t DefaultIoBase = 0x0b00u;
    static constexpr std::uint32_t DefaultPmioBase = 0xfed80300u;
    static constexpr std::size_t MaxBlockLength = 32u;

    std::uint16_t ioBase = DefaultIoBase;
    std::uint32_t pmioBase = DefaultPmioBase;
    std::uint16_t pciDeviceId = 0u;
    unsigned maxBusyPolls = 20u;
    unsigned maxDonePolls = 20u;
    std::uint32_t pollDelayUs = 1000u;
    R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite;
};

class R8AmdFchSmbTransport : public R8SmbusI2cTransport {
public:
    explicit R8AmdFchSmbTransport(R8LowLevelBus &bus,
                                  const R8AmdFchSmbConfig &config = R8AmdFchSmbConfig());

    // Discovers AMD FCH SMBus on PCI 0:20.0 (vendor 0x1022) and resolves
    // SmbusAsfIoBase from MMIO 0xFED80300 (((val >> 8) & 0x7F) << 8), falling
    // back to 0x0B00 when unconfigured. Returns -ENODEV on non-AMD platforms.
    static int discover(R8LowLevelBus &bus, R8AmdFchSmbConfig &outConfig);

    const R8AmdFchSmbConfig &config() const { return config_; }

    int txRx(std::uint8_t address, const std::uint8_t *tx, std::size_t txLen,
             std::uint8_t *rx, std::size_t rxLen, R8BusStatus *diag = nullptr);

    R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *diag = nullptr) override;
    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, R8BusStatus *diag = nullptr) override;
    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, R8BusStatus *diag = nullptr) override;
    int readWord(std::uint8_t address, std::uint8_t command,
                 std::uint16_t &out, R8BusStatus *diag = nullptr) override;
    int writeWord(std::uint8_t address, std::uint8_t command,
                  std::uint16_t value, R8BusStatus *diag = nullptr) override;
    int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag = nullptr) override;
    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag = nullptr) override;
    int resetController() override;

private:
    int portRead8(std::uint8_t offset, std::uint8_t &out);
    int portWrite8(std::uint8_t offset, std::uint8_t value);
    int waitHostIdle(R8BusStatus *diag);
    int startAndWait(std::uint8_t proto, R8BusStatus *diag);

    R8LowLevelBus &bus_;
    R8AmdFchSmbConfig config_;
};

// ---------------------------------------------------------------------------
// 5. VRM Controllers (vrm2206, vrm2308, vrm3701, vrm2825, vrm2901, vrm1356, checkVrm & Factory)
// ---------------------------------------------------------------------------
enum class R8Vrm2308BusMode {
    Ec = 0,
    MbSmb = 1,
    MmioAmd = 2,
    NvlI2c = 3
};

// Standard PMBus LINEAR11 decoder (SafeHardwareWrite) vs original vrm3701 -u bug (FaithfulElfReplay).
double r8DecodeLinear11(std::uint16_t raw,
                        R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite);

class R8Vrm2308 : public R8VrmController {
public:
    R8Vrm2308(R8Vrm2308BusMode busMode, R8SmbusI2cTransport *bus,
              R8EcTransport *ec = nullptr, std::uint8_t addr = 0x80,
              R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite);

    R8VrmFamily family() const override { return R8VrmFamily::Vrm2308; }
    std::uint8_t address() const override { return addr_; }
    void setAddress(std::uint8_t addr) { addr_ = addr; }
    R8Vrm2308BusMode busMode() const { return busMode_; }
    R8ExecutionMode executionMode() const { return mode_; }
    double currentScale1() const { return iScale1_; }
    double currentScale2() const { return iScale2_; }

    virtual int initialize();
    int switchPagePrologue();
    int setLoopOrPage(std::uint8_t pageOrLoop) override;

    R8VrmTransferResult readByte(std::uint8_t reg);
    R8VrmTransferResult writeByte(std::uint8_t reg, std::uint8_t value);
    R8VrmTransferResult readWord(std::uint16_t reg) override;
    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override;
    R8VrmTransferResult readDword(std::uint16_t reg) override;
    R8VrmTransferResult writeDword(std::uint16_t reg, std::uint32_t value) override;
    R8VrmTransferResult disableOcp(unsigned channel) override;
    R8VrmTransferResult writeSvidCmd(std::uint8_t page, std::uint8_t cmd,
                                     std::uint32_t data) override;

    // R8 fix vs old ELF: wr_vcore2(0) writes page 4 (not page 3).
    R8VrmTransferResult disableVcore2Override();

protected:
    R8EcTransport *activeEc() const {
        return busMode_ == R8Vrm2308BusMode::Ec ? ec_ : nullptr;
    }

    R8Vrm2308BusMode busMode_;
    R8SmbusI2cTransport *bus_;
    R8EcTransport *ec_;
    std::uint8_t addr_;
    R8ExecutionMode mode_;
    double iScale1_;
    double iScale2_;
    std::int32_t vidBase_;
    std::int32_t vidStep_;
};

class R8Vrm3701 : public R8Vrm2308 {
public:
    R8Vrm3701(R8Vrm2308BusMode busMode, R8SmbusI2cTransport *bus,
              R8EcTransport *ec = nullptr, std::uint8_t addr = 0x40,
              R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite);

    R8VrmFamily family() const override { return R8VrmFamily::Vrm3701; }
    int initialize() override;

    // Rails are 1-based (1 = VCore/loop 0, 2 = GT/loop 1, 3 = VCCSA/loop 2).
    R8VrmTransferResult readVcore(unsigned rail);
    R8VrmTransferResult writeVcore(unsigned rail, int mv);
    R8VrmTransferResult readOffset(unsigned rail);
    R8VrmTransferResult writeOffset(unsigned rail, int mv);
    R8VrmTransferResult readOcp(unsigned rail);
    R8VrmTransferResult writeOcp(unsigned rail, double amps);
    R8VrmTransferResult readLoadline(unsigned rail);
    R8VrmTransferResult writeLoadline(unsigned rail, int level);

    // Telemetry (rails 1..3 -> direct page 0..2 without switch_page_prologue).
    R8VrmTransferResult getVout(unsigned rail);
    R8VrmTransferResult getIout(unsigned rail);
    R8VrmTransferResult getPout(unsigned rail);
    R8VrmTransferResult getTemp(unsigned rail);
    R8VrmTransferResult getVin(unsigned rail);
    R8VrmTransferResult getIin(unsigned rail);
    R8VrmTransferResult getPin(unsigned rail);

    // SafeHardwareWrite rejects wrong-class vrm2308::dis_ocp1 dispatch (-ENOTSUP).
    R8VrmTransferResult disableOcp(unsigned channel) override;

private:
    int mapRailToLoop(unsigned rail, bool forWriteVcore, std::uint8_t &loopOut) const;
    R8VrmTransferResult readTelemetryReg(unsigned rail, std::uint8_t reg);
};

class R8Vrm2825 : public R8VrmController {
public:
    R8Vrm2825(R8SmbusI2cTransport *bus, R8EcTransport *ec,
              std::uint8_t addr = 0x42,
              R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite,
              R8EcPortTransport *ecPortForVrmFlag = nullptr);

    R8VrmFamily family() const override { return R8VrmFamily::Vrm2825; }
    std::uint8_t address() const override { return addr_; }
    void setAddress(std::uint8_t addr) { addr_ = addr; }
    double currentScale1() const { return iScale1_; }
    double currentScale2() const { return iScale2_; }

    int initialize();
    int setLoopOrPage(std::uint8_t pageOrLoop) override;
    R8VrmTransferResult readWord(std::uint16_t reg) override;
    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override;
    R8VrmTransferResult readDword(std::uint16_t reg) override;
    R8VrmTransferResult writeDword(std::uint16_t reg, std::uint32_t value) override;
    R8VrmTransferResult disableOcp(unsigned channel) override;
    R8VrmTransferResult writeSvidCmd(std::uint8_t page, std::uint8_t cmd,
                                     std::uint32_t data) override;

    R8VrmTransferResult readVcore(unsigned rail);
    R8VrmTransferResult writeVcore(unsigned rail, int mv);
    R8VrmTransferResult readOffset(unsigned rail);
    R8VrmTransferResult writeOffset(unsigned rail, int mv);
    R8VrmTransferResult readOcp(unsigned rail);
    R8VrmTransferResult writeOcp(unsigned rail, double amps);
    R8VrmTransferResult readLoadline(unsigned rail);
    R8VrmTransferResult writeLoadline(unsigned rail, int level);
    R8VrmTransferResult readVmin();
    R8VrmTransferResult writeVmin(int mv);
    R8VrmTransferResult readVmax();
    R8VrmTransferResult writeVmax(int mv);

    R8VrmTransferResult getVout(unsigned rail);
    R8VrmTransferResult getIout(unsigned rail);
    R8VrmTransferResult getPout(unsigned rail);
    R8VrmTransferResult getTemp(unsigned rail);
    R8VrmTransferResult getVin(unsigned rail);
    R8VrmTransferResult getIin(unsigned rail);
    R8VrmTransferResult getPin(unsigned rail);

private:
    int prepareEcFlag();
    static double decodeCurrentScaleCode(unsigned code, double fallback);

    R8SmbusI2cTransport *bus_;
    R8EcTransport *ec_;
    R8EcPortTransport *ecPort_;
    std::uint8_t addr_;
    R8ExecutionMode mode_;
    double iScale1_;
    double iScale2_;
};

class R8Vrm2901 : public R8VrmController {
public:
    R8Vrm2901(R8SmbusI2cTransport *bus, R8EcTransport *ec,
              bool strixHalo = true, std::uint8_t addr = 0x48,
              R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite);

    R8VrmFamily family() const override { return R8VrmFamily::Vrm2901; }
    std::uint8_t address() const override { return addr_; }
    void setAddress(std::uint8_t addr) { addr_ = addr; }
    bool strixHalo() const { return strixHalo_; }
    int detectedStepMv() const { return detectedStepMv_; }

    int initialize();
    int setLoopOrPage(std::uint8_t pageOrLoop) override;
    R8VrmTransferResult readWord(std::uint16_t reg) override;
    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override;
    R8VrmTransferResult readDword(std::uint16_t reg) override;
    R8VrmTransferResult writeDword(std::uint16_t reg, std::uint32_t value) override;
    R8VrmTransferResult disableOcp(unsigned channel) override;
    R8VrmTransferResult writeSvidCmd(std::uint8_t page, std::uint8_t cmd,
                                     std::uint32_t data) override;

    // Rails 1..4 -> pages 0..3.
    R8VrmTransferResult readVcore(unsigned rail);
    R8VrmTransferResult writeVcore(unsigned rail, int mv);

private:
    R8SmbusI2cTransport *bus_;
    R8EcTransport *ec_;
    bool strixHalo_;
    std::uint8_t addr_;
    R8ExecutionMode mode_;
    int detectedStepMv_;
};

class R8Vrm1356Svid : public R8VrmController {
public:
    R8Vrm1356Svid(R8SmbusI2cTransport *bus, R8EcTransport *ec,
                  std::uint8_t addr = 0x40,
                  R8EcSmbusTransport *ecSmbus = nullptr);

    R8VrmFamily family() const override { return R8VrmFamily::Vrm1356; }
    std::uint8_t address() const override { return addr_; }
    void setAddress(std::uint8_t addr) { addr_ = addr; }

    int setLoopOrPage(std::uint8_t pageOrLoop) override;
    R8VrmTransferResult readWord(std::uint16_t reg) override;
    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override;
    R8VrmTransferResult readDword(std::uint16_t reg) override;
    R8VrmTransferResult writeDword(std::uint16_t reg, std::uint32_t value) override;
    R8VrmTransferResult disableOcp(unsigned channel) override;
    // Exact vrm1356::wr_svid_cmd(page, cmd, data):
    // stopec -> [0x00]=page -> 4B block [0xfd]={data&0xff, cmd&0xff, page&0xff, 0}
    // -> [0xfe]=0x20 -> [0xfe]=0x1d -> startec.
    R8VrmTransferResult writeSvidCmd(std::uint8_t page, std::uint8_t cmd,
                                     std::uint32_t data) override;

private:
    R8SmbusI2cTransport *bus_;
    R8EcTransport *ec_;
    R8EcSmbusTransport *ecSmbus_;
    std::uint8_t addr_;
};

// PMBus VRM2206 controller (TypeVrm2206 = 0x089e, vrmCode = 0x0e, default addr 0x86).
// Mirrors original ELF vrm2206 (0x3bfcb0..0x3c0f51) with safe EC arbitration.
class R8Vrm2206 : public R8VrmController {
public:
    static constexpr std::uint8_t DefaultAddress = 0x86u;
    static constexpr int DefaultVoutExponent = -9;

    R8Vrm2206(R8SmbusI2cTransport *bus, R8EcTransport *ec,
              std::uint8_t addr = DefaultAddress,
              R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite);

    R8VrmFamily family() const override { return R8VrmFamily::Vrm2206; }
    std::uint8_t address() const override { return addr_; }
    void setAddress(std::uint8_t addr) { addr_ = addr; }
    R8ExecutionMode executionMode() const { return mode_; }
    std::uint8_t currentLoop() const { return loop_; }
    int voutExponent() const { return voutExp_; }
    bool isVoutModeCalibrated() const { return voutModeCalibrated_; }

    int initialize() { return calibrateVoutMode(); }
    int calibrateVoutMode();
    int selectLoop(std::uint8_t loop);

    int setLoopOrPage(std::uint8_t pageOrLoop) override;
    R8VrmTransferResult readByte(std::uint8_t reg);
    R8VrmTransferResult writeByte(std::uint8_t reg, std::uint8_t value);
    R8VrmTransferResult readWord(std::uint16_t reg) override;
    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override;
    R8VrmTransferResult readDword(std::uint16_t reg) override;
    R8VrmTransferResult writeDword(std::uint16_t reg, std::uint32_t value) override;
    R8VrmTransferResult disableOcp(unsigned channel) override;
    R8VrmTransferResult writeSvidCmd(std::uint8_t page, std::uint8_t cmd,
                                     std::uint32_t data) override;

    // Telemetry (1-based rails 1..2 -> loops 0..1).
    R8VrmTransferResult getVout(unsigned rail = 1u);
    R8VrmTransferResult getIout(unsigned rail = 1u);
    R8VrmTransferResult getPout(unsigned rail = 1u);
    R8VrmTransferResult getTemp(unsigned rail = 1u);
    R8VrmTransferResult getVin(unsigned rail = 1u);
    R8VrmTransferResult getIin(unsigned rail = 1u);
    R8VrmTransferResult getPin(unsigned rail = 1u);

    // Rail voltage/OCP accessors matching vrm2206::rd_vcore/rd_ocp.
    R8VrmTransferResult readVcore(unsigned rail = 1u);
    R8VrmTransferResult readOcp(unsigned rail = 1u);

private:
    int ensureVoutModeCalibratedLocked();
    static double decodeVoutMv(std::uint16_t raw, int voutExp);
    static double decodeVinMv(std::uint16_t raw);

    R8SmbusI2cTransport *bus_;
    R8EcTransport *ec_;
    std::uint8_t addr_;
    R8ExecutionMode mode_;
    std::uint8_t loop_;
    int voutExp_;
    bool voutModeCalibrated_;
};

// Infineon XDPE152C4 PMBus controller (TypeVrm152c = 0x05f0, vrmCode = 0x0f, default addr 0xbe).
// Mirrors original ELF vrm152c (0x3c1db0) with safe EC arbitration and full 16-bit Linear16 VOUT.
class R8Vrm152c : public R8VrmController {
public:
    static constexpr std::uint8_t DefaultAddress = 0xbeu;
    static constexpr int DefaultVoutExponent = -9;

    R8Vrm152c(R8SmbusI2cTransport *bus, R8EcTransport *ec,
              std::uint8_t addr = DefaultAddress,
              R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite,
              R8EcSmbusTransport *ecSmbus = nullptr);

    R8VrmFamily family() const override { return R8VrmFamily::Vrm152c; }
    std::uint8_t address() const override { return addr_; }
    void setAddress(std::uint8_t addr) { addr_ = addr; }
    R8ExecutionMode executionMode() const { return mode_; }
    std::uint8_t currentLoop() const { return loop_; }
    int voutExponent() const { return voutExp_; }
    bool isVoutModeCalibrated() const { return voutModeCalibrated_; }

    int initialize() { return calibrateVoutMode(); }
    int calibrateVoutMode();
    int selectLoop(std::uint8_t loop);

    int setLoopOrPage(std::uint8_t pageOrLoop) override;
    R8VrmTransferResult readByte(std::uint8_t reg);
    R8VrmTransferResult writeByte(std::uint8_t reg, std::uint8_t value);
    R8VrmTransferResult readWord(std::uint16_t reg) override;
    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override;
    R8VrmTransferResult readDword(std::uint16_t reg) override;
    R8VrmTransferResult writeDword(std::uint16_t reg, std::uint32_t value) override;
    R8VrmTransferResult disableOcp(unsigned channel) override;
    R8VrmTransferResult writeSvidCmd(std::uint8_t page, std::uint8_t cmd,
                                     std::uint32_t data) override;

    // Telemetry (1-based rails 1..2 -> pages 0..1).
    R8VrmTransferResult getVout(unsigned rail = 1u);
    R8VrmTransferResult getIout(unsigned rail = 1u);
    R8VrmTransferResult getPout(unsigned rail = 1u);
    R8VrmTransferResult getTemp(unsigned rail = 1u);
    R8VrmTransferResult getVin(unsigned rail = 1u);
    R8VrmTransferResult getIin(unsigned rail = 1u);
    R8VrmTransferResult getPin(unsigned rail = 1u);

    // Control methods (asusvrm / W790 parity, 1-based rails 1..2 -> pages 0..1).
    R8VrmTransferResult readVcore(unsigned rail = 1u);
    R8VrmTransferResult writeVcore(unsigned rail, int mv);
    R8VrmTransferResult readOffset(unsigned rail = 1u);
    R8VrmTransferResult writeOffset(unsigned rail, int mv);
    R8VrmTransferResult readLoadline(unsigned rail = 1u);
    R8VrmTransferResult writeLoadline(unsigned rail, int level);
    R8VrmTransferResult readOcp(unsigned rail = 1u);
    R8VrmTransferResult writeOcp(unsigned rail, double amps);
    R8VrmTransferResult readVmin(unsigned rail = 1u);
    R8VrmTransferResult writeVmin(unsigned rail, int mv);
    R8VrmTransferResult readVmax(unsigned rail = 1u);
    R8VrmTransferResult writeVmax(unsigned rail, int mv);

protected:
    int ensureVoutModeCalibratedLocked();
    int readSmbusBlockHelper(std::uint8_t cmd, std::uint8_t *out, std::size_t len);
    int writeSmbusBlockHelper(std::uint8_t cmd, const std::uint8_t *data, std::size_t len);
    static double decodeLinear16Mv(std::uint16_t raw, int voutExp);

    virtual void vcoreGridForRail(unsigned rail, int &baseMv, int &stepMv) const;
    virtual const std::uint16_t *loadlineThresholdsForRail(unsigned rail) const;
    virtual const std::uint8_t *f2PatchForRail(unsigned rail) const;

    R8SmbusI2cTransport *bus_;
    R8EcTransport *ec_;
    R8EcSmbusTransport *ecSmbus_;
    std::uint8_t addr_;
    R8ExecutionMode mode_;
    std::uint8_t loop_;
    int voutExp_;
    bool voutModeCalibrated_;
};

// Infineon XDPE15284 PMBus controller (TypeVrm1528 = 0x05f8, vrmCode = 0x10, default addr 0xbc).
// Mirrors original ELF vrm1528 (0x3c2e90) with W790 FAON/EHV loadline/voltage grids & dis_ocp1.
class R8Vrm1528 final : public R8Vrm152c {
public:
    static constexpr std::uint8_t DefaultAddress1528 = 0xbcu;

    R8Vrm1528(R8SmbusI2cTransport *bus, R8EcTransport *ec,
              std::uint8_t addr = DefaultAddress1528,
              R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite,
              R8EcSmbusTransport *ecSmbus = nullptr);

    R8VrmFamily family() const override { return R8VrmFamily::Vrm1528; }
    R8VrmTransferResult disableOcp(unsigned channel) override;

protected:
    void vcoreGridForRail(unsigned rail, int &baseMv, int &stepMv) const override;
    const std::uint16_t *loadlineThresholdsForRail(unsigned rail) const override;
    const std::uint8_t *f2PatchForRail(unsigned rail) const override;
};

// checkvrm() & VRM_PARENT factory (Spec Section 5.4).
struct R8VrmProbeContext {
    bool isStrixHalo = false;
    bool isNvl = false;
    bool isGnrSp = false;
    bool isAmd = false;
    std::string motherboardProduct;
};

struct R8VrmCheckResult {
    int error = 0;
    int resumeError = 0;
    std::uint8_t vrmCode = 0;  // 0x0e=vrm2206, 0x0f=vrm152c, 0x10=vrm1528, 0x15=vrm1356, 0x16=vrm2902, 0x17=vrm3701, 0x18=vrm2825
    std::uint16_t typeId = 0;  // 0x54c, 0x5f0, 0x5f8, 0x89e, 0xb56, 0xe76 (EC vrm3701; 0xe75 is NVL-I2C), 0xb09
    std::uint16_t mfrId = 0;
    R8VrmFamily family = R8VrmFamily::Unknown;
    R8BusProbeStatus probeStatus = R8BusProbeStatus::Miss;
};

R8VrmCheckResult checkVrm(R8EcTransport &ec, R8SmbusI2cTransport &ecSmbus,
                          const R8VrmProbeContext &ctx,
                          R8EcPortTransport *ecPortForVrmFlag = nullptr);

struct R8VrmFactoryDeps {
    R8EcTransport *ec = nullptr;
    R8EcPortTransport *ecPort = nullptr;
    R8SmbusI2cTransport *ecSmbus = nullptr;
    R8EcSmbusTransport *ecSmbusConcrete = nullptr;
    R8SmbusI2cTransport *nvlI2c = nullptr;
    R8SmbusI2cTransport *mbSmb = nullptr;
    bool isStrixHalo = false;
    R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite;
};

class R8VrmFactory {
public:
    static constexpr std::uint16_t TypeVrm1356 = 0x054c;
    static constexpr std::uint16_t TypeVrm152c = 0x05f0;
    static constexpr std::uint16_t TypeVrm1528 = 0x05f8;
    static constexpr std::uint16_t TypeVrm2206 = 0x089e;
    static constexpr std::uint16_t TypeVrm2308 = 0x0904;
    static constexpr std::uint16_t TypeVrm2825 = 0x0b09;
    static constexpr std::uint16_t TypeVrm2901 = 0x0b55;
    static constexpr std::uint16_t TypeVrm2902 = 0x0b56;
    static constexpr std::uint16_t TypeVrm3701NvlI2c = 0x0e75;
    static constexpr std::uint16_t TypeVrm3701Ec = 0x0e76;

    static std::unique_ptr<R8VrmController> createByTypeId(
        std::uint16_t typeId, const R8VrmFactoryDeps &deps);
    static std::unique_ptr<R8VrmController> createByVrmCode(
        std::uint8_t vrmCode, const R8VrmFactoryDeps &deps);
};

// ---------------------------------------------------------------------------
// 6. Dynamic-Freq, SAGV Timing Guard & SA PLL Status (replaces removed get_ngu_freq)
// ---------------------------------------------------------------------------
struct R8DynamicFreqConfig {
    static constexpr std::uint64_t RegMailboxData = 0x5da0;
    static constexpr std::uint64_t RegMailboxInterface = 0x5da4;
    static constexpr std::uint64_t RegSaPllStatus = 0x5848;
    static constexpr std::uint32_t CmdGetDynamicFreq = 0x80000022u;
    static constexpr std::uint32_t CmdSetDynamicFreq = 0x80000122u;
    static constexpr std::uint32_t MsrOcMailbox = 0x150u;
    static constexpr std::uint8_t SaPllNguZeroFallback = 48u; // 0x30 (replaced old 30 / 0x1e)

    std::uint64_t mchbarBase = 0;
    unsigned cpu = 0;
    unsigned maxMailboxPolls = 200;
    std::uint32_t mailboxPollDelayUs = 1;
    unsigned maxOcMailboxPolls = 100;
    std::uint32_t ocMailboxPollDelayUs = 1;
    R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite;
};

struct R8SagvReadTrace {
    std::uint8_t initialSagvPoint = 0;
    std::uint8_t requestedSagvPoint = 0;
    std::uint8_t alternateSagvPoint = 0;
    bool sagvSwitched = false;
    bool sagvRestored = false;
    int restoreError = 0;
    unsigned mailboxPolls = 0;
    unsigned ocMailboxPolls = 0;
    std::uint32_t rawMailboxEax = 0;
};

struct R8SaPllStatus {
    std::uint64_t rawValue = 0;
    std::uint8_t rawNguRatio = 0;       // bits [63:56]
    std::uint8_t effectiveNguRatio = 0; // rawNguRatio == 0 ? 48 : rawNguRatio
    std::uint8_t midField = 0;          // ((uint32_t)rawValue) >> 24 (written to ui+0x268 if != 0)
};

class R8DynamicFreqController {
public:
    R8DynamicFreqController(R8LowLevelBus &bus, const R8DynamicFreqConfig &config);

    const R8DynamicFreqConfig &config() const { return config_; }

    int getDynamicFreq(std::uint8_t &outPoint, unsigned *pollsOut = nullptr);
    int setDynamicFreq(std::uint8_t point, unsigned *pollsOut = nullptr);

    // Clean-room NVL_MEMTWEAKIT_Timings::getval_frommem2 (0x24e6a0):
    // Temporarily switches SAGV away when (target >> 5) == current point around
    // MSR 0x150 OC mailbox read, and guarantees restore even on mailbox failure.
    int readMemTimingWithSagvGuard(std::uint8_t reg, std::uint8_t target,
                                   int shift, std::uint64_t mask,
                                   std::uint32_t &outValue,
                                   R8SagvReadTrace *trace = nullptr);

    // Clean-room nova_lake_cpu::get_sa_pll_status (0x24e860), replacing removed get_ngu_freq.
    int getSaPllStatus(R8SaPllStatus &out);

private:
    int pollMchbarMailboxDone(unsigned *pollsOut);

    R8LowLevelBus &bus_;
    R8DynamicFreqConfig config_;
    R8SafeMmioWindow mmio_;
};

// ---------------------------------------------------------------------------
// 7. Offline Board Panel Action Registry Hook (board_panel_registry.h)
// ---------------------------------------------------------------------------
const PanelActionTable &r8BusVrmActions();

} } // namespace octool::core
