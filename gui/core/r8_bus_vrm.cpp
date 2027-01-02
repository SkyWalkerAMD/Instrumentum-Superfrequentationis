// SPDX-License-Identifier: GPL-2.0-only
#include "r8_bus_vrm.h"

#include "board_panel.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <sstream>

namespace octool { namespace core {

// C++11 out-of-line definitions for ODR-used static constexpr constants.
constexpr std::uint16_t R8NvlI2cMasterConfig::DefaultPackedBdf;
constexpr unsigned R8NvlI2cMasterConfig::DefaultPciBus;
constexpr unsigned R8NvlI2cMasterConfig::DefaultPciDev;
constexpr unsigned R8NvlI2cMasterConfig::DefaultPciFn;
constexpr std::uint64_t R8NvlI2cMasterConfig::DefaultMmioBase;
constexpr std::size_t R8NvlI2cMasterConfig::MaxBlockLength;

constexpr std::uint16_t R8MbSmbConfig::IntelVendorId;
constexpr std::uint16_t R8MbSmbConfig::NvlDeviceId;
constexpr std::uint16_t R8MbSmbConfig::ArlDeviceId;
constexpr std::uint16_t R8MbSmbConfig::DefaultIoBase;
constexpr std::size_t R8MbSmbConfig::MaxBlockLength;

constexpr std::uint16_t R8AmdFchSmbConfig::AmdVendorId;
constexpr std::uint16_t R8AmdFchSmbConfig::DefaultIoBase;
constexpr std::uint32_t R8AmdFchSmbConfig::DefaultPmioBase;
constexpr std::size_t R8AmdFchSmbConfig::MaxBlockLength;

constexpr std::uint8_t R8Vrm2206::DefaultAddress;
constexpr int R8Vrm2206::DefaultVoutExponent;

constexpr std::uint16_t R8VrmFactory::TypeVrm1356;
constexpr std::uint16_t R8VrmFactory::TypeVrm2206;
constexpr std::uint16_t R8VrmFactory::TypeVrm2308;
constexpr std::uint16_t R8VrmFactory::TypeVrm2825;
constexpr std::uint16_t R8VrmFactory::TypeVrm2901;
constexpr std::uint16_t R8VrmFactory::TypeVrm2902;
constexpr std::uint16_t R8VrmFactory::TypeVrm3701NvlI2c;
constexpr std::uint16_t R8VrmFactory::TypeVrm3701Ec;

constexpr std::uint64_t R8DynamicFreqConfig::RegMailboxData;
constexpr std::uint64_t R8DynamicFreqConfig::RegMailboxInterface;
constexpr std::uint64_t R8DynamicFreqConfig::RegSaPllStatus;
constexpr std::uint32_t R8DynamicFreqConfig::CmdGetDynamicFreq;
constexpr std::uint32_t R8DynamicFreqConfig::CmdSetDynamicFreq;
constexpr std::uint32_t R8DynamicFreqConfig::MsrOcMailbox;
constexpr std::uint8_t R8DynamicFreqConfig::SaPllNguZeroFallback;

namespace {

// EC ACPI command bytes & bank-0 mailbox layout (Spec Section 5.1-5.2).
const std::uint8_t kEcCmdRead = 0x80;
const std::uint8_t kEcCmdWrite = 0x81;
const std::uint8_t kEcRegBankSelect = 0xff;
const std::uint8_t kEcStsObf = 0x01;
const std::uint8_t kEcStsIbf = 0x02;

const std::uint8_t kEcMbCmd = 0x00;
const std::uint8_t kEcMbSts = 0x01;
const std::uint8_t kEcMbAddr = 0x02;
const std::uint8_t kEcMbReg = 0x03;
const std::uint8_t kEcMbData0 = 0x04;
const std::uint8_t kEcMbLen = 0x24;
const std::uint8_t kEcMbBus = 0x28;
const std::uint8_t kEcRegVrmFlag = 0x40;
const std::size_t kEcMbMaxPayload = 32;

const std::uint8_t kEcOpWrSmbByte = 0x06;
const std::uint8_t kEcOpRdSmbByte = 0x07;
const std::uint8_t kEcOpWrSmbWord = 0x08;
const std::uint8_t kEcOpRdSmbWord = 0x09;
const std::uint8_t kEcOpWrSmbBlock = 0x0a;
const std::uint8_t kEcOpRdSmbBlock = 0x0b;
const std::uint8_t kEcOpWrI2c = 0x30;
const std::uint8_t kEcOpRdI2c = 0x31;

// Synopsys DW_apb_i2c registers (Spec Section 3.2).
const std::uint64_t kDwIcCon = 0x00;
const std::uint64_t kDwIcTar = 0x04;
const std::uint64_t kDwIcDataCmd = 0x10;
const std::uint64_t kDwIcRawIntrStat = 0x34;
const std::uint64_t kDwIcRxTl = 0x38;
const std::uint64_t kDwIcTxTl = 0x3c;
const std::uint64_t kDwIcEnable = 0x6c;
const std::uint64_t kDwIcStatus = 0x70;
const std::uint64_t kDwIcTxAbrtSource = 0x80;
const std::uint64_t kDwIcEnableStatus = 0x9c;

const std::uint32_t kDwCmdRead = 0x100u;
const std::uint32_t kDwCmdStop = 0x200u;
const std::uint32_t kDwCmdRestart = 0x400u;
const std::uint32_t kDwIntrTxEmpty = 0x10u;
const std::uint32_t kDwIntrTxAbrt = 0x40u;
const std::uint32_t kDwStsActivity = 0x01u;
const std::uint32_t kDwStsRfne = 0x08u;
const std::uint32_t kDwStsMstActivity = 0x20u;
const std::uint32_t kDwAbrtNoAckMask = 0x0007u; // 7B_ADDR, 10ADDR1, 10ADDR2 NOACK

// Intel PCH SMBus register offsets (Spec Section 4.1-4.3).
const std::uint8_t kSmbRegHstSts = 0x00;
const std::uint8_t kSmbRegHstCnt = 0x02;
const std::uint8_t kSmbRegHstCmd = 0x03;
const std::uint8_t kSmbRegXmitSlva = 0x04;
const std::uint8_t kSmbRegHstD0 = 0x05;
const std::uint8_t kSmbRegHstD1 = 0x06;
const std::uint8_t kSmbRegHostBlockDb = 0x07;
const std::uint8_t kSmbRegAuxS = 0x0c;
const std::uint8_t kSmbRegAuxC = 0x0d;

const std::uint8_t kSmbStsBusy = 0x01;
const std::uint8_t kSmbStsIntr = 0x02;
const std::uint8_t kSmbStsDevErr = 0x04;
const std::uint8_t kSmbStsBusErr = 0x08;
const std::uint8_t kSmbStsFailed = 0x10;
const std::uint8_t kSmbStsInUse = 0x40;
const std::uint8_t kSmbStsByteDone = 0x80;
const std::uint8_t kSmbStsErrMask = static_cast<std::uint8_t>(kSmbStsDevErr | kSmbStsBusErr | kSmbStsFailed);
const std::uint8_t kSmbStsWaitMask = static_cast<std::uint8_t>(kSmbStsIntr | kSmbStsErrMask | kSmbStsByteDone);

const std::uint8_t kSmbCntStart = 0x40;
const std::uint8_t kSmbProtoByteData = 0x08;
const std::uint8_t kSmbProtoWordData = 0x0c;
const std::uint8_t kSmbProtoBlock = 0x14;
const std::uint8_t kSmbAuxCE32bAac = 0x03;

inline int clampInt(int value, int lo, int hi) {
    if (value < lo) return lo;
    if (value > hi) return hi;
    return value;
}

inline int finalizeTransferError(R8VrmTransferResult &res) {
    if (res.error == 0 && res.resumeError != 0) res.error = res.resumeError;
    return res.error;
}

std::string hexU64(std::uint64_t value, int minDigits) {
    static const char digits[] = "0123456789abcdef";
    std::string body;
    do {
        body.push_back(digits[value & 0xfu]);
        value >>= 4;
    } while (value != 0 || static_cast<int>(body.size()) < minDigits);
    std::reverse(body.begin(), body.end());
    return "0x" + body;
}

const char *probeStatusText(R8BusProbeStatus st) {
    switch (st) {
    case R8BusProbeStatus::Hit: return "hit";
    case R8BusProbeStatus::Miss: return "miss";
    case R8BusProbeStatus::BusError: return "bus_error";
    }
    return "bus_error";
}

const char *vrmFamilyText(R8VrmFamily f) {
    switch (f) {
    case R8VrmFamily::Vrm1356: return "vrm1356";
    case R8VrmFamily::Vrm1528: return "vrm1528";
    case R8VrmFamily::Vrm152c: return "vrm152c";
    case R8VrmFamily::Vrm1928: return "vrm1928";
    case R8VrmFamily::Vrm1929: return "vrm1929";
    case R8VrmFamily::Vrm192c: return "vrm192c";
    case R8VrmFamily::Vrm2206: return "vrm2206";
    case R8VrmFamily::Vrm2308: return "vrm2308";
    case R8VrmFamily::Vrm2825: return "vrm2825";
    case R8VrmFamily::Vrm2901: return "vrm2901";
    case R8VrmFamily::Vrm3701: return "vrm3701";
    case R8VrmFamily::Unknown: return "unknown";
    }
    return "unknown";
}

} // namespace

// ===========================================================================
// 1. R8SafeMmioWindow
// ===========================================================================

R8SafeMmioWindow::R8SafeMmioWindow(R8LowLevelBus &bus, std::uint64_t baseAddress,
                                   std::uint64_t windowSize)
    : bus_(bus), baseAddress_(baseAddress), windowSize_(windowSize) {}

int R8SafeMmioWindow::checkBounds(std::uint64_t offset, int width) const {
    if (width != 1 && width != 2 && width != 4 && width != 8) return -EINVAL;
    const std::uint64_t uwidth = static_cast<std::uint64_t>(width);
    if (offset > std::numeric_limits<std::uint64_t>::max() - uwidth) return -EINVAL;
    if (windowSize_ != 0 && offset + uwidth > windowSize_) return -EINVAL;
    if (baseAddress_ > std::numeric_limits<std::uint64_t>::max() - offset) return -EINVAL;
    if (baseAddress_ + offset > std::numeric_limits<std::uint64_t>::max() - (uwidth - 1u)) return -EINVAL;
    return bus_.checkpoint();
}

int R8SafeMmioWindow::read8(std::uint64_t offset, std::uint8_t &out) const {
    out = 0;
    const int chk = checkBounds(offset, 1);
    if (chk != 0) return chk;
    std::uint64_t v = 0;
    const int rc = r8MmioRead(bus_, baseAddress_, offset, 1, v);
    if (rc == 0) out = static_cast<std::uint8_t>(v & 0xffu);
    return rc;
}

int R8SafeMmioWindow::read16(std::uint64_t offset, std::uint16_t &out) const {
    out = 0;
    const int chk = checkBounds(offset, 2);
    if (chk != 0) return chk;
    std::uint64_t v = 0;
    const int rc = r8MmioRead(bus_, baseAddress_, offset, 2, v);
    if (rc == 0) out = static_cast<std::uint16_t>(v & 0xffffu);
    return rc;
}

int R8SafeMmioWindow::read32(std::uint64_t offset, std::uint32_t &out) const {
    out = 0;
    const int chk = checkBounds(offset, 4);
    if (chk != 0) return chk;
    std::uint64_t v = 0;
    const int rc = r8MmioRead(bus_, baseAddress_, offset, 4, v);
    if (rc == 0) out = static_cast<std::uint32_t>(v & 0xffffffffu);
    return rc;
}

int R8SafeMmioWindow::read64(std::uint64_t offset, std::uint64_t &out) const {
    out = 0;
    const int chk = checkBounds(offset, 8);
    if (chk != 0) return chk;
    return r8MmioRead(bus_, baseAddress_, offset, 8, out);
}

int R8SafeMmioWindow::write8(std::uint64_t offset, std::uint8_t value) const {
    const int chk = checkBounds(offset, 1);
    if (chk != 0) return chk;
    return r8MmioWrite(bus_, baseAddress_, offset, 1, static_cast<std::uint64_t>(value));
}

int R8SafeMmioWindow::write16(std::uint64_t offset, std::uint16_t value) const {
    const int chk = checkBounds(offset, 2);
    if (chk != 0) return chk;
    return r8MmioWrite(bus_, baseAddress_, offset, 2, static_cast<std::uint64_t>(value));
}

int R8SafeMmioWindow::write32(std::uint64_t offset, std::uint32_t value) const {
    const int chk = checkBounds(offset, 4);
    if (chk != 0) return chk;
    return r8MmioWrite(bus_, baseAddress_, offset, 4, static_cast<std::uint64_t>(value));
}

int R8SafeMmioWindow::write64(std::uint64_t offset, std::uint64_t value) const {
    const int chk = checkBounds(offset, 8);
    if (chk != 0) return chk;
    return r8MmioWrite(bus_, baseAddress_, offset, 8, value);
}

int R8SafeMmioWindow::resolveMchbar(R8LowLevelBus &bus, bool isNvl, std::uint64_t &outBase) {
    outBase = 0;
    const int chk = bus.checkpoint();
    if (chk != 0) return chk;
    std::uint32_t lo = 0;
    int rc = bus.pciRead(0, 0, 0, 0x48, 4, lo);
    if (rc != 0) return rc;
    if (lo == 0 || lo == 0xffffffffu) return -ENODEV;
    std::uint64_t base = static_cast<std::uint64_t>(lo & ~1u);
    if (isNvl) {
        std::uint32_t hi = 0;
        rc = bus.pciRead(0, 0, 0, 0x4c, 4, hi);
        if (rc != 0) return rc;
        if (hi == 0xffffffffu) return -ENODEV;
        base |= (static_cast<std::uint64_t>(hi) << 32);
    }
    if (base == 0) return -ENODEV;
    outBase = base;
    return 0;
}

// ===========================================================================
// 2. R8EcPortTransport & R8EcSmbusTransport
// ===========================================================================

R8EcPortTransport::R8EcPortTransport(R8LowLevelBus &bus, const R8EcPortConfig &config)
    : bus_(bus), config_(config), stopDepth_(0), stopWriteCount_(0), startWriteCount_(0) {}

int R8EcPortTransport::waitIbfClear() {
    if (config_.limits.maxStatusPolls == 0) return -EINVAL;
    for (unsigned i = 0; i < config_.limits.maxStatusPolls; ++i) {
        const int chk = bus_.checkpoint();
        if (chk != 0) return chk;
        std::uint32_t st = 0;
        const int rc = bus_.ioRead(config_.cmdPort, 1, st);
        if (rc != 0) return rc;
        if ((st & kEcStsIbf) == 0u) return 0;
        if (i + 1u < config_.limits.maxStatusPolls) {
            const int drc = bus_.clock().delayUs(config_.limits.pollDelayUs);
            if (drc != 0) return drc;
        }
    }
    return -ETIMEDOUT;
}

int R8EcPortTransport::waitObfRead(std::uint8_t &out) {
    out = 0;
    if (config_.limits.maxObfRetries == 0) return -EINVAL;
    for (unsigned i = 0; i < config_.limits.maxObfRetries; ++i) {
        const int chk = bus_.checkpoint();
        if (chk != 0) return chk;
        std::uint32_t st = 0;
        int rc = bus_.ioRead(config_.cmdPort, 1, st);
        if (rc != 0) return rc;
        if ((st & kEcStsObf) != 0u) {
            std::uint32_t val = 0;
            rc = bus_.ioRead(config_.dataPort, 1, val);
            if (rc != 0) return rc;
            out = static_cast<std::uint8_t>(val & 0xffu);
            return 0;
        }
        const int drc = bus_.clock().delayUs(config_.obfDelayUs);
        if (drc != 0) return drc;
    }
    return -ETIMEDOUT;
}

int R8EcPortTransport::selectBank(std::uint8_t bank) {
    int rc = waitIbfClear();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(config_.cmdPort, 1, kEcCmdWrite);
    if (rc != 0) return rc;
    rc = waitIbfClear();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(config_.dataPort, 1, kEcRegBankSelect);
    if (rc != 0) return rc;
    rc = waitIbfClear();
    if (rc != 0) return rc;
    return bus_.ioWrite(config_.dataPort, 1, bank);
}

int R8EcPortTransport::readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) {
    out = 0;
    if (config_.maxReadReissues == 0) return -EINVAL;
    int rc = selectBank(bank);
    if (rc != 0) return rc;

    for (unsigned attempt = 0; attempt < config_.maxReadReissues; ++attempt) {
        rc = waitIbfClear();
        if (rc != 0) return rc;
        rc = bus_.ioWrite(config_.cmdPort, 1, kEcCmdRead);
        if (rc != 0) return rc;
        rc = waitIbfClear();
        if (rc != 0) return rc;
        rc = bus_.ioWrite(config_.dataPort, 1, offset);
        if (rc != 0) return rc;
        rc = waitIbfClear();
        if (rc != 0) return rc;
        rc = waitObfRead(out);
        if (rc == 0) return 0;
        if (rc != -ETIMEDOUT) return rc;
    }
    return -ETIMEDOUT;
}

int R8EcPortTransport::writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) {
    int rc = selectBank(bank);
    if (rc != 0) return rc;
    rc = waitIbfClear();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(config_.cmdPort, 1, kEcCmdWrite);
    if (rc != 0) return rc;
    rc = waitIbfClear();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(config_.dataPort, 1, offset);
    if (rc != 0) return rc;
    rc = waitIbfClear();
    if (rc != 0) return rc;
    return bus_.ioWrite(config_.dataPort, 1, value);
}

int R8EcPortTransport::readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) {
    out = 0;
    if (offset == 0xffu) return -EINVAL;
    std::uint8_t lo = 0, hi = 0;
    int rc = readEcRamByte(bank, offset, lo);
    if (rc != 0) return rc;
    rc = readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), hi);
    if (rc != 0) return rc;
    out = static_cast<std::uint16_t>(lo) | static_cast<std::uint16_t>(static_cast<std::uint16_t>(hi) << 8);
    return 0;
}

int R8EcPortTransport::writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) {
    if (offset == 0xffu) return -EINVAL;
    int rc = writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xffu));
    if (rc != 0) return rc;
    return writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u),
                          static_cast<std::uint8_t>((value >> 8) & 0xffu));
}

int R8EcPortTransport::stopEc() {
    if (config_.mode == R8ExecutionMode::FaithfulElfReplay) {
        const int rc = writeEcRamByte(4, 0x00, 0x00);
        if (rc == 0) {
            ++stopWriteCount_;
            ++stopDepth_;
        }
        return rc;
    }
    if (stopDepth_ == 0u) {
        const int rc = writeEcRamByte(4, 0x00, 0x00);
        if (rc != 0) return rc;
        ++stopWriteCount_;
    }
    ++stopDepth_;
    return 0;
}

int R8EcPortTransport::startEc() {
    if (config_.mode == R8ExecutionMode::FaithfulElfReplay) {
        const int rc = writeEcRamByte(4, 0x00, 0x02);
        if (rc == 0) {
            ++startWriteCount_;
            if (stopDepth_ > 0u) --stopDepth_;
        }
        return rc;
    }
    if (stopDepth_ == 0u) return -EPROTO;
    if (stopDepth_ > 1u) {
        --stopDepth_;
        return 0;
    }
    stopDepth_ = 0u;
    const int rc = writeEcRamByte(4, 0x00, 0x02);
    if (rc == 0) ++startWriteCount_;
    return rc;
}

int R8EcPortTransport::clearEcVrmFlag() {
    std::uint8_t v = 0;
    const int rc = readEcRamByte(0, kEcRegVrmFlag, v);
    if (rc != 0) return rc;
    return writeEcRamByte(0, kEcRegVrmFlag, static_cast<std::uint8_t>(v & 0xbfu));
}

int R8EcPortTransport::pollMailbox(std::uint8_t opcode, std::uint8_t addr, std::uint8_t reg,
                                   const std::uint8_t *txBuf, std::size_t txLen,
                                   bool writeLenReg, R8EcMailboxDiag &diag) {
    diag = R8EcMailboxDiag{};
    if (config_.maxMailboxPolls == 0) {
        diag.error = -EINVAL;
        return -EINVAL;
    }
    if (txLen > kEcMbMaxPayload) {
        diag.error = -EINVAL;
        return -EINVAL;
    }

    const unsigned maxLaunches =
        (config_.mode == R8ExecutionMode::FaithfulElfReplay)
            ? (1u + config_.maxReplayReissues)
            : 1u;

    for (unsigned launch = 0; launch < maxLaunches; ++launch) {
        int rc = writeEcRamByte(0, kEcMbAddr, addr);
        if (rc != 0) { diag.error = rc; return rc; }
        rc = writeEcRamByte(0, kEcMbReg, reg);
        if (rc != 0) { diag.error = rc; return rc; }
        if (writeLenReg) {
            rc = writeEcRamByte(0, kEcMbLen, static_cast<std::uint8_t>(txLen));
            if (rc != 0) { diag.error = rc; return rc; }
        }
        if (txBuf != nullptr) {
            for (std::size_t i = 0; i < txLen; ++i) {
                rc = writeEcRamByte(0, static_cast<std::uint8_t>(kEcMbData0 + i), txBuf[i]);
                if (rc != 0) { diag.error = rc; return rc; }
            }
        }
        rc = writeEcRamByte(0, kEcMbCmd, opcode);
        if (rc != 0) { diag.error = rc; return rc; }
        ++diag.launches;

        bool reissue = false;
        for (unsigned poll = 0; poll < config_.maxMailboxPolls; ++poll) {
            std::uint8_t st = 0;
            rc = readEcRamByte(0, kEcMbSts, st);
            if (rc != 0) { diag.error = rc; return rc; }
            ++diag.polls;
            diag.lastStatus = st;
            if ((st & 0x80u) != 0u) {
                if (config_.mode == R8ExecutionMode::FaithfulElfReplay && poll == 50u) {
                    diag.poll51Reissued = true;
                    reissue = true;
                    break;
                }
                if (config_.mode == R8ExecutionMode::SafeHardwareWrite && (st & 0x1fu) != 0u) {
                    diag.error = -EIO;
                    return -EIO;
                }
                return 0;
            }
            if (poll + 1u < config_.maxMailboxPolls) {
                const int drc = bus_.clock().delayUs(config_.mailboxPollDelayUs);
                if (drc != 0) { diag.error = drc; return drc; }
            }
        }
        if (reissue) continue;
        if (config_.mode == R8ExecutionMode::FaithfulElfReplay) {
            diag.fellThroughOnTimeout = true;
            return 0;
        }
        diag.error = -ETIMEDOUT;
        return -ETIMEDOUT;
    }

    diag.error = -ETIMEDOUT;
    return -ETIMEDOUT;
}

int R8EcPortTransport::readEcSmbusByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out,
                                       R8EcMailboxDiag *diagOut) {
    out = 0;
    R8EcMailboxDiag diag;
    int rc = pollMailbox(kEcOpRdSmbByte, addr, reg, nullptr, 0, false, diag);
    if (rc == 0) {
        rc = readEcRamByte(0, kEcMbData0, out);
        if (rc != 0) {
            out = 0;
            diag.error = rc;
        }
    }
    if (diagOut) *diagOut = diag;
    return rc;
}

int R8EcPortTransport::writeEcSmbusByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t value,
                                        R8EcMailboxDiag *diagOut) {
    R8EcMailboxDiag diag;
    const int rc = pollMailbox(kEcOpWrSmbByte, addr, reg, &value, 1, false, diag);
    if (diagOut) *diagOut = diag;
    return rc;
}

int R8EcPortTransport::readEcSmbusWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t &out,
                                       R8EcMailboxDiag *diagOut) {
    out = 0;
    R8EcMailboxDiag diag;
    int rc = pollMailbox(kEcOpRdSmbWord, addr, reg, nullptr, 0, false, diag);
    if (rc == 0) {
        rc = readEcRamWord(0, kEcMbData0, out);
        if (rc != 0) {
            out = 0;
            diag.error = rc;
        }
    }
    if (diagOut) *diagOut = diag;
    return rc;
}

int R8EcPortTransport::writeEcSmbusWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t value,
                                        R8EcMailboxDiag *diagOut) {
    R8EcMailboxDiag diag;
    const std::uint8_t buf[2] = {
        static_cast<std::uint8_t>(value & 0xffu),
        static_cast<std::uint8_t>((value >> 8) & 0xffu)
    };
    const int rc = pollMailbox(kEcOpWrSmbWord, addr, reg, buf, 2, false, diag);
    if (diagOut) *diagOut = diag;
    return rc;
}

int R8EcPortTransport::readEcSmbusBlock(std::uint8_t addr, std::uint8_t reg,
                                        std::uint8_t *buf, std::size_t len,
                                        R8EcMailboxDiag *diagOut) {
    if (buf != nullptr && len > 0) std::memset(buf, 0, len);
    R8EcMailboxDiag diag;
    if (buf == nullptr || len == 0 || len > kEcMbMaxPayload) {
        diag.error = -EINVAL;
        if (diagOut) *diagOut = diag;
        return -EINVAL;
    }
    int rc = pollMailbox(kEcOpRdSmbBlock, addr, reg, nullptr, len, true, diag);
    if (rc == 0) {
        rc = writeEcRamByte(0, kEcMbLen, static_cast<std::uint8_t>(len));
        if (rc == 0) {
            for (std::size_t i = 0; i < len; ++i) {
                rc = readEcRamByte(0, static_cast<std::uint8_t>(kEcMbData0 + i), buf[i]);
                if (rc != 0) break;
            }
        }
        if (rc != 0) {
            std::memset(buf, 0, len);
            diag.error = rc;
        }
    }
    if (diagOut) *diagOut = diag;
    return rc;
}

int R8EcPortTransport::writeEcSmbusBlock(std::uint8_t addr, std::uint8_t reg,
                                         const std::uint8_t *buf, std::size_t len,
                                         R8EcMailboxDiag *diagOut) {
    R8EcMailboxDiag diag;
    if (buf == nullptr || len == 0 || len > kEcMbMaxPayload) {
        diag.error = -EINVAL;
        if (diagOut) *diagOut = diag;
        return -EINVAL;
    }
    const int rc = pollMailbox(kEcOpWrSmbBlock, addr, reg, buf, len, true, diag);
    if (diagOut) *diagOut = diag;
    return rc;
}

int R8EcPortTransport::readEcI2cWithDiag(std::uint8_t addr, std::uint8_t reg,
                                         std::uint8_t *buf, std::size_t len,
                                         R8EcMailboxDiag *diagOut) {
    if (buf != nullptr && len > 0) std::memset(buf, 0, len);
    R8EcMailboxDiag diag;
    if (buf == nullptr || len == 0 || len > kEcMbMaxPayload) {
        diag.error = -EINVAL;
        if (diagOut) *diagOut = diag;
        return -EINVAL;
    }
    int rc = pollMailbox(kEcOpRdI2c, addr, reg, nullptr, len, true, diag);
    if (rc == 0) {
        rc = writeEcRamByte(0, kEcMbLen, static_cast<std::uint8_t>(len));
        if (rc == 0) {
            for (std::size_t i = 0; i < len; ++i) {
                rc = readEcRamByte(0, static_cast<std::uint8_t>(kEcMbData0 + i), buf[i]);
                if (rc != 0) break;
            }
        }
        if (rc != 0) {
            std::memset(buf, 0, len);
            diag.error = rc;
        }
    }
    // Rd_EC_I2C_Cmd (0x3b0550) clears EC[0,0x24] = 0 on exit.
    const int clrRc = writeEcRamByte(0, kEcMbLen, 0x00);
    if (rc == 0 && clrRc != 0) {
        std::memset(buf, 0, len);
        rc = clrRc;
        diag.error = clrRc;
    }
    if (diagOut) *diagOut = diag;
    return rc;
}

int R8EcPortTransport::writeEcI2cWithDiag(std::uint8_t addr, std::uint8_t reg,
                                          const std::uint8_t *buf, std::size_t len,
                                          R8EcMailboxDiag *diagOut) {
    R8EcMailboxDiag diag;
    if (buf == nullptr || len == 0 || len > kEcMbMaxPayload) {
        diag.error = -EINVAL;
        if (diagOut) *diagOut = diag;
        return -EINVAL;
    }
    int rc = pollMailbox(kEcOpWrI2c, addr, reg, buf, len, true, diag);
    // Wr_EC_I2C_Cmd (0x3aebf0) clears EC[0,0x24] = 0 on exit.
    const int clrRc = writeEcRamByte(0, kEcMbLen, 0x00);
    if (rc == 0 && clrRc != 0) {
        rc = clrRc;
        diag.error = clrRc;
    }
    if (diagOut) *diagOut = diag;
    return rc;
}

int R8EcPortTransport::readEcI2c(std::uint8_t addr, std::uint8_t reg,
                                 std::uint8_t *buf, std::size_t len) {
    return readEcI2cWithDiag(addr, reg, buf, len, nullptr);
}

int R8EcPortTransport::writeEcI2c(std::uint8_t addr, std::uint8_t reg,
                                  const std::uint8_t *buf, std::size_t len) {
    return writeEcI2cWithDiag(addr, reg, buf, len, nullptr);
}

R8BusProbeStatus R8EcPortTransport::probeEcSmbus(std::uint8_t addr, R8EcMailboxDiag *diagOut) {
    R8EcMailboxDiag diag;
    int rc = writeEcRamByte(0, kEcMbBus, 0x00);
    if (rc != 0) { diag.error = rc; if (diagOut) *diagOut = diag; return R8BusProbeStatus::BusError; }

    if (config_.mode == R8ExecutionMode::FaithfulElfReplay) {
        // Reproduces is_device_ecsmb (0x3aea90) immediate status read without bit-7 wait.
        rc = writeEcRamByte(0, kEcMbAddr, addr);
        if (rc == 0) rc = writeEcRamByte(0, kEcMbReg, 0x00);
        if (rc == 0) rc = writeEcRamByte(0, kEcMbCmd, kEcOpRdSmbByte);
        diag.launches = 1;
        std::uint8_t st = 0;
        if (rc == 0) rc = readEcRamByte(0, kEcMbSts, st);
        if (rc != 0) { diag.error = rc; if (diagOut) *diagOut = diag; return R8BusProbeStatus::BusError; }
        diag.polls = 1;
        diag.lastStatus = st;
        if (diagOut) *diagOut = diag;
        return (st & 0x1fu) == 0u ? R8BusProbeStatus::Hit : R8BusProbeStatus::Miss;
    }

    rc = writeEcRamByte(0, kEcMbAddr, addr);
    if (rc == 0) rc = writeEcRamByte(0, kEcMbReg, 0x00);
    if (rc == 0) rc = writeEcRamByte(0, kEcMbCmd, kEcOpRdSmbByte);
    if (rc != 0) { diag.error = rc; if (diagOut) *diagOut = diag; return R8BusProbeStatus::BusError; }
    diag.launches = 1;

    for (unsigned poll = 0; poll < config_.maxMailboxPolls; ++poll) {
        std::uint8_t st = 0;
        rc = readEcRamByte(0, kEcMbSts, st);
        if (rc != 0) { diag.error = rc; if (diagOut) *diagOut = diag; return R8BusProbeStatus::BusError; }
        ++diag.polls;
        diag.lastStatus = st;
        if ((st & 0x80u) != 0u) {
            if (diagOut) *diagOut = diag;
            return (st & 0x1fu) == 0u ? R8BusProbeStatus::Hit : R8BusProbeStatus::Miss;
        }
        if (poll + 1u < config_.maxMailboxPolls) {
            const int drc = bus_.clock().delayUs(config_.mailboxPollDelayUs);
            if (drc != 0) { diag.error = drc; if (diagOut) *diagOut = diag; return R8BusProbeStatus::BusError; }
        }
    }
    diag.error = -ETIMEDOUT;
    if (diagOut) *diagOut = diag;
    return R8BusProbeStatus::BusError;
}

// --- R8EcSmbusTransport ---

R8EcSmbusTransport::R8EcSmbusTransport(R8EcPortTransport &ec) : ec_(ec) {}

void R8EcSmbusTransport::fillDiag(R8BusStatus *diag, const R8EcMailboxDiag &ecDiag) {
    if (!diag) return;
    diag->error = ecDiag.error;
    diag->polls = ecDiag.polls;
    diag->rawStatus = ecDiag.lastStatus;
}

R8BusProbeStatus R8EcSmbusTransport::probeAddress(std::uint8_t address, R8BusStatus *diag) {
    R8EcMailboxDiag ecDiag;
    const R8BusProbeStatus st = ec_.probeEcSmbus(address, &ecDiag);
    fillDiag(diag, ecDiag);
    return st;
}

int R8EcSmbusTransport::readByte(std::uint8_t address, std::uint8_t command,
                                 std::uint8_t &out, R8BusStatus *diag) {
    R8EcMailboxDiag ecDiag;
    const int rc = ec_.readEcSmbusByte(address, command, out, &ecDiag);
    fillDiag(diag, ecDiag);
    return rc;
}

int R8EcSmbusTransport::writeByte(std::uint8_t address, std::uint8_t command,
                                  std::uint8_t value, R8BusStatus *diag) {
    R8EcMailboxDiag ecDiag;
    const int rc = ec_.writeEcSmbusByte(address, command, value, &ecDiag);
    fillDiag(diag, ecDiag);
    return rc;
}

int R8EcSmbusTransport::readWord(std::uint8_t address, std::uint8_t command,
                                 std::uint16_t &out, R8BusStatus *diag) {
    R8EcMailboxDiag ecDiag;
    const int rc = ec_.readEcSmbusWord(address, command, out, &ecDiag);
    fillDiag(diag, ecDiag);
    return rc;
}

int R8EcSmbusTransport::writeWord(std::uint8_t address, std::uint8_t command,
                                  std::uint16_t value, R8BusStatus *diag) {
    R8EcMailboxDiag ecDiag;
    const int rc = ec_.writeEcSmbusWord(address, command, value, &ecDiag);
    fillDiag(diag, ecDiag);
    return rc;
}

int R8EcSmbusTransport::readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) {
    if (out != nullptr && outLen > 0) std::memset(out, 0, outLen);
    if (cmd == nullptr || cmdLen != 1) {
        if (diag) diag->error = -EINVAL;
        return -EINVAL;
    }
    R8EcMailboxDiag ecDiag;
    const int rc = ec_.readEcI2cWithDiag(address, cmd[0], out, outLen, &ecDiag);
    fillDiag(diag, ecDiag);
    return rc;
}

int R8EcSmbusTransport::writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) {
    if (cmd == nullptr || cmdLen != 1) {
        if (diag) diag->error = -EINVAL;
        return -EINVAL;
    }
    R8EcMailboxDiag ecDiag;
    const int rc = ec_.writeEcI2cWithDiag(address, cmd[0], data, dataLen, &ecDiag);
    fillDiag(diag, ecDiag);
    return rc;
}

int R8EcSmbusTransport::readSmbusBlock(std::uint8_t address, std::uint8_t command,
                                       std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) {
    R8EcMailboxDiag ecDiag;
    const int rc = ec_.readEcSmbusBlock(address, command, out, outLen, &ecDiag);
    fillDiag(diag, ecDiag);
    return rc;
}

int R8EcSmbusTransport::writeSmbusBlock(std::uint8_t address, std::uint8_t command,
                                        const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) {
    R8EcMailboxDiag ecDiag;
    const int rc = ec_.writeEcSmbusBlock(address, command, data, dataLen, &ecDiag);
    fillDiag(diag, ecDiag);
    return rc;
}

int R8EcSmbusTransport::resetController() {
    int rc = ec_.writeEcRamByte(0, kEcMbLen, 0x00);
    if (rc != 0) return rc;
    return ec_.writeEcRamByte(0, kEcMbBus, 0x00);
}

// ===========================================================================
// 3. R8NvlI2cMaster (Synopsys DW_apb_i2c)
// ===========================================================================

R8NvlI2cMasterConfig R8NvlI2cMasterConfig::fromLegacy(const NvlI2cConfig &cfg) {
    R8NvlI2cMasterConfig out;
    if (cfg.mmioBase != 0) out.mmioBase = cfg.mmioBase;
    if (cfg.maxBusyPolls != 0) out.maxBusyPolls = cfg.maxBusyPolls;
    out.busyPollDelayUs = cfg.pollDelayUs;
    return out;
}

R8NvlI2cMaster::R8NvlI2cMaster(R8LowLevelBus &bus, const R8NvlI2cMasterConfig &config)
    : bus_(bus), config_(config), mmio_(bus, config.mmioBase, 0x1000) {}

R8NvlI2cMaster::R8NvlI2cMaster(R8LowLevelBus &bus, const NvlI2cConfig &legacyConfig)
    : R8NvlI2cMaster(bus, R8NvlI2cMasterConfig::fromLegacy(legacyConfig)) {}

int R8NvlI2cMaster::programPciDevice() {
    const int chk = bus_.checkpoint();
    if (chk != 0) return chk;

    std::uint32_t origBar0 = 0;
    int rc = bus_.pciRead(config_.pciBus, config_.pciDev, config_.pciFn, 0x10, 4, origBar0);
    if (rc != 0) return rc;
    if (origBar0 == 0xffffffffu) return -ENODEV;

    const std::uint32_t newBar0Lo =
        (origBar0 & 0x0fu) | static_cast<std::uint32_t>(config_.mmioBase & 0xfffff000ULL);
    const std::uint32_t newBar0Hi = static_cast<std::uint32_t>(config_.mmioBase >> 32);

    rc = bus_.pciWrite(config_.pciBus, config_.pciDev, config_.pciFn, 0x10, 4, newBar0Lo);
    if (rc != 0) return rc;
    rc = bus_.pciWrite(config_.pciBus, config_.pciDev, config_.pciFn, 0x14, 4, newBar0Hi);
    if (rc != 0) return rc;
    // PMCSR (0x84): D0 (00b) + No_Soft_Reset (bit 3 = 0x08).
    rc = bus_.pciWrite(config_.pciBus, config_.pciDev, config_.pciFn, 0x84, 4, 0x00000008u);
    if (rc != 0) return rc;

    if (config_.mode == R8ExecutionMode::FaithfulElfReplay) {
        // Reproduces original PCI 0x04 bug (writes orig_bar0 then orig_bar0|2).
        rc = bus_.pciWrite(config_.pciBus, config_.pciDev, config_.pciFn, 0x04, 4, origBar0);
        if (rc != 0) return rc;
        return bus_.pciWrite(config_.pciBus, config_.pciDev, config_.pciFn, 0x04, 4, origBar0 | 0x2u);
    }

    // SafeHardwareWrite: preserve PCI Command register bits and set Memory Space Enable (bit 1).
    std::uint32_t cmdReg = 0;
    rc = bus_.pciRead(config_.pciBus, config_.pciDev, config_.pciFn, 0x04, 4, cmdReg);
    if (rc != 0) return rc;
    const std::uint32_t updatedCmd = (cmdReg & 0x0000ffffu) | 0x00000002u;
    return bus_.pciWrite(config_.pciBus, config_.pciDev, config_.pciFn, 0x04, 4, updatedCmd);
}

int R8NvlI2cMaster::waitDisableComplete() {
    if (config_.maxEnableWaitPolls == 0) return -EINVAL;
    for (unsigned i = 0; i < config_.maxEnableWaitPolls; ++i) {
        std::uint32_t enSt = 0;
        const int rc = mmio_.read32(kDwIcEnableStatus, enSt);
        if (rc != 0) return rc;
        if ((enSt & 0x01u) == 0u) return 0;
        if (i + 1u < config_.maxEnableWaitPolls) {
            const int drc = bus_.clock().delayUs(config_.transferPollDelayUs);
            if (drc != 0) return drc;
        }
    }
    return -ETIMEDOUT;
}

int R8NvlI2cMaster::configI2c() {
    std::uint32_t en = 0;
    int rc = 0;
    if (config_.mode == R8ExecutionMode::SafeHardwareWrite) {
        rc = mmio_.read32(kDwIcEnable, en);
        if (rc != 0) return rc;
        if ((en & 0x01u) != 0u) {
            rc = mmio_.write32(kDwIcEnable, en & ~0x01u);
            if (rc != 0) return rc;
            rc = waitDisableComplete();
            if (rc != 0) return rc;
        }
    }

    std::uint32_t con = 0;
    rc = mmio_.read32(kDwIcCon, con);
    if (rc != 0) return rc;
    // MASTER_MODE(0)=1, SPEED[2:1]=10b (Fast 400kHz), IC_RESTART_EN(5)=1.
    rc = mmio_.write32(kDwIcCon, (con & ~0x27u) | 0x25u);
    if (rc != 0) return rc;

    std::uint32_t tar = 0;
    rc = mmio_.read32(kDwIcTar, tar);
    if (rc != 0) return rc;
    // Clear bit 12 (IC_10BITADDR_MASTER -> 7-bit addressing).
    rc = mmio_.write32(kDwIcTar, tar & ~0x1000u);
    if (rc != 0) return rc;

    rc = mmio_.read32(kDwIcEnable, en);
    if (rc != 0) return rc;
    // Clear TX_CMD_BLOCK(2), set ENABLE(0)=1.
    return mmio_.write32(kDwIcEnable, (en & ~0x05u) | 0x01u);
}

int R8NvlI2cMaster::initialize() {
    if (config_.programPciBar0) {
        const int rc = programPciDevice();
        if (rc != 0) return rc;
    }
    return configI2c();
}

int R8NvlI2cMaster::setAddress(std::uint16_t addr8) {
    std::uint32_t tar = 0;
    const int rc = mmio_.read32(kDwIcTar, tar);
    if (rc != 0) return rc;
    const std::uint32_t addr7 = static_cast<std::uint32_t>((addr8 >> 1) & 0x3ffu);
    return mmio_.write32(kDwIcTar, (tar & ~0x3ffu) | addr7);
}

int R8NvlI2cMaster::isBusy(bool &busyOut) {
    busyOut = false;
    std::uint32_t st = 0;
    const int rc = mmio_.read32(kDwIcStatus, st);
    if (rc != 0) return rc;
    if (config_.mode == R8ExecutionMode::FaithfulElfReplay) {
        // Original quirk (0x251d00): returns false when MST_ACTIVITY(0x20) is set!
        busyOut = (st & (kDwStsActivity | kDwStsMstActivity)) == kDwStsActivity;
    } else {
        busyOut = (st & (kDwStsActivity | kDwStsMstActivity)) != 0u;
    }
    return 0;
}

int R8NvlI2cMaster::isTransmitEmpty(bool &emptyOut) {
    emptyOut = false;
    std::uint32_t rawIntr = 0;
    const int rc = mmio_.read32(kDwIcRawIntrStat, rawIntr);
    if (rc != 0) return rc;
    emptyOut = (rawIntr & kDwIntrTxEmpty) != 0u;
    return 0;
}

int R8NvlI2cMaster::isReceiveNotEmpty(bool &notEmptyOut) {
    notEmptyOut = false;
    std::uint32_t st = 0;
    const int rc = mmio_.read32(kDwIcStatus, st);
    if (rc != 0) return rc;
    notEmptyOut = (st & kDwStsRfne) != 0u;
    return 0;
}

int R8NvlI2cMaster::checkSuccess(bool &okOut, std::uint32_t *abrtSourceOut) {
    okOut = false;
    if (abrtSourceOut) *abrtSourceOut = 0;
    std::uint32_t abrtSrc = 0;
    int rc = mmio_.read32(kDwIcTxAbrtSource, abrtSrc);
    if (rc != 0) return rc;
    std::uint32_t rawIntr = 0;
    rc = mmio_.read32(kDwIcRawIntrStat, rawIntr);
    if (rc != 0) return rc;
    if (abrtSourceOut) *abrtSourceOut = abrtSrc;
    okOut = (abrtSrc | (rawIntr & kDwIntrTxAbrt)) == 0u;
    return 0;
}

int R8NvlI2cMaster::clearStatus() {
    // Exact 11 clear-on-read register sequence (Spec Section 3.3, 0x252000).
    static const std::uint64_t kClearRegs[11] = {
        0x40, 0x54, 0x44, 0x48, 0x4c, 0x50, 0x58, 0x5c, 0x60, 0x64, 0x68
    };
    for (std::size_t i = 0; i < 11; ++i) {
        std::uint32_t dummy = 0;
        const int rc = mmio_.read32(kClearRegs[i], dummy);
        if (rc != 0) return rc;
    }
    return 0;
}

int R8NvlI2cMaster::resetController() {
    std::uint32_t en = 0;
    int rc = mmio_.read32(kDwIcEnable, en);
    if (rc != 0) return rc;
    rc = mmio_.write32(kDwIcEnable, en & ~0x01u);
    if (rc != 0) return rc;
    if (config_.mode == R8ExecutionMode::SafeHardwareWrite) {
        rc = waitDisableComplete();
        if (rc != 0) return rc;
    }
    return mmio_.write32(kDwIcEnable, en | 0x01u);
}

int R8NvlI2cMaster::drainRxFifo(unsigned &pollsUsed) {
    for (unsigned i = 0; i < config_.maxDrainPolls; ++i) {
        bool rfne = false;
        int rc = isReceiveNotEmpty(rfne);
        if (rc != 0) return rc;
        ++pollsUsed;
        if (!rfne) return 0;
        std::uint32_t discard = 0;
        rc = mmio_.read32(kDwIcDataCmd, discard);
        if (rc != 0) return rc;
    }
    return -ETIMEDOUT;
}

int R8NvlI2cMaster::txRx(std::uint8_t addr8, const std::uint8_t *tx, std::size_t txLen,
                         std::uint8_t *rx, std::size_t rxLen, R8BusStatus *diag) {
    if (diag) *diag = R8BusStatus{};
    if (rx != nullptr && rxLen > 0) std::memset(rx, 0, rxLen);

    if ((txLen == 0 && rxLen == 0) ||
        (txLen > 0 && tx == nullptr) ||
        (rxLen > 0 && rx == nullptr) ||
        rxLen > R8NvlI2cMasterConfig::MaxBlockLength ||
        txLen > R8NvlI2cMasterConfig::MaxBlockLength + 1u ||
        config_.maxBusyPolls == 0 ||
        config_.maxTransferPolls == 0) {
        if (diag) diag->error = -EINVAL;
        return -EINVAL;
    }

    unsigned polls = 0;
    bool txEmpty = false;
    int rc = isTransmitEmpty(txEmpty);
    if (rc != 0) { if (diag) diag->error = rc; return rc; }
    if (!txEmpty) {
        rc = resetController();
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
    }

    rc = clearStatus();
    if (rc != 0) { if (diag) diag->error = rc; return rc; }

    bool stillBusy = true;
    for (unsigned p = 0; p < config_.maxBusyPolls; ++p) {
        bool busy = false;
        rc = isBusy(busy);
        if (rc != 0) { if (diag) { diag->error = rc; diag->polls = polls; } return rc; }
        ++polls;
        if (!busy) {
            stillBusy = false;
            break;
        }
        if (p + 1u < config_.maxBusyPolls) {
            rc = bus_.clock().delayUs(config_.busyPollDelayUs);
            if (rc != 0) { if (diag) { diag->error = rc; diag->polls = polls; } return rc; }
        }
    }
    if (stillBusy && config_.mode == R8ExecutionMode::SafeHardwareWrite) {
        if (diag) { diag->error = -EBUSY; diag->polls = polls; }
        return -EBUSY;
    }

    rc = mmio_.write32(kDwIcRxTl, 1u);
    if (rc != 0) { if (diag) { diag->error = rc; diag->polls = polls; } return rc; }
    rc = mmio_.write32(kDwIcTxTl, 1u);
    if (rc != 0) { if (diag) { diag->error = rc; diag->polls = polls; } return rc; }

    rc = drainRxFifo(polls);
    if (rc != 0) { if (diag) { diag->error = rc; diag->polls = polls; } return rc; }

    rc = setAddress(addr8);
    if (rc != 0) { if (diag) { diag->error = rc; diag->polls = polls; } return rc; }

    // TX phase.
    for (std::size_t i = 0; i < txLen; ++i) {
        std::uint32_t word = static_cast<std::uint32_t>(tx[i]);
        if (i == 0) word |= kDwCmdRestart;
        if (i + 1u == txLen && rxLen == 0) word |= kDwCmdStop;
        rc = mmio_.write32(kDwIcDataCmd, word);
        if (rc != 0) { if (diag) { diag->error = rc; diag->polls = polls; } return rc; }

        bool done = false;
        for (unsigned p = 0; p < config_.maxTransferPolls; ++p) {
            bool empty = false;
            rc = isTransmitEmpty(empty);
            if (rc != 0) { if (diag) { diag->error = rc; diag->polls = polls; } return rc; }
            ++polls;
            bool ok = false;
            std::uint32_t abrtSrc = 0;
            rc = checkSuccess(ok, &abrtSrc);
            if (rc != 0) { if (diag) { diag->error = rc; diag->polls = polls; } return rc; }
            if (!ok) {
                if (diag) { diag->error = -EIO; diag->polls = polls; diag->rawStatus = abrtSrc; }
                return -EIO;
            }
            if (empty) {
                done = true;
                break;
            }
            if (p + 1u < config_.maxTransferPolls) {
                rc = bus_.clock().delayUs(config_.transferPollDelayUs);
                if (rc != 0) { if (diag) { diag->error = rc; diag->polls = polls; } return rc; }
            }
        }
        if (!done) {
            if (diag) { diag->error = -ETIMEDOUT; diag->polls = polls; }
            return -ETIMEDOUT;
        }
    }

    // RX phase.
    for (std::size_t j = 0; j < rxLen; ++j) {
        rc = drainRxFifo(polls);
        if (rc != 0) {
            std::memset(rx, 0, rxLen);
            if (diag) { diag->error = rc; diag->polls = polls; }
            return rc;
        }
        std::uint32_t word = kDwCmdRead;
        if (j == 0) word |= kDwCmdRestart;
        if (j + 1u == rxLen) word |= kDwCmdStop;
        rc = mmio_.write32(kDwIcDataCmd, word);
        if (rc != 0) {
            std::memset(rx, 0, rxLen);
            if (diag) { diag->error = rc; diag->polls = polls; }
            return rc;
        }

        bool done = false;
        for (unsigned p = 0; p < config_.maxTransferPolls; ++p) {
            bool rfne = false;
            rc = isReceiveNotEmpty(rfne);
            if (rc != 0) {
                std::memset(rx, 0, rxLen);
                if (diag) { diag->error = rc; diag->polls = polls; }
                return rc;
            }
            ++polls;
            if (rfne) {
                bool ok = false;
                std::uint32_t abrtSrc = 0;
                rc = checkSuccess(ok, &abrtSrc);
                if (rc != 0) {
                    std::memset(rx, 0, rxLen);
                    if (diag) { diag->error = rc; diag->polls = polls; }
                    return rc;
                }
                if (!ok) {
                    std::memset(rx, 0, rxLen);
                    if (diag) { diag->error = -EIO; diag->polls = polls; diag->rawStatus = abrtSrc; }
                    return -EIO;
                }
                done = true;
                break;
            }
            bool ok = false;
            std::uint32_t abrtSrc = 0;
            rc = checkSuccess(ok, &abrtSrc);
            if (rc != 0) {
                std::memset(rx, 0, rxLen);
                if (diag) { diag->error = rc; diag->polls = polls; }
                return rc;
            }
            if (!ok) {
                std::memset(rx, 0, rxLen);
                if (diag) { diag->error = -EIO; diag->polls = polls; diag->rawStatus = abrtSrc; }
                return -EIO;
            }
            if (p + 1u < config_.maxTransferPolls) {
                rc = bus_.clock().delayUs(config_.transferPollDelayUs);
                if (rc != 0) {
                    std::memset(rx, 0, rxLen);
                    if (diag) { diag->error = rc; diag->polls = polls; }
                    return rc;
                }
            }
        }
        if (!done) {
            std::memset(rx, 0, rxLen);
            if (diag) { diag->error = -ETIMEDOUT; diag->polls = polls; }
            return -ETIMEDOUT;
        }
        std::uint32_t data = 0;
        rc = mmio_.read32(kDwIcDataCmd, data);
        if (rc != 0) {
            std::memset(rx, 0, rxLen);
            if (diag) { diag->error = rc; diag->polls = polls; }
            return rc;
        }
        rx[j] = static_cast<std::uint8_t>(data & 0xffu);
    }

    if (diag) diag->polls = polls;
    return 0;
}

R8BusProbeStatus R8NvlI2cMaster::probeAddress(std::uint8_t address, R8BusStatus *diag) {
    std::uint8_t cmd = 0x00;
    std::uint8_t val = 0;
    R8BusStatus localDiag;
    const int rc = txRx(address, &cmd, 1, &val, 1, &localDiag);
    if (diag) *diag = localDiag;
    if (rc == 0) return R8BusProbeStatus::Hit;
    if (rc == -EIO && (localDiag.rawStatus & kDwAbrtNoAckMask) != 0u) {
        return R8BusProbeStatus::Miss;
    }
    return R8BusProbeStatus::BusError;
}

int R8NvlI2cMaster::readByte(std::uint8_t address, std::uint8_t command,
                             std::uint8_t &out, R8BusStatus *diag) {
    out = 0;
    std::uint8_t tmp = 0;
    const int rc = txRx(address, &command, 1, &tmp, 1, diag);
    if (rc == 0) out = tmp;
    return rc;
}

int R8NvlI2cMaster::writeByte(std::uint8_t address, std::uint8_t command,
                              std::uint8_t value, R8BusStatus *diag) {
    const std::uint8_t buf[2] = {command, value};
    return txRx(address, buf, 2, nullptr, 0, diag);
}

int R8NvlI2cMaster::readWord(std::uint8_t address, std::uint8_t command,
                             std::uint16_t &out, R8BusStatus *diag) {
    out = 0;
    std::uint8_t buf[2] = {0, 0};
    const int rc = txRx(address, &command, 1, buf, 2, diag);
    if (rc == 0) {
        out = static_cast<std::uint16_t>(buf[0]) |
              static_cast<std::uint16_t>(static_cast<std::uint16_t>(buf[1]) << 8);
    }
    return rc;
}

int R8NvlI2cMaster::writeWord(std::uint8_t address, std::uint8_t command,
                              std::uint16_t value, R8BusStatus *diag) {
    const std::uint8_t buf[3] = {
        command,
        static_cast<std::uint8_t>(value & 0xffu),
        static_cast<std::uint8_t>((value >> 8) & 0xffu)
    };
    return txRx(address, buf, 3, nullptr, 0, diag);
}

int R8NvlI2cMaster::readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                              std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) {
    if (out != nullptr && outLen > 0) std::memset(out, 0, outLen);
    if (cmd == nullptr || cmdLen == 0 || out == nullptr || outLen == 0 ||
        outLen > R8NvlI2cMasterConfig::MaxBlockLength) {
        if (diag) { *diag = R8BusStatus{}; diag->error = -EINVAL; }
        return -EINVAL;
    }
    return txRx(address, cmd, cmdLen, out, outLen, diag);
}

int R8NvlI2cMaster::writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                               const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) {
    if (cmd == nullptr || cmdLen == 0 ||
        (dataLen > 0 && data == nullptr) ||
        cmdLen > R8NvlI2cMasterConfig::MaxBlockLength ||
        dataLen > R8NvlI2cMasterConfig::MaxBlockLength ||
        cmdLen + dataLen > R8NvlI2cMasterConfig::MaxBlockLength + 1u) {
        if (diag) { *diag = R8BusStatus{}; diag->error = -EINVAL; }
        return -EINVAL;
    }
    std::vector<std::uint8_t> combined;
    combined.reserve(cmdLen + dataLen);
    combined.insert(combined.end(), cmd, cmd + cmdLen);
    if (dataLen > 0) combined.insert(combined.end(), data, data + dataLen);
    return txRx(address, combined.data(), combined.size(), nullptr, 0, diag);
}

// ===========================================================================
// 4. R8MbSmbTransport (Intel PCH SMBus 8086:6e23 / 8086:7f23 MMIO & 0xefa0 Port I/O)
// ===========================================================================

R8MbSmbTransport::R8MbSmbTransport(R8LowLevelBus &bus, const R8MbSmbConfig &config)
    : bus_(bus), config_(config), mmio_(bus, config.mmioBase, 0x100) {}

int R8MbSmbTransport::discover(R8LowLevelBus &bus, bool isNvl, bool isArl,
                               R8MbSmbConfig &outConfig,
                               unsigned pciBus, unsigned pciDev, unsigned pciFn) {
    outConfig = R8MbSmbConfig{};
    const int chk = bus.checkpoint();
    if (chk != 0) return chk;

    if (isNvl || isArl) {
        const std::uint16_t wantDid = isNvl ? R8MbSmbConfig::NvlDeviceId : R8MbSmbConfig::ArlDeviceId;
        std::uint32_t vidDid = 0;
        int rc = bus.pciRead(pciBus, pciDev, pciFn, 0x00, 4, vidDid);
        if (rc != 0) return rc;
        const std::uint16_t vid = static_cast<std::uint16_t>(vidDid & 0xffffu);
        const std::uint16_t did = static_cast<std::uint16_t>((vidDid >> 16) & 0xffffu);
        if (vid == R8MbSmbConfig::IntelVendorId && did == wantDid) {
            std::uint32_t barLo = 0, barHi = 0;
            rc = bus.pciRead(pciBus, pciDev, pciFn, 0x10, 4, barLo);
            if (rc != 0) return rc;
            rc = bus.pciRead(pciBus, pciDev, pciFn, 0x14, 4, barHi);
            if (rc != 0) return rc;
            if (barLo == 0xffffffffu || barHi == 0xffffffffu) return -ENODEV;
            const std::uint64_t mmioBase =
                (static_cast<std::uint64_t>(barLo) & ~0xffULL) |
                (static_cast<std::uint64_t>(barHi) << 32);
            if (mmioBase == 0) return -ENODEV;
            outConfig.accessMode = R8MbSmbAccessMode::Mmio;
            outConfig.mmioBase = mmioBase;
            outConfig.pciDeviceId = did;
            return 0;
        }
    } else {
        // Generic Intel PCH SMBus discovery (W790/ADL/RPL 8086:7aa3, 7a23, 51a3, NVL/ARL, etc.).
        // Strictly requires Intel VID 0x8086 AND PCI class/subclass 0x0c05 (SMBus) at +0x08 so
        // mocks with unpopulated class/rev preserve the legacy Port I/O 0xefa0 fallback.
        std::uint32_t vidDid = 0;
        if (bus.pciRead(pciBus, pciDev, pciFn, 0x00, 4, vidDid) == 0) {
            const std::uint16_t vid = static_cast<std::uint16_t>(vidDid & 0xffffu);
            const std::uint16_t did = static_cast<std::uint16_t>((vidDid >> 16) & 0xffffu);
            std::uint32_t classRev = 0;
            if (vid == R8MbSmbConfig::IntelVendorId && did != 0xffffu &&
                bus.pciRead(pciBus, pciDev, pciFn, 0x08, 4, classRev) == 0 &&
                ((classRev >> 16) & 0xffffu) == 0x0c05u) {
                bool ioEn = true;
                bool memEn = true;
                std::uint32_t pciCmd = 0;
                if (bus.pciRead(pciBus, pciDev, pciFn, 0x04, 4, pciCmd) == 0 &&
                    pciCmd != 0u && pciCmd != 0xffffffffu) {
                    ioEn = (pciCmd & 0x01u) != 0u;
                    memEn = (pciCmd & 0x02u) != 0u;
                }

                auto tryBar0Mmio = [&]() -> bool {
                    if (!memEn) return false;
                    std::uint32_t barLo = 0;
                    std::uint32_t barHi = 0;
                    if (bus.pciRead(pciBus, pciDev, pciFn, 0x10, 4, barLo) != 0 ||
                        bus.pciRead(pciBus, pciDev, pciFn, 0x14, 4, barHi) != 0) {
                        return false;
                    }
                    if ((barLo & 1u) != 0u || barLo == 0xffffffffu || barHi == 0xffffffffu) {
                        return false;
                    }
                    const std::uint64_t mmioBase =
                        (static_cast<std::uint64_t>(barLo) & ~0xffULL) |
                        (static_cast<std::uint64_t>(barHi) << 32);
                    if (mmioBase == 0ULL) return false;
                    outConfig.accessMode = R8MbSmbAccessMode::Mmio;
                    outConfig.mmioBase = mmioBase;
                    outConfig.pciDeviceId = did;
                    return true;
                };

                auto tryBar4Io = [&]() -> bool {
                    if (!ioEn) return false;
                    std::uint32_t bar4 = 0;
                    if (bus.pciRead(pciBus, pciDev, pciFn, 0x20, 4, bar4) != 0) {
                        return false;
                    }
                    if (bar4 == 0xffffffffu || (bar4 & 0x0001u) == 0u) {
                        return false;
                    }
                    const std::uint16_t ioBase = static_cast<std::uint16_t>(bar4 & 0xffe0u);
                    if (ioBase == 0u || ioBase > 0xff00u) return false;
                    outConfig.accessMode = R8MbSmbAccessMode::PortIo;
                    outConfig.ioBase = ioBase;
                    outConfig.pciDeviceId = did;
                    return true;
                };

                if (did == R8MbSmbConfig::NvlDeviceId || did == R8MbSmbConfig::ArlDeviceId) {
                    if (tryBar0Mmio() || tryBar4Io()) return 0;
                } else {
                    if (tryBar4Io() || tryBar0Mmio()) return 0;
                }
            }
        }
    }

    outConfig.accessMode = R8MbSmbAccessMode::PortIo;
    outConfig.ioBase = R8MbSmbConfig::DefaultIoBase;
    outConfig.pciDeviceId = 0;
    return 0;
}

int R8MbSmbTransport::regRead8(std::uint8_t reg, std::uint8_t &out) {
    out = 0;
    if (config_.accessMode == R8MbSmbAccessMode::Mmio) {
        if (config_.mmioBase == 0) return -EINVAL;
        return mmio_.read8(reg, out);
    }
    if (static_cast<std::uint32_t>(config_.ioBase) + reg > 0xffffu) return -EINVAL;
    std::uint32_t val = 0;
    const int rc = bus_.ioRead(static_cast<std::uint16_t>(config_.ioBase + reg), 1, val);
    if (rc == 0) out = static_cast<std::uint8_t>(val & 0xffu);
    return rc;
}

int R8MbSmbTransport::regWrite8(std::uint8_t reg, std::uint8_t value) {
    if (config_.accessMode == R8MbSmbAccessMode::Mmio) {
        if (config_.mmioBase == 0) return -EINVAL;
        return mmio_.write8(reg, value);
    }
    if (static_cast<std::uint32_t>(config_.ioBase) + reg > 0xffffu) return -EINVAL;
    return bus_.ioWrite(static_cast<std::uint16_t>(config_.ioBase + reg), 1, value);
}

int R8MbSmbTransport::acquireController(R8BusStatus *diag) {
    if (config_.maxBusyPolls == 0) {
        if (diag) diag->error = -EINVAL;
        return -EINVAL;
    }
    std::uint8_t st = 0;
    bool idle = false;
    for (unsigned p = 0; p < config_.maxBusyPolls; ++p) {
        const int rc = regRead8(kSmbRegHstSts, st);
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
        if (diag) {
            ++diag->polls;
            diag->rawStatus = st;
        }
        if ((st & kSmbStsInUse) != 0u) {
            if (diag) diag->error = -EBUSY;
            return -EBUSY;
        }
        if ((st & kSmbStsBusy) == 0u) {
            idle = true;
            break;
        }
        if (p + 1u < config_.maxBusyPolls) {
            const int drc = bus_.clock().delayUs(config_.busyPollDelayUs);
            if (drc != 0) { if (diag) diag->error = drc; return drc; }
        }
    }
    if (!idle) {
        (void)regWrite8(kSmbRegHstSts, 0xff);
        if (diag) diag->error = -EBUSY;
        return -EBUSY;
    }
    const int rc = regWrite8(kSmbRegHstSts, 0xfe);
    if (rc != 0 && diag) diag->error = rc;
    return rc;
}

int R8MbSmbTransport::startAndWait(std::uint8_t proto, R8BusStatus *diag) {
    if (config_.maxTransferPolls == 0) {
        if (diag) diag->error = -EINVAL;
        return -EINVAL;
    }
    int rc = regWrite8(kSmbRegHstCnt, static_cast<std::uint8_t>(proto | kSmbCntStart));
    if (rc != 0) { if (diag) diag->error = rc; return rc; }

    for (unsigned p = 0; p < config_.maxTransferPolls; ++p) {
        std::uint8_t st = 0;
        rc = regRead8(kSmbRegHstSts, st);
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
        if (diag) {
            ++diag->polls;
            diag->rawStatus = st;
        }
        if ((st & kSmbStsWaitMask) != 0u && (st & kSmbStsBusy) == 0u) {
            if ((st & kSmbStsErrMask) != 0u) {
                (void)regWrite8(kSmbRegHstSts, kSmbStsErrMask);
                const int err = ((st & (kSmbStsBusErr | kSmbStsFailed)) == 0u &&
                                 (st & kSmbStsDevErr) != 0u)
                                    ? -ENXIO
                                    : -EIO;
                if (diag) diag->error = err;
                return err;
            }
            return 0;
        }
        if (p + 1u < config_.maxTransferPolls) {
            rc = bus_.clock().delayUs(config_.transferPollDelayUs);
            if (rc != 0) { if (diag) diag->error = rc; return rc; }
        }
    }
    if (diag) diag->error = -ETIMEDOUT;
    return -ETIMEDOUT;
}

void R8MbSmbTransport::cleanupController() {
    (void)regWrite8(kSmbRegHstSts, 0xff);
    (void)regWrite8(kSmbRegAuxS, 0x01);
}

R8BusProbeStatus R8MbSmbTransport::probeAddress(std::uint8_t address, R8BusStatus *diag) {
    if (diag) *diag = R8BusStatus{};
    if (config_.maxBusyPolls == 0) {
        if (diag) diag->error = -EINVAL;
        return R8BusProbeStatus::BusError;
    }

    // Clear latched HST_STS (including Intel PCH INUSE_STS 0x40) on every exit
    // so subsequent readByte/writeByte transactions never deadlock with -EBUSY.
    struct ProbeCleanupGuard {
        R8MbSmbTransport *self;
        explicit ProbeCleanupGuard(R8MbSmbTransport *s) : self(s) {}
        ~ProbeCleanupGuard() {
            if (self) self->cleanupController();
        }
    } cleanupGuard(this);

    // Wait for idle (HOST_BUSY == 0).
    bool idle = false;
    std::uint8_t st = 0;
    for (unsigned p = 0; p < config_.maxBusyPolls; ++p) {
        const int rc = regRead8(kSmbRegHstSts, st);
        if (rc != 0) { if (diag) diag->error = rc; return R8BusProbeStatus::BusError; }
        if (diag) { ++diag->polls; diag->rawStatus = st; }
        if ((st & kSmbStsBusy) == 0u) {
            idle = true;
            break;
        }
        if (p + 1u < config_.maxBusyPolls) {
            const int drc = bus_.clock().delayUs(config_.busyPollDelayUs);
            if (drc != 0) { if (diag) diag->error = drc; return R8BusProbeStatus::BusError; }
        }
    }
    if (!idle && config_.mode == R8ExecutionMode::SafeHardwareWrite) {
        if (diag) diag->error = -EBUSY;
        return R8BusProbeStatus::BusError;
    }

    int rc = regWrite8(kSmbRegHstSts, 0xfe);
    if (rc == 0) rc = regWrite8(kSmbRegXmitSlva, static_cast<std::uint8_t>((address & 0xfeu) | 0x01u));
    if (rc == 0) rc = regWrite8(kSmbRegHstCmd, 0x00);
    if (rc == 0) rc = regWrite8(kSmbRegHstCnt, static_cast<std::uint8_t>(kSmbCntStart | kSmbProtoByteData));
    if (rc != 0) { if (diag) diag->error = rc; return R8BusProbeStatus::BusError; }

    bool completed = false;
    for (unsigned p = 0; p < config_.maxBusyPolls; ++p) {
        rc = regRead8(kSmbRegHstSts, st);
        if (rc != 0) { if (diag) diag->error = rc; return R8BusProbeStatus::BusError; }
        if (diag) { ++diag->polls; diag->rawStatus = st; }
        if ((st & kSmbStsBusy) == 0u) {
            completed = true;
            break;
        }
        if (p + 1u < config_.maxBusyPolls) {
            const int drc = bus_.clock().delayUs(config_.busyPollDelayUs);
            if (drc != 0) { if (diag) diag->error = drc; return R8BusProbeStatus::BusError; }
        }
    }

    if (config_.mode == R8ExecutionMode::FaithfulElfReplay) {
        // Reproduces original valid_address (0x4ca470) conflating timeout with Hit!
        return (st & kSmbStsErrMask) == 0u ? R8BusProbeStatus::Hit : R8BusProbeStatus::Miss;
    }

    if (!completed || (st & kSmbStsBusy) != 0u) {
        if (diag) diag->error = -ETIMEDOUT;
        return R8BusProbeStatus::BusError;
    }
    if ((st & (kSmbStsBusErr | kSmbStsFailed)) != 0u) {
        if (diag) diag->error = -EIO;
        return R8BusProbeStatus::BusError;
    }
    if ((st & kSmbStsDevErr) != 0u) {
        if (diag) diag->error = -ENXIO;
        return R8BusProbeStatus::Miss;
    }
    if ((st & kSmbStsIntr) != 0u) {
        return R8BusProbeStatus::Hit;
    }
    if (diag) diag->error = -EIO;
    return R8BusProbeStatus::BusError;
}

int R8MbSmbTransport::readByte(std::uint8_t address, std::uint8_t command,
                               std::uint8_t &out, R8BusStatus *diag) {
    out = 0;
    const unsigned attempts = (config_.maxRetries > 0u) ? config_.maxRetries : 1u;
    int rc = -EIO;
    for (unsigned attempt = 0; attempt < attempts; ++attempt) {
        if (diag) *diag = R8BusStatus{};
        rc = acquireController(diag);
        if (rc != 0) {
            if (rc != -EBUSY || attempt + 1u >= attempts) return rc;
            continue;
        }
        rc = regWrite8(kSmbRegHstCmd, command);
        if (rc == 0) rc = regWrite8(kSmbRegXmitSlva, static_cast<std::uint8_t>((address & 0xfeu) | 0x01u));
        if (rc == 0) rc = startAndWait(kSmbProtoByteData, diag);
        if (rc == 0) rc = regRead8(kSmbRegHstD0, out);
        cleanupController();
        if (rc == 0) return 0;
        out = 0;
        if (rc != -EIO && rc != -ENXIO && rc != -ETIMEDOUT) return rc;
    }
    return rc;
}

int R8MbSmbTransport::writeByte(std::uint8_t address, std::uint8_t command,
                                std::uint8_t value, R8BusStatus *diag) {
    const unsigned attempts = (config_.maxRetries > 0u) ? config_.maxRetries : 1u;
    int rc = -EIO;
    for (unsigned attempt = 0; attempt < attempts; ++attempt) {
        if (diag) *diag = R8BusStatus{};
        rc = acquireController(diag);
        if (rc != 0) {
            if (rc != -EBUSY || attempt + 1u >= attempts) return rc;
            continue;
        }
        rc = regWrite8(kSmbRegHstCmd, command);
        if (rc == 0) rc = regWrite8(kSmbRegHstD0, value);
        if (rc == 0) rc = regWrite8(kSmbRegXmitSlva, static_cast<std::uint8_t>(address & 0xfeu));
        if (rc == 0) rc = startAndWait(kSmbProtoByteData, diag);
        cleanupController();
        if (rc == 0) return 0;
        if (rc != -EIO && rc != -ENXIO && rc != -ETIMEDOUT) return rc;
    }
    return rc;
}

int R8MbSmbTransport::readWord(std::uint8_t address, std::uint8_t command,
                               std::uint16_t &out, R8BusStatus *diag) {
    out = 0;
    if (diag) *diag = R8BusStatus{};
    int rc = acquireController(diag);
    if (rc != 0) return rc;
    rc = regWrite8(kSmbRegHstCmd, command);
    if (rc == 0) rc = regWrite8(kSmbRegXmitSlva, static_cast<std::uint8_t>((address & 0xfeu) | 0x01u));
    if (rc == 0) rc = startAndWait(kSmbProtoWordData, diag);
    std::uint8_t lo = 0, hi = 0;
    if (rc == 0) rc = regRead8(kSmbRegHstD0, lo);
    if (rc == 0) rc = regRead8(kSmbRegHstD1, hi);
    if (rc == 0) {
        out = static_cast<std::uint16_t>(lo) |
              static_cast<std::uint16_t>(static_cast<std::uint16_t>(hi) << 8);
    } else {
        out = 0;
    }
    cleanupController();
    return rc;
}

int R8MbSmbTransport::writeWord(std::uint8_t address, std::uint8_t command,
                                std::uint16_t value, R8BusStatus *diag) {
    if (diag) *diag = R8BusStatus{};
    int rc = acquireController(diag);
    if (rc != 0) return rc;
    rc = regWrite8(kSmbRegHstCmd, command);
    if (rc == 0) rc = regWrite8(kSmbRegHstD0, static_cast<std::uint8_t>(value & 0xffu));
    if (rc == 0) rc = regWrite8(kSmbRegHstD1, static_cast<std::uint8_t>((value >> 8) & 0xffu));
    if (rc == 0) rc = regWrite8(kSmbRegXmitSlva, static_cast<std::uint8_t>(address & 0xfeu));
    if (rc == 0) rc = startAndWait(kSmbProtoWordData, diag);
    cleanupController();
    return rc;
}

int R8MbSmbTransport::readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                                std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) {
    if (diag) *diag = R8BusStatus{};
    if (out != nullptr && outLen > 0) std::memset(out, 0, outLen);
    if (cmd == nullptr || cmdLen != 1 || out == nullptr || outLen == 0 ||
        outLen > R8MbSmbConfig::MaxBlockLength) {
        if (diag) diag->error = -EINVAL;
        return -EINVAL;
    }
    int rc = acquireController(diag);
    if (rc != 0) {
        cleanupController();
        return rc;
    }
    rc = regWrite8(kSmbRegHstCmd, cmd[0]);
    if (rc == 0 && !(config_.mode == R8ExecutionMode::FaithfulElfReplay &&
                     config_.accessMode == R8MbSmbAccessMode::Mmio)) {
        rc = regWrite8(kSmbRegAuxC, kSmbAuxCE32bAac);
    }
    std::uint8_t dummyCnt = 0;
    if (rc == 0) rc = regRead8(kSmbRegHstCnt, dummyCnt);
    if (rc == 0 && config_.mode == R8ExecutionMode::SafeHardwareWrite) {
        rc = regWrite8(kSmbRegHstD0, static_cast<std::uint8_t>(outLen));
    }
    if (rc == 0) rc = regWrite8(kSmbRegXmitSlva, static_cast<std::uint8_t>((address & 0xfeu) | 0x01u));
    if (rc == 0) rc = startAndWait(kSmbProtoBlock, diag);
    if (rc == 0) {
        std::uint8_t count = 0;
        rc = regRead8(kSmbRegHstD0, count);
        if (rc == 0) {
            if (count > outLen) {
                rc = -EMSGSIZE;
            } else if (count < outLen) {
                rc = -EIO;
            } else {
                for (std::size_t i = 0; i < count; ++i) {
                    rc = regRead8(kSmbRegHostBlockDb, out[i]);
                    if (rc != 0) break;
                }
            }
        }
    }
    if (rc != 0) {
        std::memset(out, 0, outLen);
        if (diag && diag->error == 0) diag->error = rc;
    }
    cleanupController();
    return rc;
}

int R8MbSmbTransport::writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                                 const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) {
    if (diag) *diag = R8BusStatus{};
    if (cmd == nullptr || cmdLen != 1 || data == nullptr || dataLen == 0 ||
        dataLen > R8MbSmbConfig::MaxBlockLength) {
        if (diag) diag->error = -EINVAL;
        return -EINVAL;
    }
    int rc = acquireController(diag);
    if (rc != 0) {
        cleanupController();
        return rc;
    }
    rc = regWrite8(kSmbRegHstCmd, cmd[0]);
    // SafeHardwareWrite always enables E32B+AAC (0x03), fixing InternalI2CBlock2's missing AUXC=0x03.
    if (rc == 0 && !(config_.mode == R8ExecutionMode::FaithfulElfReplay &&
                     config_.accessMode == R8MbSmbAccessMode::Mmio)) {
        rc = regWrite8(kSmbRegAuxC, kSmbAuxCE32bAac);
    }
    std::uint8_t dummyCnt = 0;
    if (rc == 0) rc = regRead8(kSmbRegHstCnt, dummyCnt);
    // SafeHardwareWrite sets HST_D0 = len, fixing InternalI2CBlock/2's missing HST_D0=len.
    if (rc == 0 && config_.mode == R8ExecutionMode::SafeHardwareWrite) {
        rc = regWrite8(kSmbRegHstD0, static_cast<std::uint8_t>(dataLen));
    }
    if (rc == 0) {
        for (std::size_t i = 0; i < dataLen; ++i) {
            rc = regWrite8(kSmbRegHostBlockDb, data[i]);
            if (rc != 0) break;
        }
    }
    if (rc == 0) rc = regWrite8(kSmbRegXmitSlva, static_cast<std::uint8_t>(address & 0xfeu));
    if (rc == 0) rc = startAndWait(kSmbProtoBlock, diag);
    if (rc != 0 && diag && diag->error == 0) diag->error = rc;
    cleanupController();
    return rc;
}

int R8MbSmbTransport::resetController() {
    int rc = regWrite8(kSmbRegHstSts, 0xff);
    if (rc != 0) return rc;
    rc = regWrite8(kSmbRegAuxS, 0x01);
    if (rc != 0) return rc;
    return regWrite8(kSmbRegAuxC, 0x00);
}

// ===========================================================================
// 4b. R8AmdFchSmbTransport (AMD FCH / PIIX4 Port I/O SMBus)
// ===========================================================================

namespace {

const std::uint8_t kFchSmbRegHstSts = 0x00u;
const std::uint8_t kFchSmbRegHstCnt = 0x02u;
const std::uint8_t kFchSmbRegHstCmd = 0x03u;
const std::uint8_t kFchSmbRegHstAdd = 0x04u;
const std::uint8_t kFchSmbRegHstDat0 = 0x05u;
const std::uint8_t kFchSmbRegHstDat1 = 0x06u;
const std::uint8_t kFchSmbRegBlkDat = 0x07u;

const std::uint8_t kFchSmbStsBusy = 0x01u;
const std::uint8_t kFchSmbStsIntr = 0x02u;
const std::uint8_t kFchSmbStsDevErr = 0x04u;
const std::uint8_t kFchSmbStsBusErr = 0x08u;
const std::uint8_t kFchSmbStsFailed = 0x10u;
const std::uint8_t kFchSmbStsClearMask = 0x1eu;

const std::uint8_t kFchSmbCntStart = 0x40u;
const std::uint8_t kFchSmbProtoByte = 1u;
const std::uint8_t kFchSmbProtoByteData = 2u;
const std::uint8_t kFchSmbProtoWordData = 3u;
const std::uint8_t kFchSmbProtoBlock = 5u;

} // namespace

R8AmdFchSmbTransport::R8AmdFchSmbTransport(R8LowLevelBus &bus, const R8AmdFchSmbConfig &config)
    : bus_(bus), config_(config) {}

int R8AmdFchSmbTransport::discover(R8LowLevelBus &bus, R8AmdFchSmbConfig &outConfig) {
    outConfig = R8AmdFchSmbConfig{};
    const int chk = bus.checkpoint();
    if (chk != 0) return chk;

    // Check PCI 0:20.0 (0:0x14.0) for AMD FCH SMBus controller (vendor 0x1022).
    std::uint32_t vidDid = 0;
    int rc = bus.pciRead(0u, 0x14u, 0u, 0x00u, 4, vidDid);
    if (rc != 0) return rc;
    const std::uint16_t vid = static_cast<std::uint16_t>(vidDid & 0xffffu);
    const std::uint16_t did = static_cast<std::uint16_t>((vidDid >> 16) & 0xffffu);
    if (vid != R8AmdFchSmbConfig::AmdVendorId || did == 0xffffu) {
        return -ENODEV;
    }
    outConfig.pciDeviceId = did;
    outConfig.ioBase = R8AmdFchSmbConfig::DefaultIoBase;

    // Read SmbusAsfIoBase from FCH PMIO MMIO 0xFED80300: ((val >> 8) & 0x7F) << 8.
    std::uint64_t mmioVal = 0;
    rc = bus.memRead(static_cast<std::uint64_t>(outConfig.pmioBase), 4, mmioVal);
    if (rc == 0 && (mmioVal & 0xffffffffULL) != 0xffffffffULL) {
        const std::uint32_t ioBase =
            static_cast<std::uint32_t>(((mmioVal >> 8) & 0x7fu) << 8);
        if (ioBase >= 0x0100u && ioBase <= 0xff00u) {
            outConfig.ioBase = static_cast<std::uint16_t>(ioBase);
        }
    }
    return 0;
}

int R8AmdFchSmbTransport::portRead8(std::uint8_t offset, std::uint8_t &out) {
    out = 0;
    const int chk = bus_.checkpoint();
    if (chk != 0) return chk;
    if (static_cast<std::uint32_t>(config_.ioBase) + offset > 0xffffu) return -EINVAL;
    std::uint32_t val = 0;
    const int rc = bus_.ioRead(static_cast<std::uint16_t>(config_.ioBase + offset), 1, val);
    if (rc == 0) out = static_cast<std::uint8_t>(val & 0xffu);
    return rc;
}

int R8AmdFchSmbTransport::portWrite8(std::uint8_t offset, std::uint8_t value) {
    const int chk = bus_.checkpoint();
    if (chk != 0) return chk;
    if (static_cast<std::uint32_t>(config_.ioBase) + offset > 0xffffu) return -EINVAL;
    return bus_.ioWrite(static_cast<std::uint16_t>(config_.ioBase + offset), 1, value);
}

int R8AmdFchSmbTransport::waitHostIdle(R8BusStatus *diag) {
    if (config_.maxBusyPolls == 0u) {
        if (diag) diag->error = -EINVAL;
        return -EINVAL;
    }
    bool idle = false;
    for (unsigned p = 0; p < config_.maxBusyPolls; ++p) {
        std::uint8_t st = 0;
        const int rc = portRead8(kFchSmbRegHstSts, st);
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
        if (diag) {
            ++diag->polls;
            diag->rawStatus = st;
        }
        if (st == 0xffu) {
            if (diag) diag->error = -ENODEV;
            return -ENODEV;
        }
        if ((st & kFchSmbStsBusy) == 0u) {
            idle = true;
            break;
        }
        if (p + 1u < config_.maxBusyPolls) {
            const int drc = bus_.clock().delayUs(config_.pollDelayUs);
            if (drc != 0) { if (diag) diag->error = drc; return drc; }
        }
    }
    if (!idle) {
        if (diag) diag->error = -EBUSY;
        return -EBUSY;
    }
    const int rc = portWrite8(kFchSmbRegHstSts, kFchSmbStsClearMask);
    if (rc != 0 && diag) diag->error = rc;
    return rc;
}

int R8AmdFchSmbTransport::startAndWait(std::uint8_t proto, R8BusStatus *diag) {
    if (config_.maxDonePolls == 0u) {
        if (diag) diag->error = -EINVAL;
        return -EINVAL;
    }
    const std::uint8_t cnt =
        static_cast<std::uint8_t>(((proto & 0x07u) << 2) | kFchSmbCntStart);
    int rc = portWrite8(kFchSmbRegHstCnt, cnt);
    if (rc != 0) { if (diag) diag->error = rc; return rc; }

    for (unsigned p = 0; p < config_.maxDonePolls; ++p) {
        std::uint8_t st = 0;
        rc = portRead8(kFchSmbRegHstSts, st);
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
        if (diag) {
            ++diag->polls;
            diag->rawStatus = st;
        }
        if (st == 0xffu) {
            if (diag) diag->error = -ENODEV;
            return -ENODEV;
        }
        if ((st & kFchSmbStsBusy) == 0u && (st & kFchSmbStsClearMask) != 0u) {
            (void)portWrite8(kFchSmbRegHstSts, kFchSmbStsClearMask);
            if ((st & (kFchSmbStsBusErr | kFchSmbStsFailed)) != 0u) {
                if (diag) diag->error = -EIO;
                return -EIO;
            }
            if ((st & kFchSmbStsDevErr) != 0u) {
                if (diag) diag->error = -ENXIO;
                return -ENXIO;
            }
            if ((st & kFchSmbStsIntr) != 0u) {
                return 0;
            }
            if (diag) diag->error = -EIO;
            return -EIO;
        }
        if (p + 1u < config_.maxDonePolls) {
            const int drc = bus_.clock().delayUs(config_.pollDelayUs);
            if (drc != 0) { if (diag) diag->error = drc; return drc; }
        }
    }
    (void)portWrite8(kFchSmbRegHstSts, kFchSmbStsClearMask);
    if (diag) diag->error = -ETIMEDOUT;
    return -ETIMEDOUT;
}

R8BusProbeStatus R8AmdFchSmbTransport::probeAddress(std::uint8_t address, R8BusStatus *diag) {
    if (diag) *diag = R8BusStatus{};
    R8BusStatus localDiag;
    int rc = waitHostIdle(&localDiag);
    if (rc == 0) rc = portWrite8(kFchSmbRegHstAdd, static_cast<std::uint8_t>((address & 0xfeu) | 0x01u));
    if (rc == 0) rc = portWrite8(kFchSmbRegHstCmd, 0x00u);
    if (rc == 0) rc = startAndWait(kFchSmbProtoByteData, &localDiag);
    if (rc != 0 && localDiag.error == 0) localDiag.error = rc;
    if (diag) *diag = localDiag;
    if (rc == 0) return R8BusProbeStatus::Hit;
    if (rc == -ENXIO) return R8BusProbeStatus::Miss;
    return R8BusProbeStatus::BusError;
}

int R8AmdFchSmbTransport::readByte(std::uint8_t address, std::uint8_t command,
                                   std::uint8_t &out, R8BusStatus *diag) {
    out = 0;
    if (diag) *diag = R8BusStatus{};
    int rc = waitHostIdle(diag);
    if (rc == 0) rc = portWrite8(kFchSmbRegHstAdd, static_cast<std::uint8_t>((address & 0xfeu) | 0x01u));
    if (rc == 0) rc = portWrite8(kFchSmbRegHstCmd, command);
    if (rc == 0) rc = startAndWait(kFchSmbProtoByteData, diag);
    if (rc == 0) rc = portRead8(kFchSmbRegHstDat0, out);
    if (rc != 0) {
        out = 0;
        if (diag && diag->error == 0) diag->error = rc;
    }
    return rc;
}

int R8AmdFchSmbTransport::writeByte(std::uint8_t address, std::uint8_t command,
                                    std::uint8_t value, R8BusStatus *diag) {
    if (diag) *diag = R8BusStatus{};
    int rc = waitHostIdle(diag);
    if (rc == 0) rc = portWrite8(kFchSmbRegHstAdd, static_cast<std::uint8_t>(address & 0xfeu));
    if (rc == 0) rc = portWrite8(kFchSmbRegHstCmd, command);
    if (rc == 0) rc = portWrite8(kFchSmbRegHstDat0, value);
    if (rc == 0) rc = startAndWait(kFchSmbProtoByteData, diag);
    if (rc != 0 && diag && diag->error == 0) diag->error = rc;
    return rc;
}

int R8AmdFchSmbTransport::readWord(std::uint8_t address, std::uint8_t command,
                                   std::uint16_t &out, R8BusStatus *diag) {
    out = 0;
    if (diag) *diag = R8BusStatus{};
    int rc = waitHostIdle(diag);
    if (rc == 0) rc = portWrite8(kFchSmbRegHstAdd, static_cast<std::uint8_t>((address & 0xfeu) | 0x01u));
    if (rc == 0) rc = portWrite8(kFchSmbRegHstCmd, command);
    if (rc == 0) rc = startAndWait(kFchSmbProtoWordData, diag);
    std::uint8_t lo = 0, hi = 0;
    if (rc == 0) rc = portRead8(kFchSmbRegHstDat0, lo);
    if (rc == 0) rc = portRead8(kFchSmbRegHstDat1, hi);
    if (rc == 0) {
        out = static_cast<std::uint16_t>(lo) |
              static_cast<std::uint16_t>(static_cast<std::uint16_t>(hi) << 8);
    } else {
        out = 0;
        if (diag && diag->error == 0) diag->error = rc;
    }
    return rc;
}

int R8AmdFchSmbTransport::writeWord(std::uint8_t address, std::uint8_t command,
                                    std::uint16_t value, R8BusStatus *diag) {
    if (diag) *diag = R8BusStatus{};
    int rc = waitHostIdle(diag);
    if (rc == 0) rc = portWrite8(kFchSmbRegHstAdd, static_cast<std::uint8_t>(address & 0xfeu));
    if (rc == 0) rc = portWrite8(kFchSmbRegHstCmd, command);
    if (rc == 0) rc = portWrite8(kFchSmbRegHstDat0, static_cast<std::uint8_t>(value & 0xffu));
    if (rc == 0) rc = portWrite8(kFchSmbRegHstDat1, static_cast<std::uint8_t>((value >> 8) & 0xffu));
    if (rc == 0) rc = startAndWait(kFchSmbProtoWordData, diag);
    if (rc != 0 && diag && diag->error == 0) diag->error = rc;
    return rc;
}

int R8AmdFchSmbTransport::readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                                    std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) {
    if (diag) *diag = R8BusStatus{};
    if (cmd == nullptr || cmdLen != 1u || out == nullptr || outLen == 0u ||
        outLen > R8AmdFchSmbConfig::MaxBlockLength) {
        if (diag) diag->error = -EINVAL;
        return -EINVAL;
    }
    std::memset(out, 0, outLen);
    int rc = waitHostIdle(diag);
    if (rc == 0) rc = portWrite8(kFchSmbRegHstAdd, static_cast<std::uint8_t>((address & 0xfeu) | 0x01u));
    if (rc == 0) rc = portWrite8(kFchSmbRegHstCmd, cmd[0]);
    std::uint8_t dummyCnt = 0;
    // Reading SMBHSTCNT resets the PIIX4/FCH internal 32-byte block FIFO pointer.
    if (rc == 0) rc = portRead8(kFchSmbRegHstCnt, dummyCnt);
    if (rc == 0) rc = portWrite8(kFchSmbRegHstDat0, static_cast<std::uint8_t>(outLen));
    if (rc == 0) rc = startAndWait(kFchSmbProtoBlock, diag);
    if (rc == 0) {
        std::uint8_t count = 0;
        rc = portRead8(kFchSmbRegHstDat0, count);
        if (rc == 0) {
            if (count > outLen) {
                rc = -EMSGSIZE;
            } else if (count < outLen) {
                rc = -EIO;
            } else {
                for (std::size_t i = 0; i < count; ++i) {
                    rc = portRead8(kFchSmbRegBlkDat, out[i]);
                    if (rc != 0) break;
                }
            }
        }
    }
    if (rc != 0) {
        std::memset(out, 0, outLen);
        if (diag && diag->error == 0) diag->error = rc;
    }
    return rc;
}

int R8AmdFchSmbTransport::writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                                     const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) {
    if (diag) *diag = R8BusStatus{};
    if (cmd == nullptr || cmdLen != 1u || data == nullptr || dataLen == 0u ||
        dataLen > R8AmdFchSmbConfig::MaxBlockLength) {
        if (diag) diag->error = -EINVAL;
        return -EINVAL;
    }
    int rc = waitHostIdle(diag);
    if (rc == 0) rc = portWrite8(kFchSmbRegHstAdd, static_cast<std::uint8_t>(address & 0xfeu));
    if (rc == 0) rc = portWrite8(kFchSmbRegHstCmd, cmd[0]);
    std::uint8_t dummyCnt = 0;
    if (rc == 0) rc = portRead8(kFchSmbRegHstCnt, dummyCnt);
    if (rc == 0) rc = portWrite8(kFchSmbRegHstDat0, static_cast<std::uint8_t>(dataLen));
    if (rc == 0) {
        for (std::size_t i = 0; i < dataLen; ++i) {
            rc = portWrite8(kFchSmbRegBlkDat, data[i]);
            if (rc != 0) break;
        }
    }
    if (rc == 0) rc = startAndWait(kFchSmbProtoBlock, diag);
    if (rc != 0 && diag && diag->error == 0) diag->error = rc;
    return rc;
}

int R8AmdFchSmbTransport::txRx(std::uint8_t address, const std::uint8_t *tx, std::size_t txLen,
                               std::uint8_t *rx, std::size_t rxLen, R8BusStatus *diag) {
    if (diag) *diag = R8BusStatus{};
    if ((txLen == 0u && rxLen == 0u) ||
        (txLen > 0u && tx == nullptr) ||
        (rxLen > 0u && rx == nullptr)) {
        if (diag) diag->error = -EINVAL;
        return -EINVAL;
    }
    if (rxLen > R8AmdFchSmbConfig::MaxBlockLength) {
        if (diag) diag->error = -ENOTSUP;
        return -ENOTSUP;
    }
    if (rx != nullptr && rxLen > 0u) std::memset(rx, 0, rxLen);

    if (txLen == 1u && rxLen == 0u) {
        // SMBus Send Byte (RW_MMIO_AMD::SMB_Send_Byte @ 0x23a6f0).
        int rc = waitHostIdle(diag);
        if (rc == 0) rc = portWrite8(kFchSmbRegHstAdd, static_cast<std::uint8_t>(address & 0xfeu));
        if (rc == 0) rc = portWrite8(kFchSmbRegHstCmd, tx[0]);
        if (rc == 0) rc = startAndWait(kFchSmbProtoByte, diag);
        if (rc != 0 && diag && diag->error == 0) diag->error = rc;
        return rc;
    }
    if (txLen == 0u && rxLen == 1u) {
        // SMBus Receive Byte.
        int rc = waitHostIdle(diag);
        if (rc == 0) rc = portWrite8(kFchSmbRegHstAdd, static_cast<std::uint8_t>((address & 0xfeu) | 0x01u));
        if (rc == 0) rc = startAndWait(kFchSmbProtoByte, diag);
        if (rc == 0) rc = portRead8(kFchSmbRegHstDat0, rx[0]);
        if (rc != 0) {
            rx[0] = 0;
            if (diag && diag->error == 0) diag->error = rc;
        }
        return rc;
    }
    if (txLen == 1u && rxLen == 1u) {
        return readByte(address, tx[0], rx[0], diag);
    }
    if (txLen == 1u && rxLen == 2u) {
        std::uint16_t word = 0;
        const int rc = readWord(address, tx[0], word, diag);
        if (rc == 0) {
            rx[0] = static_cast<std::uint8_t>(word & 0xffu);
            rx[1] = static_cast<std::uint8_t>((word >> 8) & 0xffu);
        }
        return rc;
    }
    if (txLen == 1u && rxLen >= 3u && rxLen <= R8AmdFchSmbConfig::MaxBlockLength) {
        return readBlock(address, tx, 1u, rx, rxLen, diag);
    }
    if (txLen == 2u && rxLen == 0u) {
        return writeByte(address, tx[0], tx[1], diag);
    }
    if (txLen == 3u && rxLen == 0u) {
        const std::uint16_t word =
            static_cast<std::uint16_t>(tx[1]) |
            static_cast<std::uint16_t>(static_cast<std::uint16_t>(tx[2]) << 8);
        return writeWord(address, tx[0], word, diag);
    }
    if (txLen >= 4u && txLen <= R8AmdFchSmbConfig::MaxBlockLength + 1u && rxLen == 0u) {
        return writeBlock(address, tx, 1u, tx + 1, txLen - 1u, diag);
    }
    if (diag) diag->error = -ENOTSUP;
    return -ENOTSUP;
}

int R8AmdFchSmbTransport::resetController() {
    return portWrite8(kFchSmbRegHstSts, kFchSmbStsClearMask);
}

// ===========================================================================
// 5. VRM Controllers (vrm2308, vrm3701, vrm2825, vrm2901, vrm1356, checkVrm)
// ===========================================================================

double r8DecodeLinear11(std::uint16_t raw, R8ExecutionMode mode) {
    int mantissa = static_cast<int>(raw & 0x07ffu);
    if ((mantissa & 0x0400) != 0) mantissa -= 0x0800; // signed 11-bit [-1024, +1023]
    const unsigned uexp = static_cast<unsigned>((raw >> 11) & 0x1fu);
    if (mode == R8ExecutionMode::FaithfulElfReplay) {
        // Reproduces vrm3701::get_i* bug (0x2366c9: neg edx; pow(2, -u); cvttsd2si).
        const int expBug = -static_cast<int>(uexp);
        const double scaled = std::ldexp(static_cast<double>(mantissa), expBug);
        return static_cast<double>(static_cast<std::int32_t>(std::trunc(scaled)));
    }
    const int exp = (uexp >= 16u) ? (static_cast<int>(uexp) - 32) : static_cast<int>(uexp);
    return std::ldexp(static_cast<double>(mantissa), exp);
}

// --- R8Vrm2308 ---

R8Vrm2308::R8Vrm2308(R8Vrm2308BusMode busMode, R8SmbusI2cTransport *bus,
                     R8EcTransport *ec, std::uint8_t addr, R8ExecutionMode mode)
    : busMode_(busMode),
      bus_(bus),
      ec_(ec),
      addr_(addr),
      mode_(mode),
      iScale1_(511.5),
      iScale2_(511.5),
      vidBase_(245),
      vidStep_(5) {}

int R8Vrm2308::initialize() {
    if (!bus_) return -EINVAL;
    if (busMode_ == R8Vrm2308BusMode::NvlI2c) {
        // bus_mode == 3 skips 0xef/0x24/0x64 calibration (Spec Section 6.1, 0x265e10).
        return 0;
    }
    int resumeErr = 0;
    R8EcArbitrationGuard guard(activeEc(), &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();

    int rc = bus_->writeByte(addr_, 0xef, 0x00);
    if (rc != 0) {
        (void)guard.release();
        return rc;
    }
    std::uint8_t r24 = 0;
    rc = bus_->readByte(addr_, 0x24, r24);
    if (rc != 0) {
        (void)guard.release();
        return rc;
    }
    static const double kScale1Table[8] = {
        255.75, 15.984375, 31.96875, 63.9375, 127.875, 255.75, 511.5, 1023.0
    };
    iScale1_ = kScale1Table[r24 & 0x07u];
    iScale2_ = 63.9375;

    std::uint8_t discarded64 = 0;
    rc = bus_->readByte(addr_, 0x64, discarded64);
    const int relRc = guard.release();
    if (rc != 0) return rc;
    return relRc;
}

int R8Vrm2308::switchPagePrologue() {
    if (!bus_) return -EINVAL;
    int resumeErr = 0;
    R8EcArbitrationGuard guard(activeEc(), &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();
    const int rc = bus_->writeWord(addr_, 0xfc, 0x2454u);
    const int relRc = guard.release();
    return rc != 0 ? rc : relRc;
}

int R8Vrm2308::setLoopOrPage(std::uint8_t pageOrLoop) {
    if (!bus_) return -EINVAL;
    int resumeErr = 0;
    R8EcArbitrationGuard guard(activeEc(), &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();
    int rc = switchPagePrologue();
    if (rc == 0) rc = bus_->writeByte(addr_, 0x00, pageOrLoop);
    const int relRc = guard.release();
    return rc != 0 ? rc : relRc;
}

R8VrmTransferResult R8Vrm2308::readByte(std::uint8_t reg) {
    R8VrmTransferResult res;
    if (!bus_) { res.error = -EINVAL; return res; }
    std::uint8_t val = 0;
    res.error = bus_->readByte(addr_, reg, val);
    if (res.error == 0) res.rawValue = val;
    return res;
}

R8VrmTransferResult R8Vrm2308::writeByte(std::uint8_t reg, std::uint8_t value) {
    R8VrmTransferResult res;
    if (!bus_) { res.error = -EINVAL; return res; }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, reg, value);
    if (res.error == 0) res.rawValue = value;
    return res;
}

R8VrmTransferResult R8Vrm2308::readWord(std::uint16_t reg) {
    R8VrmTransferResult res;
    if (!bus_ || reg > 0xffu) { res.error = -EINVAL; return res; }
    std::uint16_t val = 0;
    res.error = bus_->readWord(addr_, static_cast<std::uint8_t>(reg), val);
    if (res.error == 0) res.rawValue = val;
    return res;
}

R8VrmTransferResult R8Vrm2308::writeWord(std::uint16_t reg, std::uint16_t value) {
    R8VrmTransferResult res;
    if (!bus_ || reg > 0xffu) { res.error = -EINVAL; return res; }
    res.writeAttempted = true;
    res.error = bus_->writeWord(addr_, static_cast<std::uint8_t>(reg), value);
    if (res.error == 0) res.rawValue = value;
    return res;
}

R8VrmTransferResult R8Vrm2308::readDword(std::uint16_t reg) {
    R8VrmTransferResult res;
    if (!bus_ || reg > 0xffu) { res.error = -EINVAL; return res; }
    const std::uint8_t r8 = static_cast<std::uint8_t>(reg);
    std::uint8_t buf[4] = {0, 0, 0, 0};
    res.error = bus_->readBlock(addr_, &r8, 1, buf, 4);
    if (res.error == 0) {
        res.rawValue = static_cast<std::uint32_t>(buf[0]) |
                       (static_cast<std::uint32_t>(buf[1]) << 8) |
                       (static_cast<std::uint32_t>(buf[2]) << 16) |
                       (static_cast<std::uint32_t>(buf[3]) << 24);
    }
    return res;
}

R8VrmTransferResult R8Vrm2308::writeDword(std::uint16_t reg, std::uint32_t value) {
    R8VrmTransferResult res;
    if (!bus_ || reg > 0xffu) { res.error = -EINVAL; return res; }
    const std::uint8_t r8 = static_cast<std::uint8_t>(reg);
    const std::uint8_t buf[4] = {
        static_cast<std::uint8_t>(value & 0xffu),
        static_cast<std::uint8_t>((value >> 8) & 0xffu),
        static_cast<std::uint8_t>((value >> 16) & 0xffu),
        static_cast<std::uint8_t>((value >> 24) & 0xffu)
    };
    res.writeAttempted = true;
    res.error = bus_->writeBlock(addr_, &r8, 1, buf, 4);
    if (res.error == 0) res.rawValue = value;
    return res;
}

R8VrmTransferResult R8Vrm2308::disableOcp(unsigned channel) {
    R8VrmTransferResult res;
    if (!bus_) { res.error = -EINVAL; return res; }
    if (channel != 0u && channel != 1u && channel != 2u) {
        res.error = -EINVAL;
        return res;
    }
    R8EcArbitrationGuard guard(activeEc(), &res.resumeError);
    if (guard.acquireError() != 0) {
        res.error = guard.acquireError();
        return res;
    }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, 0xef, 0x02);
    if (res.error == 0) {
        if (channel == 2u) {
            res.error = bus_->writeByte(addr_, 0x97, 0xeb); // dis_ocp2 (0x2337e0)
            res.rawValue = 0xeb;
        } else {
            res.error = bus_->writeByte(addr_, 0x57, 0xbf); // dis_ocp1 (0x2336e0)
            res.rawValue = 0xbf;
        }
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2308::disableVcore2Override() {
    R8VrmTransferResult res;
    if (!bus_) { res.error = -EINVAL; return res; }
    R8EcArbitrationGuard guard(activeEc(), &res.resumeError);
    if (guard.acquireError() != 0) {
        res.error = guard.acquireError();
        return res;
    }
    res.writeAttempted = true;
    // R8 fix (0x236f88): page 4 (rail 2), fixing old ELF page 3 (rail 1).
    res.error = bus_->writeByte(addr_, 0xef, 0x04);
    if (res.error == 0) res.rawValue = 0x04;
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2308::writeSvidCmd(std::uint8_t page, std::uint8_t cmd,
                                            std::uint32_t data) {
    (void)page;
    (void)cmd;
    (void)data;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

// --- R8Vrm3701 ---

R8Vrm3701::R8Vrm3701(R8Vrm2308BusMode busMode, R8SmbusI2cTransport *bus,
                     R8EcTransport *ec, std::uint8_t addr, R8ExecutionMode mode)
    : R8Vrm2308(busMode, bus, ec, addr, mode) {}

int R8Vrm3701::initialize() {
    if (!bus_) return -EINVAL;
    if (mode_ == R8ExecutionMode::FaithfulElfReplay) {
        // Original ctor wrote 0x00=0 without stopec/startec.
        return bus_->writeByte(addr_, 0x00, 0x00);
    }
    int resumeErr = 0;
    R8EcArbitrationGuard guard(activeEc(), &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();
    const int rc = bus_->writeByte(addr_, 0x00, 0x00);
    const int relRc = guard.release();
    return rc != 0 ? rc : relRc;
}

int R8Vrm3701::mapRailToLoop(unsigned rail, bool forWriteVcore, std::uint8_t &loopOut) const {
    if (rail < 1u || rail > 3u) return -EINVAL;
    if (forWriteVcore && rail == 2u && mode_ == R8ExecutionMode::FaithfulElfReplay) {
        // Reproduces vrm3701::wr_vcore2 alias to wr_vcore (0x232720: loop 0 instead of 1).
        loopOut = 0;
        return 0;
    }
    loopOut = static_cast<std::uint8_t>(rail - 1u);
    return 0;
}

R8VrmTransferResult R8Vrm3701::readVcore(unsigned rail) {
    R8VrmTransferResult res;
    std::uint8_t loop = 0;
    res.error = mapRailToLoop(rail, false, loop);
    if (res.error != 0 || !bus_) { if (!bus_) res.error = -EINVAL; return res; }

    R8EcArbitrationGuard guard(activeEc(), &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.error = setLoopOrPage(loop);
    if (res.error == 0) {
        std::uint16_t ctrl = 0;
        res.error = bus_->readWord(addr_, 0xcf, ctrl);
        if (res.error == 0) {
            if ((ctrl & 0x0800u) != 0u) {
                std::uint16_t code = 0;
                res.error = bus_->readWord(addr_, 0x21, code);
                if (res.error == 0) {
                    res.rawValue = code;
                    res.scaledValue = static_cast<double>(static_cast<int>(code) * vidStep_ + vidBase_);
                }
            } else {
                res.rawValue = 0;
                res.scaledValue = 0.0;
            }
        }
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm3701::writeVcore(unsigned rail, int mv) {
    R8VrmTransferResult res;
    std::uint8_t loop = 0;
    res.error = mapRailToLoop(rail, true, loop);
    if (res.error != 0 || !bus_) { if (!bus_) res.error = -EINVAL; return res; }

    if (mode_ == R8ExecutionMode::SafeHardwareWrite && mv != 0) {
        if (mv < vidBase_ || (mv - vidBase_) / vidStep_ > 0xffff) {
            res.error = -EINVAL;
            return res;
        }
    }

    // In SafeHardwareWrite, hold EC arbitration continuously across Step 1 (offset clear)
    // and Step 2 (0x21/0xcf writes); ref-counted stopDepth_ keeps EC suspended throughout.
    R8EcArbitrationGuard safeGuard(
        mode_ == R8ExecutionMode::SafeHardwareWrite ? activeEc() : nullptr,
        &res.resumeError);
    if (safeGuard.acquireError() != 0) { res.error = safeGuard.acquireError(); return res; }

    // Step 1: clear offset on the target loop (exact order from wrv @ 0x237130).
    const unsigned effectiveRail = static_cast<unsigned>(loop) + 1u;
    R8VrmTransferResult offRes = writeOffset(effectiveRail, 0);
    if (offRes.error != 0) {
        res.error = offRes.error;
        res.writeAttempted = offRes.writeAttempted;
        if (res.resumeError == 0) res.resumeError = offRes.resumeError;
        (void)safeGuard.release();
        finalizeTransferError(res);
        return res;
    }

    R8EcArbitrationGuard replayGuard(
        mode_ == R8ExecutionMode::FaithfulElfReplay ? activeEc() : nullptr,
        &res.resumeError);
    if (replayGuard.acquireError() != 0) { res.error = replayGuard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = setLoopOrPage(loop);
    if (res.error == 0) {
        if (mv != 0) {
            const std::uint16_t code = static_cast<std::uint16_t>((mv - vidBase_) / vidStep_);
            res.error = bus_->writeWord(addr_, 0x21, code);
            res.rawValue = code;
            res.scaledValue = static_cast<double>(static_cast<int>(code) * vidStep_ + vidBase_);
        }
        if (res.error == 0) {
            std::uint16_t ctrl = 0;
            res.error = bus_->readWord(addr_, 0xcf, ctrl);
            if (res.error == 0) {
                const std::uint16_t nextCtrl =
                    (mv == 0 && mode_ == R8ExecutionMode::SafeHardwareWrite)
                        // Safe fix: mv == 0 clears override bit 11 instead of leaving it enabled!
                        ? static_cast<std::uint16_t>(ctrl & ~0x0800u)
                        // Non-zero mv (or FaithfulElfReplay mv==0 bug witness): sets bit 11.
                        : static_cast<std::uint16_t>(ctrl | 0x0800u);
                res.error = bus_->writeWord(addr_, 0xcf, nextCtrl);
                if (mv == 0) {
                    res.rawValue = nextCtrl;
                    res.scaledValue = 0.0;
                }
            }
        }
    }
    (void)replayGuard.release();
    (void)safeGuard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm3701::readOffset(unsigned rail) {
    R8VrmTransferResult res;
    std::uint8_t loop = 0;
    res.error = mapRailToLoop(rail, false, loop);
    if (res.error != 0 || !bus_) { if (!bus_) res.error = -EINVAL; return res; }

    if (mode_ == R8ExecutionMode::FaithfulElfReplay) {
        if (activeEc() != nullptr) {
            res.error = activeEc()->stopEc();
            if (res.error != 0) return res;
        }
        res.error = setLoopOrPage(loop);
        if (res.error == 0) {
            std::uint16_t ctrl = 0;
            res.error = bus_->readWord(addr_, 0xcf, ctrl);
            if (res.error == 0) {
                res.rawValue = ctrl;
                if ((ctrl & 0x0800u) != 0u) {
                    // Original rdoff (0x2369d0) returns 0 without calling startec()!
                    res.scaledValue = 0.0;
                    return res;
                }
                // Original bug: multiplies low byte by 5 BEFORE int8_t sign-extension!
                const std::uint8_t wrapped = static_cast<std::uint8_t>((ctrl & 0xffu) * 5u);
                res.scaledValue = static_cast<double>(static_cast<std::int8_t>(wrapped));
            }
        }
        if (activeEc() != nullptr) {
            res.resumeError = activeEc()->startEc();
            finalizeTransferError(res);
        }
        return res;
    }

    R8EcArbitrationGuard guard(activeEc(), &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.error = setLoopOrPage(loop);
    if (res.error == 0) {
        std::uint16_t ctrl = 0;
        res.error = bus_->readWord(addr_, 0xcf, ctrl);
        if (res.error == 0) {
            res.rawValue = ctrl;
            if ((ctrl & 0x0800u) != 0u) {
                res.scaledValue = 0.0;
            } else {
                // Safe fix: sign-extend int8_t BEFORE multiplying by 5 mV/LSB.
                const int signedSteps = static_cast<int>(static_cast<std::int8_t>(ctrl & 0xffu));
                res.scaledValue = static_cast<double>(signedSteps * 5);
            }
        }
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm3701::writeOffset(unsigned rail, int mv) {
    R8VrmTransferResult res;
    std::uint8_t loop = 0;
    res.error = mapRailToLoop(rail, false, loop);
    if (res.error != 0 || !bus_) { if (!bus_) res.error = -EINVAL; return res; }

    R8EcArbitrationGuard guard(activeEc(), &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = setLoopOrPage(loop);
    if (res.error == 0) {
        std::uint16_t ctrl = 0;
        res.error = bus_->readWord(addr_, 0xcf, ctrl);
        if (res.error == 0) {
            int steps = mv / 5;
            if (mode_ == R8ExecutionMode::SafeHardwareWrite) {
                steps = clampInt(steps, -128, 127);
            }
            const std::uint8_t encoded = static_cast<std::uint8_t>(static_cast<std::int8_t>(steps));
            const std::uint16_t next = static_cast<std::uint16_t>((ctrl & 0xf700u) | encoded);
            res.error = bus_->writeWord(addr_, 0xcf, next);
            res.rawValue = next;
            res.scaledValue = static_cast<double>(static_cast<int>(static_cast<std::int8_t>(encoded)) * 5);
        }
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm3701::readOcp(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 3u) { res.error = -EINVAL; return res; }
    static const std::uint8_t kOcpPages[3] = {0x52, 0x54, 0x56};
    R8EcArbitrationGuard guard(activeEc(), &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.error = setLoopOrPage(kOcpPages[rail - 1u]);
    if (res.error == 0) {
        std::uint8_t raw = 0;
        res.error = bus_->readByte(addr_, 0x64, raw);
        if (res.error == 0) {
            res.rawValue = raw;
            res.scaledValue = static_cast<double>(static_cast<int>(raw) * 4);
        }
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm3701::writeOcp(unsigned rail, double amps) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 3u) { res.error = -EINVAL; return res; }
    static const std::uint8_t kOcpPages[3] = {0x52, 0x54, 0x56};
    int code = static_cast<int>(amps * 0.25);
    if (code > 255) code = 255;
    if (mode_ == R8ExecutionMode::SafeHardwareWrite && code < 0) code = 0;
    const std::uint8_t raw = static_cast<std::uint8_t>(code & 0xff);

    R8EcArbitrationGuard guard(activeEc(), &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = setLoopOrPage(kOcpPages[rail - 1u]);
    if (res.error == 0) {
        res.error = bus_->writeByte(addr_, 0x64, raw);
        res.rawValue = raw;
        res.scaledValue = static_cast<double>(static_cast<int>(raw) * 4);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm3701::readLoadline(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 3u) { res.error = -EINVAL; return res; }
    if (rail == 2u) {
        // Intentional stub (Spec Section 6.2, 0x2326f0): rd_ll2 returns constant 1.
        res.rawValue = 1;
        res.scaledValue = 1.0;
        return res;
    }
    static const std::uint16_t kRail1[7] = {0xaa, 0x90, 0x78, 0x60, 0x50, 0x30, 0x18};
    static const std::uint16_t kRail3[7] = {0x136, 0xf8, 0xd9, 0xba, 0x7c, 0x5d, 0x3e};
    const std::uint8_t page = (rail == 1u) ? 0x51 : 0x55;
    const std::uint16_t *table = (rail == 1u) ? kRail1 : kRail3;

    R8EcArbitrationGuard guard(activeEc(), &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.error = setLoopOrPage(page);
    if (res.error == 0) {
        std::uint16_t v = 0;
        res.error = bus_->readWord(addr_, 0x02, v);
        if (res.error == 0) {
            res.rawValue = v;
            int level = 1;
            for (int i = 6; i >= 0; --i) {
                if (table[i] >= v) {
                    level = i + 1;
                    break;
                }
            }
            res.scaledValue = static_cast<double>(level);
        }
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm3701::writeLoadline(unsigned rail, int level) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 3u) { res.error = -EINVAL; return res; }
    if (rail == 2u) {
        // Intentional stub (Spec Section 6.2, 0x2326e0): wr_ll2 is a no-op.
        return res;
    }
    if (level <= 0 && mode_ == R8ExecutionMode::FaithfulElfReplay) {
        // Safely traps original missing lower-bound heap underflow (T[-1]) without UB!
        res.error = -ERANGE;
        return res;
    }
    const int clamped = clampInt(level, 1, 7);
    const std::size_t idx = static_cast<std::size_t>(clamped - 1);

    static const std::uint16_t kRail1W[7] = {0xaa, 0x90, 0x78, 0x60, 0x50, 0x30, 0x18};
    static const std::uint32_t kRail1D[7] = {0x24c3c, 0x2b672, 0x34155, 0x411ab, 0x4e200, 0x4e200, 0x4e200};
    static const std::uint16_t kRail3W[7] = {0x136, 0xf8, 0xd9, 0xba, 0x7c, 0x5d, 0x3e};
    static const std::uint32_t kRail3D[7] = {0x14295, 0x1933a, 0x1933a, 0x1933a, 0x1933a, 0x1933a, 0x1933a};

    const std::uint8_t page = (rail == 1u) ? 0x51 : 0x55;
    const std::uint16_t wval = (rail == 1u) ? kRail1W[idx] : kRail3W[idx];
    const std::uint32_t dval = (rail == 1u) ? kRail1D[idx] : kRail3D[idx];

    R8EcArbitrationGuard guard(activeEc(), &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = setLoopOrPage(page);
    if (res.error == 0) res.error = bus_->writeWord(addr_, 0x02, wval);
    if (res.error == 0) {
        const R8VrmTransferResult dRes = writeDword(0x01, dval);
        res.error = dRes.error;
    }
    res.rawValue = wval;
    res.scaledValue = static_cast<double>(clamped);
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm3701::readTelemetryReg(unsigned rail, std::uint8_t reg) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 3u) { res.error = -EINVAL; return res; }
    R8EcArbitrationGuard guard(activeEc(), &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    // Telemetry selects page directly via wrbyte(0x00, page) without switch_page_prologue.
    res.error = bus_->writeByte(addr_, 0x00, static_cast<std::uint8_t>(rail - 1u));
    if (res.error == 0) {
        std::uint16_t raw = 0;
        res.error = bus_->readWord(addr_, reg, raw);
        if (res.error == 0) res.rawValue = raw;
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm3701::getVout(unsigned rail) {
    R8VrmTransferResult res = readTelemetryReg(rail, 0x8b);
    if (res.error == 0) {
        res.scaledValue = static_cast<double>(static_cast<int>(res.rawValue) * vidStep_ + vidBase_);
    }
    return res;
}

R8VrmTransferResult R8Vrm3701::getIout(unsigned rail) {
    R8VrmTransferResult res = readTelemetryReg(rail, 0x8c);
    if (res.error == 0) {
        res.scaledValue = r8DecodeLinear11(static_cast<std::uint16_t>(res.rawValue), mode_);
    }
    return res;
}

R8VrmTransferResult R8Vrm3701::getPout(unsigned rail) {
    R8VrmTransferResult res = readTelemetryReg(rail, 0x96);
    if (res.error == 0) res.scaledValue = static_cast<double>(res.rawValue & 0x7ffu) * 0.5;
    return res;
}

R8VrmTransferResult R8Vrm3701::getTemp(unsigned rail) {
    R8VrmTransferResult res = readTelemetryReg(rail, 0x8d);
    if (res.error == 0) res.scaledValue = static_cast<double>(res.rawValue & 0x7ffu);
    return res;
}

R8VrmTransferResult R8Vrm3701::getVin(unsigned rail) {
    R8VrmTransferResult res = readTelemetryReg(rail, 0x88);
    if (res.error == 0) res.scaledValue = static_cast<double>(res.rawValue & 0x7ffu) * 32.0;
    return res;
}

R8VrmTransferResult R8Vrm3701::getIin(unsigned rail) {
    R8VrmTransferResult res = readTelemetryReg(rail, 0x89);
    if (res.error == 0) res.scaledValue = static_cast<double>(res.rawValue & 0x7ffu);
    return res;
}

R8VrmTransferResult R8Vrm3701::getPin(unsigned rail) {
    R8VrmTransferResult res = readTelemetryReg(rail, 0x97);
    if (res.error == 0) res.scaledValue = static_cast<double>(res.rawValue & 0x7ffu) * 0.5;
    return res;
}

R8VrmTransferResult R8Vrm3701::disableOcp(unsigned channel) {
    if (mode_ == R8ExecutionMode::FaithfulElfReplay) {
        // Witness for VRM_PARENT::dis_ocp() wrongly dispatching 0xe75 to vrm2308::dis_ocp1()!
        return R8Vrm2308::disableOcp(channel);
    }
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

// --- R8Vrm2825 ---

R8Vrm2825::R8Vrm2825(R8SmbusI2cTransport *bus, R8EcTransport *ec, std::uint8_t addr,
                     R8ExecutionMode mode, R8EcPortTransport *ecPortForVrmFlag)
    : bus_(bus),
      ec_(ec),
      ecPort_(ecPortForVrmFlag),
      addr_(addr),
      mode_(mode),
      iScale1_(32.0),
      iScale2_(32.0) {}

double R8Vrm2825::decodeCurrentScaleCode(unsigned code, double fallback) {
    switch (code & 0x07u) {
    case 1: return 0.03125;
    case 2: return 0.0625;
    case 3: return 0.125;
    case 4: return 0.25;
    case 5: return 0.5;
    case 6: return 1.0;
    default: return fallback;
    }
}

int R8Vrm2825::prepareEcFlag() {
    if (ecPort_) return ecPort_->clearEcVrmFlag();
    return 0;
}

int R8Vrm2825::initialize() {
    if (!bus_) return -EINVAL;
    int rc = prepareEcFlag();
    if (rc != 0) return rc;
    int resumeErr = 0;
    R8EcArbitrationGuard guard(ec_, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();

    rc = bus_->writeByte(addr_, 0x00, 0x00);
    std::uint16_t wC7 = 0;
    if (rc == 0) rc = bus_->readWord(addr_, 0xc7, wC7);
    (void)wC7;
    std::uint16_t w78 = 0;
    if (rc == 0) rc = bus_->readWord(addr_, 0x78, w78);
    if (rc == 0) {
        iScale1_ = decodeCurrentScaleCode(w78 & 0x07u, iScale1_);
        iScale2_ = decodeCurrentScaleCode((w78 >> 5) & 0x07u, iScale2_);
    }
    const int relRc = guard.release();
    return rc != 0 ? rc : relRc;
}

int R8Vrm2825::setLoopOrPage(std::uint8_t pageOrLoop) {
    if (!bus_) return -EINVAL;
    return bus_->writeByte(addr_, 0x00, pageOrLoop);
}

R8VrmTransferResult R8Vrm2825::readWord(std::uint16_t reg) {
    R8VrmTransferResult res;
    if (!bus_ || reg > 0xffu) { res.error = -EINVAL; return res; }
    std::uint16_t val = 0;
    res.error = bus_->readWord(addr_, static_cast<std::uint8_t>(reg), val);
    if (res.error == 0) res.rawValue = val;
    return res;
}

R8VrmTransferResult R8Vrm2825::writeWord(std::uint16_t reg, std::uint16_t value) {
    R8VrmTransferResult res;
    if (!bus_ || reg > 0xffu) { res.error = -EINVAL; return res; }
    res.writeAttempted = true;
    res.error = bus_->writeWord(addr_, static_cast<std::uint8_t>(reg), value);
    if (res.error == 0) res.rawValue = value;
    return res;
}

R8VrmTransferResult R8Vrm2825::readDword(std::uint16_t reg) {
    (void)reg;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm2825::writeDword(std::uint16_t reg, std::uint32_t value) {
    (void)reg;
    (void)value;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm2825::disableOcp(unsigned channel) {
    if (channel == 0u || channel == 1u) return writeOcp(1, 512.0); // VRM_PARENT::dis_ocp (0x442240)
    if (channel == 2u) return writeOcp(2, 255.0);
    if (channel == 3u) return writeOcp(3, 127.5);
    R8VrmTransferResult res;
    res.error = -EINVAL;
    return res;
}

R8VrmTransferResult R8Vrm2825::writeSvidCmd(std::uint8_t page, std::uint8_t cmd,
                                            std::uint32_t data) {
    (void)page;
    (void)cmd;
    (void)data;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm2825::readVcore(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 3u) { res.error = -EINVAL; return res; }
    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }

    res.error = bus_->writeByte(addr_, 0x00, static_cast<std::uint8_t>(rail - 1u));
    std::uint16_t w5f = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, 0x5f, w5f);
    if (res.error == 0) {
        if ((w5f & 0x0200u) != 0u) {
            std::uint16_t w21 = 0;
            res.error = bus_->readWord(addr_, 0x21, w21);
            if (res.error == 0) {
                res.rawValue = w21;
                res.scaledValue = static_cast<double>(static_cast<int>(w21) * 5);
            }
        } else {
            res.rawValue = 0;
            res.scaledValue = 0.0;
        }
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::writeVcore(unsigned rail, int mv) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 3u) { res.error = -EINVAL; return res; }
    if (mode_ == R8ExecutionMode::SafeHardwareWrite && (mv < 0 || mv / 5 > 0xffff)) {
        res.error = -EINVAL;
        return res;
    }
    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, 0x00, static_cast<std::uint8_t>(rail - 1u));
    std::uint16_t w5f = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, 0x5f, w5f);
    if (res.error == 0) {
        if (mv <= 4) {
            const std::uint16_t next5f = static_cast<std::uint16_t>(w5f & ~0x0200u);
            res.error = bus_->writeWord(addr_, 0x5f, next5f);
            res.rawValue = next5f;
            res.scaledValue = 0.0;
        } else {
            const std::uint16_t next5f = static_cast<std::uint16_t>(w5f | 0x0200u);
            const std::uint16_t code = static_cast<std::uint16_t>(mv / 5);
            res.error = bus_->writeWord(addr_, 0x5f, next5f);
            if (res.error == 0) res.error = bus_->writeWord(addr_, 0x21, code);
            res.rawValue = code;
            res.scaledValue = static_cast<double>(static_cast<int>(code) * 5);
        }
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::readOffset(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }

    res.error = bus_->writeByte(addr_, 0x00, static_cast<std::uint8_t>(rail - 1u));
    std::uint16_t w = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, 0x23, w);
    if (res.error == 0) {
        res.rawValue = w;
        if (mode_ == R8ExecutionMode::FaithfulElfReplay) {
            if ((w & 0x0300u) == 0x0300u) {
                const std::int16_t s = static_cast<std::int16_t>(w | 0xff00u);
                res.scaledValue = static_cast<double>(static_cast<int>(s) * 5);
            } else {
                res.scaledValue = static_cast<double>(static_cast<int>(w & 0xffu) * 5);
            }
        } else {
            int s = static_cast<int>(w & 0x03ffu);
            if ((s & 0x0200) != 0) s -= 0x0400; // portable 10-bit two's-complement sign extension
            res.scaledValue = static_cast<double>(s * 5);
        }
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::writeOffset(unsigned rail, int mv) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;

    // Rail 1: P3[0x03]=0x0008 -> P0[0x23]; Rail 2: P3[0x23]=0x0000 -> P1[0x23].
    res.error = bus_->writeByte(addr_, 0x00, 0x03);
    if (res.error == 0) {
        if (rail == 1u) res.error = bus_->writeWord(addr_, 0x03, 0x0008u);
        else res.error = bus_->writeWord(addr_, 0x23, 0x0000u);
    }
    if (res.error == 0) res.error = bus_->writeByte(addr_, 0x00, static_cast<std::uint8_t>(rail - 1u));
    std::uint16_t old = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, 0x23, old);
    if (res.error == 0) {
        int step = mv / 5;
        if (mode_ == R8ExecutionMode::SafeHardwareWrite) step = clampInt(step, -512, 511);
        const std::uint16_t field = static_cast<std::uint16_t>(step) & 0x03ffu;
        const std::uint16_t next = static_cast<std::uint16_t>((old & 0xfc00u) | field);
        res.error = bus_->writeWord(addr_, 0x23, next);
        res.rawValue = next;
        res.scaledValue = static_cast<double>(step * 5);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::readOcp(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 3u) { res.error = -EINVAL; return res; }
    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }

    res.error = bus_->writeByte(addr_, 0x00, static_cast<std::uint8_t>(rail - 1u));
    std::uint16_t w76 = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, 0x76, w76);
    if (res.error == 0) {
        const unsigned hi = static_cast<unsigned>((w76 >> 8) & 0xffu);
        res.rawValue = hi;
        if (rail == 1u) res.scaledValue = static_cast<double>(hi * 2u);
        else if (rail == 2u) res.scaledValue = static_cast<double>(hi);
        else res.scaledValue = static_cast<double>(hi >> 1);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::writeOcp(unsigned rail, double amps) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 3u) { res.error = -EINVAL; return res; }
    const double mult = (rail == 1u) ? 0.5 : (rail == 2u ? 1.0 : 2.0);
    int code = static_cast<int>(amps * mult);
    if (code > 255) code = 255;
    if (mode_ == R8ExecutionMode::SafeHardwareWrite && code < 0) code = 0;
    const std::uint16_t b = static_cast<std::uint16_t>(code & 0xff);

    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, 0x00, static_cast<std::uint8_t>(rail - 1u));
    std::uint16_t w76 = 0, w75 = 0, w5f = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, 0x76, w76);
    if (res.error == 0) {
        res.error = bus_->writeWord(addr_, 0x76,
            static_cast<std::uint16_t>((w76 & 0x0007u) | 0x0030u | (static_cast<unsigned>(b) << 8u)));
    }
    if (res.error == 0) res.error = bus_->readWord(addr_, 0x75, w75);
    if (res.error == 0) {
        res.error = bus_->writeWord(addr_, 0x75,
            static_cast<std::uint16_t>((w75 & 0x008fu) | 0x0070u | (static_cast<unsigned>(b) << 8u)));
    }
    if (res.error == 0) res.error = bus_->readWord(addr_, 0x5f, w5f);
    if (res.error == 0) {
        res.error = bus_->writeWord(addr_, 0x5f, static_cast<std::uint16_t>(w5f | 0x0008u));
    }
    res.rawValue = b;
    res.scaledValue = (rail == 1u) ? static_cast<double>(b * 2u)
                    : (rail == 2u ? static_cast<double>(b) : static_cast<double>(b >> 1));
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::readLoadline(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }

    res.error = bus_->writeByte(addr_, 0x00, 0x03);
    const std::uint8_t reg = (rail == 1u) ? 0x06 : 0x26;
    std::uint16_t w = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, reg, w);
    if (res.error == 0) {
        const unsigned v = static_cast<unsigned>(w & 0x7fu);
        res.rawValue = v;
        int level = 1;
        if (rail == 1u) {
            if (v <= 0x05u) level = 8;
            else if (v <= 0x0cu) level = 7;
            else if (v <= 0x13u) level = 6;
            else if (v <= 0x19u) level = 5;
            else if (v <= 0x1eu) level = 4;
            else if (v <= 0x24u) level = 3;
            else if (v < 0x2cu) level = 2;
            else level = 1;
        } else {
            if (v <= 0x0bu) level = 8;
            else if (v <= 0x17u) level = 7;
            else if (v <= 0x23u) level = 6;
            else if (v <= 0x2fu) level = 5;
            else if (v <= 0x3bu) level = 4;
            else if (v <= 0x42u) level = 3;
            else if (v < 0x4fu) level = 2;
            else level = 1;
        }
        res.scaledValue = static_cast<double>(level);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::writeLoadline(unsigned rail, int level) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    // CSWTCH.1043 (levels 1..8) for rail 1; exact rd_ll2 inverse table for rail 2 in Safe mode.
    static const std::uint8_t kRail1Lut[8] = {0x2c, 0x25, 0x1f, 0x1a, 0x14, 0x0d, 0x06, 0x00};
    static const std::uint8_t kRail2SafeLut[8] = {0x4f, 0x43, 0x3c, 0x30, 0x24, 0x18, 0x0c, 0x00};
    const bool useRail2Safe = (rail == 2u && mode_ == R8ExecutionMode::SafeHardwareWrite);
    const std::uint8_t *lut = useRail2Safe ? kRail2SafeLut : kRail1Lut;
    const int idx = (level >= 1 && level <= 8) ? (level - 1) : 0; // out-of-range defaults to level 1
    const std::uint8_t code = lut[idx];

    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, 0x00, 0x03);
    const std::uint8_t reg = (rail == 1u) ? 0x06 : 0x26;
    std::uint16_t old = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, reg, old);
    if (res.error == 0) {
        const std::uint16_t next = static_cast<std::uint16_t>((old & ~0x7fu) | code);
        res.error = bus_->writeWord(addr_, reg, next);
        res.rawValue = code;
        res.scaledValue = static_cast<double>(idx + 1);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::readVmin() {
    R8VrmTransferResult res;
    if (!bus_) { res.error = -EINVAL; return res; }
    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.error = bus_->writeByte(addr_, 0x00, 0x00);
    std::uint16_t w = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, 0x2b, w);
    if (res.error == 0) {
        res.rawValue = w & 0xffu;
        res.scaledValue = static_cast<double>((w & 0xffu) * 5u);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::writeVmin(int mv) {
    R8VrmTransferResult res;
    if (!bus_) { res.error = -EINVAL; return res; }
    if (mode_ == R8ExecutionMode::SafeHardwareWrite && mv < 0) {
        res.error = -EINVAL;
        return res;
    }
    int code = mv / 5;
    if (mode_ == R8ExecutionMode::SafeHardwareWrite) code = clampInt(code, 0, 255);
    const std::uint8_t b = static_cast<std::uint8_t>(code & 0xff);

    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, 0x00, 0x00);
    std::uint16_t old = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, 0x2b, old);
    if (res.error == 0) {
        const std::uint16_t next = static_cast<std::uint16_t>((old & 0xff00u) | b);
        res.error = bus_->writeWord(addr_, 0x2b, next);
        res.rawValue = b;
        res.scaledValue = static_cast<double>(static_cast<int>(b) * 5);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::readVmax() {
    R8VrmTransferResult res;
    if (!bus_) { res.error = -EINVAL; return res; }
    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.error = bus_->writeByte(addr_, 0x00, 0x00);
    std::uint16_t w = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, 0x24, w);
    if (res.error == 0) {
        res.rawValue = w & 0xffu;
        res.scaledValue = static_cast<double>((w & 0xffu) * 20u);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::writeVmax(int mv) {
    R8VrmTransferResult res;
    if (!bus_) { res.error = -EINVAL; return res; }
    if (mode_ == R8ExecutionMode::SafeHardwareWrite && mv < 0) {
        res.error = -EINVAL;
        return res;
    }
    int code = mv / 20;
    if (mode_ == R8ExecutionMode::SafeHardwareWrite) code = clampInt(code, 0, 255);
    const std::uint8_t b = static_cast<std::uint8_t>(code & 0xff);

    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, 0x00, 0x00);
    std::uint16_t old = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, 0x24, old);
    if (res.error == 0) {
        const std::uint16_t next = static_cast<std::uint16_t>((old & 0xff00u) | b);
        res.error = bus_->writeWord(addr_, 0x24, next);
        res.rawValue = b;
        res.scaledValue = static_cast<double>(static_cast<int>(b) * 20);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::getVout(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 3u) { res.error = -EINVAL; return res; }
    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.error = bus_->writeByte(addr_, 0x00, static_cast<std::uint8_t>(rail - 1u));
    std::uint16_t w = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, 0xa8, w);
    if (res.error == 0) {
        res.rawValue = w & 0x0fffu;
        res.scaledValue = static_cast<double>(w & 0x0fffu) * 5.0;
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::getIout(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 3u) { res.error = -EINVAL; return res; }
    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.error = bus_->writeByte(addr_, 0x00, static_cast<std::uint8_t>(rail - 1u));
    std::uint16_t w = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, 0xa9, w);
    if (res.error == 0) {
        const double scale =
            (rail == 2u && mode_ == R8ExecutionMode::SafeHardwareWrite) ? iScale2_ : iScale1_;
        res.rawValue = w & 0x07ffu;
        res.scaledValue = static_cast<double>(w & 0x07ffu) * scale;
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::getPout(unsigned rail) {
    R8VrmTransferResult iRes = getIout(rail);
    if (iRes.error != 0) return iRes;
    R8VrmTransferResult vRes = getVout(rail);
    if (vRes.error != 0) return vRes;
    R8VrmTransferResult res;
    res.scaledValue = (iRes.scaledValue * vRes.scaledValue) / 1000.0;
    return res;
}

R8VrmTransferResult R8Vrm2825::getTemp(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 3u) { res.error = -EINVAL; return res; }
    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.error = bus_->writeByte(addr_, 0x00, static_cast<std::uint8_t>(rail - 1u));
    std::uint16_t w = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, 0xaa, w);
    if (res.error == 0) {
        res.rawValue = w & 0xffu;
        res.scaledValue = static_cast<double>(w & 0xffu);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::getVin(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 3u) { res.error = -EINVAL; return res; }
    if (rail == 3u) {
        res.scaledValue = 12000.0;
        return res;
    }
    res.error = prepareEcFlag();
    if (res.error != 0) return res;
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.error = bus_->writeByte(addr_, 0x00, 0x00);
    std::uint16_t w = 0;
    if (res.error == 0) res.error = bus_->readWord(addr_, 0xa7, w);
    if (res.error == 0) {
        res.rawValue = w & 0x03ffu;
        res.scaledValue = static_cast<double>(w & 0x03ffu) * 31.25;
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2825::getIin(unsigned rail) {
    R8VrmTransferResult res;
    if (rail < 1u || rail > 3u) res.error = -EINVAL;
    return res;
}

R8VrmTransferResult R8Vrm2825::getPin(unsigned rail) {
    R8VrmTransferResult res;
    if (rail < 1u || rail > 3u) res.error = -EINVAL;
    return res;
}

// --- R8Vrm2901 ---

R8Vrm2901::R8Vrm2901(R8SmbusI2cTransport *bus, R8EcTransport *ec, bool strixHalo,
                     std::uint8_t addr, R8ExecutionMode mode)
    : bus_(bus),
      ec_(ec),
      strixHalo_(strixHalo),
      addr_(addr),
      mode_(mode),
      detectedStepMv_(5) {}

int R8Vrm2901::initialize() {
    if (!bus_) return -EINVAL;
    if (mode_ == R8ExecutionMode::FaithfulElfReplay) {
        int rc = bus_->writeByte(addr_, 0x00, 0x00);
        std::uint16_t we4 = 0;
        if (rc == 0) rc = bus_->readWord(addr_, 0xe4, we4);
        if (rc == 0) detectedStepMv_ = (((we4 >> 5) & 1u) != 0u) ? 5 : 10;
        return rc;
    }
    int resumeErr = 0;
    R8EcArbitrationGuard guard(ec_, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();
    int rc = bus_->writeByte(addr_, 0x00, 0x00);
    std::uint16_t we4 = 0;
    if (rc == 0) rc = bus_->readWord(addr_, 0xe4, we4);
    if (rc == 0) detectedStepMv_ = (((we4 >> 5) & 1u) != 0u) ? 5 : 10;
    const int relRc = guard.release();
    return rc != 0 ? rc : relRc;
}

int R8Vrm2901::setLoopOrPage(std::uint8_t pageOrLoop) {
    if (!bus_) return -EINVAL;
    return bus_->writeByte(addr_, 0x00, pageOrLoop);
}

R8VrmTransferResult R8Vrm2901::readWord(std::uint16_t reg) {
    R8VrmTransferResult res;
    if (!bus_ || reg > 0xffu) { res.error = -EINVAL; return res; }
    std::uint16_t val = 0;
    res.error = bus_->readWord(addr_, static_cast<std::uint8_t>(reg), val);
    if (res.error == 0) res.rawValue = val;
    return res;
}

R8VrmTransferResult R8Vrm2901::writeWord(std::uint16_t reg, std::uint16_t value) {
    R8VrmTransferResult res;
    if (!bus_ || reg > 0xffu) { res.error = -EINVAL; return res; }
    res.writeAttempted = true;
    res.error = bus_->writeWord(addr_, static_cast<std::uint8_t>(reg), value);
    if (res.error == 0) res.rawValue = value;
    return res;
}

R8VrmTransferResult R8Vrm2901::readDword(std::uint16_t reg) {
    (void)reg;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm2901::writeDword(std::uint16_t reg, std::uint32_t value) {
    (void)reg;
    (void)value;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm2901::disableOcp(unsigned channel) {
    (void)channel;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm2901::writeSvidCmd(std::uint8_t page, std::uint8_t cmd,
                                            std::uint32_t data) {
    (void)page;
    (void)cmd;
    (void)data;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm2901::readVcore(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 4u) { res.error = -EINVAL; return res; }

    if (mode_ == R8ExecutionMode::FaithfulElfReplay && strixHalo_ && (rail == 1u || rail == 2u)) {
        // Reproduces vrm2901::rd_vcore/rd_vcore2 early return WITHOUT startec() when (0x62 & 0x1f) != 7!
        if (ec_ != nullptr) {
            res.error = ec_->stopEc();
            if (res.error != 0) return res;
        }
        res.error = bus_->writeByte(addr_, 0x00, static_cast<std::uint8_t>(rail - 1u));
        std::uint16_t w62 = 0;
        if (res.error == 0) res.error = bus_->readWord(addr_, 0x62, w62);
        if (res.error == 0 && (w62 & 0x1fu) != 7u) {
            res.rawValue = 0;
            res.scaledValue = 0.0;
            return res; // deliberate startec() leak witness in FaithfulElfReplay
        }
        std::uint16_t w21 = 0;
        if (res.error == 0) res.error = bus_->readWord(addr_, 0x21, w21);
        if (res.error == 0) {
            res.rawValue = w21;
            res.scaledValue = static_cast<double>(245 + 5 * static_cast<int>(w21));
        }
        if (ec_ != nullptr) {
            res.resumeError = ec_->startEc();
            finalizeTransferError(res);
        }
        return res;
    }

    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.error = bus_->writeByte(addr_, 0x00, static_cast<std::uint8_t>(rail - 1u));
    if (res.error == 0) {
        if (strixHalo_) {
            bool gated = false;
            if (rail == 1u || rail == 2u) {
                std::uint16_t w62 = 0;
                res.error = bus_->readWord(addr_, 0x62, w62);
                if (res.error == 0 && (w62 & 0x1fu) != 7u) gated = true;
            }
            if (res.error == 0 && !gated) {
                std::uint16_t w21 = 0;
                res.error = bus_->readWord(addr_, 0x21, w21);
                if (res.error == 0) {
                    res.rawValue = w21;
                    res.scaledValue = static_cast<double>(245 + 5 * static_cast<int>(w21));
                }
            }
        } else {
            std::uint16_t w21 = 0;
            res.error = bus_->readWord(addr_, 0x21, w21);
            if (res.error == 0) {
                const std::uint8_t raw8 = static_cast<std::uint8_t>(w21 & 0xffu);
                res.rawValue = raw8;
                res.scaledValue = static_cast<double>(490 + 10 * static_cast<int>(raw8));
            }
        }
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


R8VrmTransferResult R8Vrm2901::writeVcore(unsigned rail, int mv) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 4u) { res.error = -EINVAL; return res; }

    const int base = strixHalo_ ? 245 : 490;
    const int step = strixHalo_ ? 5 : 10;
    if (mode_ == R8ExecutionMode::SafeHardwareWrite) {
        const int maxSteps = strixHalo_ ? 0xffff : 0xff;
        if (mv < base || (mv - base) / step > maxSteps) {
            res.error = -EINVAL;
            return res;
        }
    }

    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, 0x00, static_cast<std::uint8_t>(rail - 1u));
    if (res.error == 0 && strixHalo_) {
        std::uint16_t discarded62 = 0;
        res.error = bus_->readWord(addr_, 0x62, discarded62);
        if (res.error == 0) res.error = bus_->writeWord(addr_, 0x62, 0x5007u);
    }
    if (res.error == 0) {
        const std::uint16_t code = static_cast<std::uint16_t>((mv - base) / step);
        res.error = bus_->writeWord(addr_, 0x21, code);
        res.rawValue = code;
        res.scaledValue = static_cast<double>(base + static_cast<int>(code) * step);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


// --- R8Vrm1356Svid ---

R8Vrm1356Svid::R8Vrm1356Svid(R8SmbusI2cTransport *bus, R8EcTransport *ec,
                             std::uint8_t addr, R8EcSmbusTransport *ecSmbus)
    : bus_(bus), ec_(ec), ecSmbus_(ecSmbus), addr_(addr) {}

int R8Vrm1356Svid::setLoopOrPage(std::uint8_t pageOrLoop) {
    if (!bus_) return -EINVAL;
    return bus_->writeByte(addr_, 0x00, pageOrLoop);
}

R8VrmTransferResult R8Vrm1356Svid::readWord(std::uint16_t reg) {
    R8VrmTransferResult res;
    if (!bus_ || reg > 0xffu) { res.error = -EINVAL; return res; }
    std::uint16_t val = 0;
    res.error = bus_->readWord(addr_, static_cast<std::uint8_t>(reg), val);
    if (res.error == 0) res.rawValue = val;
    return res;
}

R8VrmTransferResult R8Vrm1356Svid::writeWord(std::uint16_t reg, std::uint16_t value) {
    R8VrmTransferResult res;
    if (!bus_ || reg > 0xffu) { res.error = -EINVAL; return res; }
    res.writeAttempted = true;
    res.error = bus_->writeWord(addr_, static_cast<std::uint8_t>(reg), value);
    if (res.error == 0) res.rawValue = value;
    return res;
}

R8VrmTransferResult R8Vrm1356Svid::readDword(std::uint16_t reg) {
    (void)reg;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm1356Svid::writeDword(std::uint16_t reg, std::uint32_t value) {
    (void)reg;
    (void)value;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm1356Svid::disableOcp(unsigned channel) {
    (void)channel;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm1356Svid::writeSvidCmd(std::uint8_t page, std::uint8_t cmd,
                                                std::uint32_t data) {
    R8VrmTransferResult res;
    if (!bus_) { res.error = -EINVAL; return res; }
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;

    // Exact vrm1356::wr_svid_cmd (0x3d0fe0) sequence:
    // 1. [0x00] = page
    // 2. 4B block [0xfd] = { data & 0xff, cmd & 0xff, page & 0xff, 0x00 }
    // 3. [0xfe] = 0x20
    // 4. [0xfe] = 0x1d
    const std::uint8_t payload[4] = {
        static_cast<std::uint8_t>(data & 0xffu),
        cmd,
        page,
        0x00
    };
    const std::uint8_t regFd = 0xfd;
    res.error = bus_->writeByte(addr_, 0x00, page);
    if (res.error == 0) {
        if (ecSmbus_) {
            res.error = ecSmbus_->writeSmbusBlock(addr_, regFd, payload, 4);
        } else {
            res.error = bus_->writeBlock(addr_, &regFd, 1, payload, 4);
        }
    }
    if (res.error == 0) res.error = bus_->writeByte(addr_, 0xfe, 0x20);
    if (res.error == 0) res.error = bus_->writeByte(addr_, 0xfe, 0x1d);
    if (res.error == 0) {
        res.rawValue = static_cast<std::uint32_t>(payload[0]) |
                       (static_cast<std::uint32_t>(payload[1]) << 8) |
                       (static_cast<std::uint32_t>(payload[2]) << 16);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}


// --- R8Vrm2206 ---

R8Vrm2206::R8Vrm2206(R8SmbusI2cTransport *bus, R8EcTransport *ec,
                     std::uint8_t addr, R8ExecutionMode mode)
    : bus_(bus),
      ec_(ec),
      addr_(addr),
      mode_(mode),
      loop_(0u),
      voutExp_(DefaultVoutExponent),
      voutModeCalibrated_(false) {}

double R8Vrm2206::decodeVoutMv(std::uint16_t raw, int voutExp) {
    // Matches vrm2206::get_v / get_v2 (0x3c0be5): LT_PMBusMath::linear11_float(exp, raw & 0x3ff) * 1000.0
    return std::ldexp(static_cast<double>(raw & 0x03ffu), voutExp) * 1000.0;
}

double R8Vrm2206::decodeVinMv(std::uint16_t raw) {
    // Matches vrm2206::get_vin (0x3c0cfc): 5-bit signed exponent + 10-bit mantissa -> linear16_float * 1000.0
    const unsigned uexp = static_cast<unsigned>((raw >> 11) & 0x1fu);
    const int exp = (uexp & 0x10u) ? (static_cast<int>(uexp) - 32) : static_cast<int>(uexp);
    return std::ldexp(static_cast<double>(raw & 0x03ffu), exp) * 1000.0;
}

int R8Vrm2206::ensureVoutModeCalibratedLocked() {
    if (voutModeCalibrated_) return 0;
    int rc = bus_->writeByte(addr_, 0x00u, 0x00u);
    if (rc != 0) return rc;
    std::uint8_t rawMode = 0;
    rc = bus_->readByte(addr_, 0x20u, rawMode);
    if (rc == -ENOTSUP) {
        voutExp_ = DefaultVoutExponent;
        voutModeCalibrated_ = true;
        return 0;
    }
    if (rc != 0) return rc;
    if (rawMode == 0x00u) {
        voutExp_ = DefaultVoutExponent;
    } else {
        voutExp_ = (rawMode & 0x10u)
                       ? (static_cast<int>(rawMode | 0xe0u) - 256)
                       : static_cast<int>(rawMode & 0x1fu);
    }
    voutModeCalibrated_ = true;
    return 0;
}

int R8Vrm2206::calibrateVoutMode() {
    if (!bus_) return -EINVAL;
    int resumeErr = 0;
    R8EcArbitrationGuard guard(ec_, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();
    int rc = bus_->writeByte(addr_, 0x00u, 0x00u);
    std::uint8_t rawMode = 0;
    if (rc == 0) rc = bus_->readByte(addr_, 0x20u, rawMode);
    if (rc == 0) {
        if (rawMode == 0x00u) {
            voutExp_ = DefaultVoutExponent;
        } else {
            voutExp_ = (rawMode & 0x10u)
                           ? (static_cast<int>(rawMode | 0xe0u) - 256)
                           : static_cast<int>(rawMode & 0x1fu);
        }
        voutModeCalibrated_ = true;
    }
    const int relRc = guard.release();
    return rc != 0 ? rc : relRc;
}

int R8Vrm2206::selectLoop(std::uint8_t loop) {
    if (loop > 1u) return -EINVAL;
    return setLoopOrPage(loop);
}

int R8Vrm2206::setLoopOrPage(std::uint8_t pageOrLoop) {
    if (!bus_ || pageOrLoop > 1u) return -EINVAL;
    int resumeErr = 0;
    R8EcArbitrationGuard guard(ec_, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();
    const int rc = bus_->writeByte(addr_, 0x00u, pageOrLoop);
    if (rc == 0) loop_ = pageOrLoop;
    const int relRc = guard.release();
    return rc != 0 ? rc : relRc;
}

R8VrmTransferResult R8Vrm2206::readByte(std::uint8_t reg) {
    R8VrmTransferResult res;
    if (!bus_) { res.error = -EINVAL; return res; }
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    std::uint8_t val = 0;
    res.error = bus_->readByte(addr_, reg, val);
    if (res.error == 0) res.rawValue = val;
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm2206::writeByte(std::uint8_t reg, std::uint8_t value) {
    R8VrmTransferResult res;
    if (!bus_) { res.error = -EINVAL; return res; }
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, reg, value);
    if (res.error == 0) {
        res.rawValue = value;
        if (reg == 0x00u) loop_ = value;
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm2206::readWord(std::uint16_t reg) {
    R8VrmTransferResult res;
    if (!bus_ || reg > 0xffu) { res.error = -EINVAL; return res; }
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }

    const std::uint8_t reg8 = static_cast<std::uint8_t>(reg);
    std::uint16_t raw = 0;

    switch (reg8) {
    case 0x8bu: // READ_VOUT ([rbx+0x160])
        res.error = ensureVoutModeCalibratedLocked();
        if (res.error == 0) res.error = bus_->writeByte(addr_, 0x00u, loop_);
        if (res.error == 0) res.error = bus_->readWord(addr_, 0x8bu, raw);
        if (res.error == 0) {
            res.rawValue = raw;
            res.scaledValue = decodeVoutMv(raw, voutExp_);
        }
        break;
    case 0x8cu: // READ_IOUT ([rbx+0x164])
        res.error = bus_->writeByte(addr_, 0x00u, loop_);
        if (res.error == 0) res.error = bus_->readWord(addr_, 0x8cu, raw);
        if (res.error == 0) {
            res.rawValue = raw;
            res.scaledValue = r8DecodeLinear11(raw, R8ExecutionMode::SafeHardwareWrite);
        }
        break;
    case 0x96u: // READ_POUT ([rbx+0x174]):
                // loop 0 = (raw & 0x3ff) * 2 W;
                // loop 1 = SafeHardwareWrite:
                //            - (raw & 0xf800) == 0x1800 -> ASP2206 fixed +3 header on 0.5 W/LSB
                //              register ((raw & 0x3ff) * 0.5 W; e.g. 0x1821 -> 16.5 W, 0x181C -> 14.0 W);
                //            - (raw & 0xf800) == 0x0000 -> 1/16 W fixed-point ((raw & 0x7ff) / 16.0 W);
                //            - otherwise standard PMBus Linear11 W (e.g. negative-exponent 0xF050 -> 20 W).
                //          FaithfulElfReplay:
                //            - exact ELF Linear11 W (0x3bac10: 0x1821 -> 264.0 W, 0x181C -> 224.0 W).
        res.error = bus_->writeByte(addr_, 0x00u, loop_);
        if (res.error == 0) res.error = bus_->readWord(addr_, 0x96u, raw);
        if (res.error == 0) {
            res.rawValue = raw;
            if (loop_ == 0u) {
                res.scaledValue = static_cast<double>((raw & 0x03ffu) * 2u);
            } else if (mode_ == R8ExecutionMode::SafeHardwareWrite && loop_ == 1u) {
                if ((raw & 0xf800u) == 0x1800u) {
                    res.scaledValue = static_cast<double>(raw & 0x03ffu) * 0.5;
                } else if ((raw & 0xf800u) == 0x0000u) {
                    res.scaledValue = static_cast<double>(raw & 0x07ffu) / 16.0;
                } else {
                    res.scaledValue = r8DecodeLinear11(raw, R8ExecutionMode::SafeHardwareWrite);
                }
            } else {
                res.scaledValue = r8DecodeLinear11(raw, R8ExecutionMode::SafeHardwareWrite);
            }
        }
        break;
    case 0x8du: // READ_TEMPERATURE_1 ([rbx+0x168])
        res.error = bus_->writeByte(addr_, 0x00u, loop_);
        if (res.error == 0) res.error = bus_->readWord(addr_, 0x8du, raw);
        if (res.error == 0) {
            res.rawValue = raw;
            res.scaledValue = r8DecodeLinear11(raw, R8ExecutionMode::SafeHardwareWrite);
        }
        break;
    case 0x88u: // READ_VIN ([rbx+0x158], always page 0)
        res.error = bus_->writeByte(addr_, 0x00u, 0x00u);
        if (res.error == 0) res.error = bus_->readWord(addr_, 0x88u, raw);
        if (res.error == 0) {
            res.rawValue = raw;
            res.scaledValue = decodeVinMv(raw);
        }
        break;
    case 0x8eu: // MPS MP2857 MFR_READ_IIN_EST (ELF [rbx+0x1cc], page 0):
                // SafeHardwareWrite: standard PMBus Linear11 (0xffff -> 0.0; e.g. 0xe8a3 -> 20.375 A)
                // FaithfulElfReplay: exact ELF raw & 0x7ff (strips Linear11 exponent)
        res.error = bus_->writeByte(addr_, 0x00u, 0x00u);
        if (res.error == 0) res.error = bus_->readWord(addr_, 0x8eu, raw);
        if (res.error == 0) {
            res.rawValue = raw;
            if (mode_ == R8ExecutionMode::SafeHardwareWrite) {
                res.scaledValue = (raw == 0xffffu)
                                      ? 0.0
                                      : r8DecodeLinear11(raw, R8ExecutionMode::SafeHardwareWrite);
            } else {
                res.scaledValue = static_cast<double>(raw & 0x07ffu);
            }
        }
        break;
    case 0x89u: // Input Current READ_IIN (virtual VrmReg::kTelemetryIin, page 0):
                // SafeHardwareWrite: prefer MP2857 MFR_READ_IIN_EST (0x8e) Linear11 first,
                //   falling back to standard PMBus 0x89 ONLY if 0x8e returns -ENOTSUP, 0x0000, or 0xffff.
                // FaithfulElfReplay: prefer ELF [rbx+0x1cc]=0x8e, fallback 0x89 if 0 (raw & 0x7ff).
        res.error = bus_->writeByte(addr_, 0x00u, 0x00u);
        if (mode_ == R8ExecutionMode::SafeHardwareWrite) {
            if (res.error == 0) {
                const int rcEst = bus_->readWord(addr_, 0x8eu, raw);
                if (rcEst == 0 && raw != 0x0000u && raw != 0xffffu) {
                    res.rawValue = raw;
                    res.scaledValue = r8DecodeLinear11(raw, R8ExecutionMode::SafeHardwareWrite);
                } else if (rcEst == -ENOTSUP ||
                           (rcEst == 0 && (raw == 0x0000u || raw == 0xffffu))) {
                    std::uint16_t rawStd = 0;
                    res.error = bus_->readWord(addr_, 0x89u, rawStd);
                    if (res.error == 0) {
                        res.rawValue = rawStd;
                        res.scaledValue = (rawStd == 0xffffu)
                                              ? 0.0
                                              : r8DecodeLinear11(rawStd, R8ExecutionMode::SafeHardwareWrite);
                    }
                } else {
                    res.error = rcEst;
                }
            }
        } else {
            if (res.error == 0) res.error = bus_->readWord(addr_, 0x8eu, raw);
            if (res.error == 0 && raw == 0u) {
                std::uint16_t rawStd = 0;
                if (bus_->readWord(addr_, 0x89u, rawStd) == 0) raw = rawStd;
            }
            if (res.error == 0) {
                res.rawValue = raw;
                res.scaledValue = static_cast<double>(raw & 0x07ffu);
            }
        }
        break;
    case 0x93u: // MPS MP2857 MFR_READ_PIN_EST (ELF [rbx+0x1ce], page 0):
                // SafeHardwareWrite: standard PMBus Linear11 (0xffff -> 0.0; e.g. 0x181f -> 248.0 W)
                // FaithfulElfReplay: exact ELF raw & 0x7ff (strips Linear11 exponent)
        res.error = bus_->writeByte(addr_, 0x00u, 0x00u);
        if (res.error == 0) res.error = bus_->readWord(addr_, 0x93u, raw);
        if (res.error == 0) {
            res.rawValue = raw;
            if (mode_ == R8ExecutionMode::SafeHardwareWrite) {
                res.scaledValue = (raw == 0xffffu)
                                      ? 0.0
                                      : r8DecodeLinear11(raw, R8ExecutionMode::SafeHardwareWrite);
            } else {
                res.scaledValue = static_cast<double>(raw & 0x07ffu);
            }
        }
        break;
    case 0x97u: // Input Power READ_PIN (virtual VrmReg::kTelemetryPin, page 0):
                // SafeHardwareWrite: prefer MP2857 MFR_READ_PIN_EST (0x93) Linear11 first,
                //   falling back to standard PMBus 0x97 ONLY if 0x93 returns -ENOTSUP, 0x0000, or 0xffff.
                // FaithfulElfReplay: prefer ELF [rbx+0x1ce]=0x93, fallback 0x97 if 0 (raw & 0x7ff).
        res.error = bus_->writeByte(addr_, 0x00u, 0x00u);
        if (mode_ == R8ExecutionMode::SafeHardwareWrite) {
            if (res.error == 0) {
                const int rcEst = bus_->readWord(addr_, 0x93u, raw);
                if (rcEst == 0 && raw != 0x0000u && raw != 0xffffu) {
                    res.rawValue = raw;
                    res.scaledValue = r8DecodeLinear11(raw, R8ExecutionMode::SafeHardwareWrite);
                } else if (rcEst == -ENOTSUP ||
                           (rcEst == 0 && (raw == 0x0000u || raw == 0xffffu))) {
                    std::uint16_t rawStd = 0;
                    res.error = bus_->readWord(addr_, 0x97u, rawStd);
                    if (res.error == 0) {
                        res.rawValue = rawStd;
                        res.scaledValue = (rawStd == 0xffffu)
                                              ? 0.0
                                              : r8DecodeLinear11(rawStd, R8ExecutionMode::SafeHardwareWrite);
                    }
                } else {
                    res.error = rcEst;
                }
            }
        } else {
            if (res.error == 0) res.error = bus_->readWord(addr_, 0x93u, raw);
            if (res.error == 0 && raw == 0u) {
                std::uint16_t rawStd = 0;
                if (bus_->readWord(addr_, 0x97u, rawStd) == 0) raw = rawStd;
            }
            if (res.error == 0) {
                res.rawValue = raw;
                res.scaledValue = static_cast<double>(raw & 0x07ffu);
            }
        }
        break;
    default:
        res.error = bus_->readWord(addr_, reg8, raw);
        if (res.error == 0) res.rawValue = raw;
        break;
    }

    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm2206::writeWord(std::uint16_t reg, std::uint16_t value) {
    R8VrmTransferResult res;
    if (!bus_ || reg > 0xffu) { res.error = -EINVAL; return res; }
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeWord(addr_, static_cast<std::uint8_t>(reg), value);
    if (res.error == 0) res.rawValue = value;
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm2206::readDword(std::uint16_t reg) {
    (void)reg;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm2206::writeDword(std::uint16_t reg, std::uint32_t value) {
    (void)reg;
    (void)value;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm2206::disableOcp(unsigned channel) {
    R8VrmTransferResult res;
    if (!bus_) { res.error = -EINVAL; return res; }
    if (channel != 0u && channel != 1u) {
        res.error = -EINVAL;
        return res;
    }
    // Exact vrm2206::dis_ocp1 (0x3c0900):
    // PAGE=0 -> [0xc3] |= 0x0002; PAGE=2 -> [0x02]=0xffff, [0x09] |= 0xff00.
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    std::uint16_t c3 = 0;
    std::uint16_t r09 = 0;
    res.error = bus_->writeByte(addr_, 0x00u, 0x00u);
    if (res.error == 0) res.error = bus_->readWord(addr_, 0xc3u, c3);
    if (res.error == 0) res.error = bus_->writeWord(addr_, 0xc3u, static_cast<std::uint16_t>(c3 | 0x0002u));
    if (res.error == 0) res.error = bus_->writeByte(addr_, 0x00u, 0x02u);
    if (res.error == 0) res.error = bus_->writeWord(addr_, 0x02u, 0xffffu);
    if (res.error == 0) res.error = bus_->readWord(addr_, 0x09u, r09);
    if (res.error == 0) {
        const std::uint16_t next09 = static_cast<std::uint16_t>(r09 | 0xff00u);
        res.error = bus_->writeWord(addr_, 0x09u, next09);
        if (res.error == 0) res.rawValue = next09;
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm2206::writeSvidCmd(std::uint8_t page, std::uint8_t cmd,
                                            std::uint32_t data) {
    (void)page;
    (void)cmd;
    (void)data;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm2206::getVout(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    loop_ = static_cast<std::uint8_t>(rail - 1u);
    return readWord(0x8bu);
}

R8VrmTransferResult R8Vrm2206::getIout(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    loop_ = static_cast<std::uint8_t>(rail - 1u);
    return readWord(0x8cu);
}

R8VrmTransferResult R8Vrm2206::getPout(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    loop_ = static_cast<std::uint8_t>(rail - 1u);
    return readWord(0x96u);
}

R8VrmTransferResult R8Vrm2206::getTemp(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    loop_ = static_cast<std::uint8_t>(rail - 1u);
    return readWord(0x8du);
}

R8VrmTransferResult R8Vrm2206::getVin(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    return readWord(0x88u);
}

R8VrmTransferResult R8Vrm2206::getIin(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    return readWord(mode_ == R8ExecutionMode::FaithfulElfReplay ? 0x8eu : 0x89u);
}

R8VrmTransferResult R8Vrm2206::getPin(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    return readWord(mode_ == R8ExecutionMode::FaithfulElfReplay ? 0x93u : 0x97u);
}

R8VrmTransferResult R8Vrm2206::readVcore(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    const std::uint8_t page = static_cast<std::uint8_t>(rail - 1u);
    std::uint16_t raw = 0;
    res.error = bus_->writeByte(addr_, 0x00u, page);
    if (res.error == 0) {
        loop_ = page;
        res.error = bus_->readWord(addr_, 0x21u, raw);
    }
    if (res.error == 0) {
        res.rawValue = raw;
        res.scaledValue = static_cast<double>(raw) * 5.0 + 245.0;
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm2206::readOcp(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    std::uint16_t raw = 0;
    res.error = bus_->writeByte(addr_, 0x00u, 0x02u);
    if (res.error == 0) {
        res.error = bus_->readWord(addr_, rail == 1u ? 0x09u : 0x19u, raw);
    }
    if (res.error == 0) {
        const unsigned hi = static_cast<unsigned>((raw >> 8) & 0xffu);
        res.rawValue = hi;
        res.scaledValue = static_cast<double>(rail == 1u ? (hi * 8u) : (hi * 2u));
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

// --- R8Vrm152c (Infineon XDPE152C4, 0x05f0, default 0xbe) & R8Vrm1528 (XDPE15284, 0x05f8, default 0xbc) ---

R8Vrm152c::R8Vrm152c(R8SmbusI2cTransport *bus, R8EcTransport *ec,
                     std::uint8_t addr, R8ExecutionMode mode,
                     R8EcSmbusTransport *ecSmbus)
    : bus_(bus),
      ec_(ec),
      ecSmbus_(ecSmbus ? ecSmbus : dynamic_cast<R8EcSmbusTransport *>(bus)),
      addr_(addr),
      mode_(mode),
      loop_(0u),
      voutExp_(DefaultVoutExponent),
      voutModeCalibrated_(false) {}

double R8Vrm152c::decodeLinear16Mv(std::uint16_t raw, int voutExp) {
    // Full 16-bit unsigned Linear16 (NO & 0x3ff mask!). Default exp=-9 -> 1.953125 mV/LSB.
    return std::ldexp(static_cast<double>(raw), voutExp) * 1000.0;
}

int R8Vrm152c::readSmbusBlockHelper(std::uint8_t cmd, std::uint8_t *out, std::size_t len) {
    if (ecSmbus_) {
        return ecSmbus_->readSmbusBlock(addr_, cmd, out, len);
    }
    return bus_->readBlock(addr_, &cmd, 1u, out, len);
}

int R8Vrm152c::writeSmbusBlockHelper(std::uint8_t cmd, const std::uint8_t *data, std::size_t len) {
    if (ecSmbus_) {
        return ecSmbus_->writeSmbusBlock(addr_, cmd, data, len);
    }
    return bus_->writeBlock(addr_, &cmd, 1u, data, len);
}

void R8Vrm152c::vcoreGridForRail(unsigned rail, int &baseMv, int &stepMv) const {
    (void)rail;
    baseMv = 500;
    stepMv = 10;
}

const std::uint16_t *R8Vrm152c::loadlineThresholdsForRail(unsigned rail) const {
    // ELF CSWTCH.1581 @ 0x1648628 (VCore L1..L7 bounds -> write words 0xc88c..0xc815, L8=0xc800)
    // and FIVRA (page 1) thresholds from w790_vrm152c.h.
    static const std::uint16_t kVcoreBounds[7] = {
        0xc88bu, 0xc86bu, 0xc85du, 0xc84cu, 0xc83fu, 0xc829u, 0xc814u
    };
    static const std::uint16_t kFivraBounds[7] = {
        0xc87fu, 0xc858u, 0xc849u, 0xc83au, 0xc82au, 0xc81bu, 0xc80cu
    };
    return (rail == 2u) ? kFivraBounds : kVcoreBounds;
}

const std::uint8_t *R8Vrm152c::f2PatchForRail(unsigned rail) const {
    static const std::uint8_t kVcoreF2[4] = {0x96u, 0xbdu, 0x5fu, 0x77u};
    static const std::uint8_t kFivraF2[4] = {0x8cu, 0x6eu, 0x82u, 0x88u};
    return (rail == 2u) ? kFivraF2 : kVcoreF2;
}

int R8Vrm152c::ensureVoutModeCalibratedLocked() {
    if (voutModeCalibrated_) return 0;
    int rc = bus_->writeByte(addr_, 0x00u, 0x00u);
    if (rc != 0) return rc;
    std::uint8_t rawMode = 0;
    rc = bus_->readByte(addr_, 0x20u, rawMode);
    if (rc == -ENOTSUP) {
        voutExp_ = DefaultVoutExponent;
        voutModeCalibrated_ = true;
        return 0;
    }
    if (rc != 0) return rc;
    if ((rawMode & 0xe0u) == 0x00u && rawMode != 0x00u) {
        const int exp = (rawMode & 0x10u)
                            ? (static_cast<int>(rawMode | 0xe0u) - 256)
                            : static_cast<int>(rawMode & 0x1fu);
        voutExp_ = (exp >= -16 && exp <= 0) ? exp : DefaultVoutExponent;
    } else {
        voutExp_ = DefaultVoutExponent;
    }
    voutModeCalibrated_ = true;
    return 0;
}

int R8Vrm152c::calibrateVoutMode() {
    if (!bus_) return -EINVAL;
    int resumeErr = 0;
    R8EcArbitrationGuard guard(ec_, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();
    voutModeCalibrated_ = false;
    const int rc = ensureVoutModeCalibratedLocked();
    const int relRc = guard.release();
    return rc != 0 ? rc : relRc;
}

int R8Vrm152c::selectLoop(std::uint8_t loop) {
    if (loop > 1u) return -EINVAL;
    return setLoopOrPage(loop);
}

int R8Vrm152c::setLoopOrPage(std::uint8_t pageOrLoop) {
    if (!bus_ || pageOrLoop > 1u) return -EINVAL;
    int resumeErr = 0;
    R8EcArbitrationGuard guard(ec_, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();
    const int rc = bus_->writeByte(addr_, 0x00u, pageOrLoop);
    if (rc == 0) loop_ = pageOrLoop;
    const int relRc = guard.release();
    return rc != 0 ? rc : relRc;
}

R8VrmTransferResult R8Vrm152c::readByte(std::uint8_t reg) {
    R8VrmTransferResult res;
    if (!bus_) { res.error = -EINVAL; return res; }
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    std::uint8_t val = 0;
    res.error = bus_->readByte(addr_, reg, val);
    if (res.error == 0) res.rawValue = val;
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::writeByte(std::uint8_t reg, std::uint8_t value) {
    R8VrmTransferResult res;
    if (!bus_) { res.error = -EINVAL; return res; }
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, reg, value);
    if (res.error == 0) {
        res.rawValue = value;
        if (reg == 0x00u) loop_ = value;
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::readWord(std::uint16_t reg) {
    R8VrmTransferResult res;
    if (!bus_ || reg > 0xffu) { res.error = -EINVAL; return res; }
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }

    const std::uint8_t reg8 = static_cast<std::uint8_t>(reg);
    std::uint16_t raw = 0;

    switch (reg8) {
    case 0x8bu: // READ_VOUT: full 16-bit unsigned Linear16 (default exp=-9 -> 1.953125 mV/LSB)
        res.error = ensureVoutModeCalibratedLocked();
        if (res.error == 0) res.error = bus_->writeByte(addr_, 0x00u, loop_);
        if (res.error == 0) res.error = bus_->readWord(addr_, 0x8bu, raw);
        if (res.error == 0) {
            res.rawValue = raw;
            res.scaledValue = decodeLinear16Mv(raw, voutExp_);
        }
        break;
    case 0x8cu: // READ_IOUT: Linear11 A
    case 0x96u: // READ_POUT: Linear11 W
    case 0x8du: // READ_TEMPERATURE_1: Linear11 C
    case 0x89u: // READ_IIN: Linear11 A
    case 0x97u: // READ_PIN: Linear11 W
        res.error = bus_->writeByte(addr_, 0x00u, loop_);
        if (res.error == 0) res.error = bus_->readWord(addr_, reg8, raw);
        if (res.error == 0) {
            res.rawValue = raw;
            res.scaledValue = r8DecodeLinear11(raw, R8ExecutionMode::SafeHardwareWrite);
        }
        break;
    case 0x88u: // READ_VIN: Linear11 V -> SafeHardwareWrite converts to mV (*1000), Replay keeps V
        res.error = bus_->writeByte(addr_, 0x00u, loop_);
        if (res.error == 0) res.error = bus_->readWord(addr_, 0x88u, raw);
        if (res.error == 0) {
            res.rawValue = raw;
            const double volts = r8DecodeLinear11(raw, R8ExecutionMode::SafeHardwareWrite);
            res.scaledValue = (mode_ == R8ExecutionMode::SafeHardwareWrite)
                                  ? (volts * 1000.0)
                                  : volts;
        }
        break;
    default:
        res.error = bus_->readWord(addr_, reg8, raw);
        if (res.error == 0) res.rawValue = raw;
        break;
    }

    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::writeWord(std::uint16_t reg, std::uint16_t value) {
    R8VrmTransferResult res;
    if (!bus_ || reg > 0xffu) { res.error = -EINVAL; return res; }
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeWord(addr_, static_cast<std::uint8_t>(reg), value);
    if (res.error == 0) res.rawValue = value;
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::readDword(std::uint16_t reg) {
    (void)reg;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm152c::writeDword(std::uint16_t reg, std::uint32_t value) {
    (void)reg;
    (void)value;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm152c::disableOcp(unsigned channel) {
    R8VrmTransferResult res;
    if (!bus_ || channel > 2u) { res.error = -EINVAL; return res; }
    const std::uint8_t page = (channel == 2u) ? 1u : 0u;
    // Exact vrm152c::dis_ocp1 (0x3c2540):
    // 0x46=0x0bff, 0x4a=0x0bff, 0x47=0x3f, 0x5b=0x0bff, 0x5d=0x0bff, 0x5c=0x3f.
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, 0x00u, page);
    if (res.error == 0) {
        loop_ = page;
        res.error = bus_->writeWord(addr_, 0x46u, 0x0bffu);
    }
    if (res.error == 0) res.error = bus_->writeWord(addr_, 0x4au, 0x0bffu);
    if (res.error == 0) res.error = bus_->writeByte(addr_, 0x47u, 0x3fu);
    if (res.error == 0) res.error = bus_->writeWord(addr_, 0x5bu, 0x0bffu);
    if (res.error == 0) res.error = bus_->writeWord(addr_, 0x5du, 0x0bffu);
    if (res.error == 0) res.error = bus_->writeByte(addr_, 0x5cu, 0x3fu);
    if (res.error == 0) res.rawValue = 0x0bffu;
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::writeSvidCmd(std::uint8_t page, std::uint8_t cmd,
                                            std::uint32_t data) {
    (void)page;
    (void)cmd;
    (void)data;
    R8VrmTransferResult res;
    res.error = -ENOTSUP;
    return res;
}

R8VrmTransferResult R8Vrm152c::getVout(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    loop_ = static_cast<std::uint8_t>(rail - 1u);
    return readWord(0x8bu);
}

R8VrmTransferResult R8Vrm152c::getIout(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    loop_ = static_cast<std::uint8_t>(rail - 1u);
    return readWord(0x8cu);
}

R8VrmTransferResult R8Vrm152c::getPout(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    loop_ = static_cast<std::uint8_t>(rail - 1u);
    return readWord(0x96u);
}

R8VrmTransferResult R8Vrm152c::getTemp(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    loop_ = static_cast<std::uint8_t>(rail - 1u);
    return readWord(0x8du);
}

R8VrmTransferResult R8Vrm152c::getVin(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    loop_ = static_cast<std::uint8_t>(rail - 1u);
    return readWord(0x88u);
}

R8VrmTransferResult R8Vrm152c::getIin(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    loop_ = static_cast<std::uint8_t>(rail - 1u);
    return readWord(0x89u);
}

R8VrmTransferResult R8Vrm152c::getPin(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    loop_ = static_cast<std::uint8_t>(rail - 1u);
    return readWord(0x97u);
}

R8VrmTransferResult R8Vrm152c::readVcore(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    int baseMv = 500;
    int stepMv = 10;
    vcoreGridForRail(rail, baseMv, stepMv);
    const std::uint8_t page = static_cast<std::uint8_t>(rail - 1u);
    const std::uint8_t query[4] = {0x00u, 0x00u, 0x00u, 0x20u};
    std::uint8_t reply[4] = {0x00u, 0x00u, 0x00u, 0x00u};

    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.error = bus_->writeByte(addr_, 0x00u, page);
    if (res.error == 0) {
        loop_ = page;
        res.error = writeSmbusBlockHelper(0xcdu, query, 4u);
    }
    if (res.error == 0) {
        res.error = readSmbusBlockHelper(0xcdu, reply, 4u);
    }
    if (res.error == 0) {
        const unsigned code = static_cast<unsigned>(reply[2]) |
                              ((static_cast<unsigned>(reply[3]) & 0x0fu) << 8);
        res.rawValue = code;
        res.scaledValue = (code == 0u)
                              ? 0.0
                              : static_cast<double>(baseMv + static_cast<int>(code - 1u) * stepMv);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::writeVcore(unsigned rail, int mv) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    int baseMv = 500;
    int stepMv = 10;
    vcoreGridForRail(rail, baseMv, stepMv);
    const int maxMv = baseMv + 254 * stepMv;
    if (mv != 0 && (mv < baseMv || mv > maxMv)) {
        res.error = -ERANGE;
        return res;
    }
    const unsigned code = (mv == 0) ? 0u : static_cast<unsigned>((mv - baseMv) / stepMv + 1);
    const std::uint8_t page = static_cast<std::uint8_t>(rail - 1u);
    const std::uint8_t payload[4] = {
        0x01u,
        0x00u,
        static_cast<std::uint8_t>(code & 0xffu),
        static_cast<std::uint8_t>(code != 0u ? 0x20u : 0x00u)
    };

    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, 0x00u, page);
    if (res.error == 0) {
        loop_ = page;
        res.error = writeSmbusBlockHelper(0xcdu, payload, 4u);
    }
    if (res.error == 0) {
        res.rawValue = code;
        res.scaledValue = (code == 0u)
                              ? 0.0
                              : static_cast<double>(baseMv + static_cast<int>(code - 1u) * stepMv);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::readOffset(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    const std::uint8_t page = static_cast<std::uint8_t>(rail - 1u);
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    std::uint16_t raw = 0;
    res.error = ensureVoutModeCalibratedLocked();
    if (res.error == 0) res.error = bus_->writeByte(addr_, 0x00u, page);
    if (res.error == 0) {
        loop_ = page;
        res.error = bus_->readWord(addr_, 0x23u, raw);
    }
    if (res.error == 0) {
        res.rawValue = raw;
        const std::int16_t sraw = static_cast<std::int16_t>(raw);
        res.scaledValue = std::ldexp(static_cast<double>(sraw), voutExp_) * 1000.0;
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::writeOffset(unsigned rail, int mv) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    if (mv < -1000 || mv > 1000) { res.error = -ERANGE; return res; }
    const std::uint8_t page = static_cast<std::uint8_t>(rail - 1u);
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = ensureVoutModeCalibratedLocked();
    if (res.error == 0) {
        const double lsbMv = std::ldexp(1.0, voutExp_) * 1000.0;
        const double scaled = static_cast<double>(mv) / lsbMv;
        const int steps = static_cast<int>(mv >= 0 ? std::floor(scaled + 0.5)
                                                   : std::ceil(scaled - 0.5));
        const std::uint16_t raw = static_cast<std::uint16_t>(static_cast<std::int16_t>(steps));
        res.error = bus_->writeByte(addr_, 0x00u, page);
        if (res.error == 0) {
            loop_ = page;
            res.error = bus_->writeWord(addr_, 0x23u, raw);
        }
        if (res.error == 0) {
            res.rawValue = raw;
            res.scaledValue = static_cast<double>(steps) * lsbMv;
        }
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::readLoadline(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    const std::uint8_t page = static_cast<std::uint8_t>(rail - 1u);
    const std::uint16_t *bounds = loadlineThresholdsForRail(rail);
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    std::uint16_t raw = 0;
    res.error = bus_->writeByte(addr_, 0x00u, page);
    if (res.error == 0) {
        loop_ = page;
        res.error = bus_->readWord(addr_, 0x28u, raw);
    }
    if (res.error == 0) {
        int level = 1;
        for (int i = 0; i < 7; ++i) {
            if (raw > bounds[i]) break;
            ++level;
        }
        res.rawValue = raw;
        res.scaledValue = static_cast<double>(level);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::writeLoadline(unsigned rail, int level) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    if (level < 1 || level > 8) { res.error = -ERANGE; return res; }
    const std::uint8_t page = static_cast<std::uint8_t>(rail - 1u);
    const std::uint16_t *bounds = loadlineThresholdsForRail(rail);
    const std::uint16_t llWord = (level == 8)
                                     ? static_cast<std::uint16_t>(0xc800u)
                                     : static_cast<std::uint16_t>(bounds[level - 1] + 1u);
    const std::uint8_t *f2Patch = f2PatchForRail(rail);

    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, 0x00u, page);
    if (res.error == 0) {
        loop_ = page;
        if (f2Patch != nullptr) {
            std::uint8_t f2Buf[20];
            std::memset(f2Buf, 0, sizeof(f2Buf));
            const int f2Rd = readSmbusBlockHelper(0xf2u, f2Buf, sizeof(f2Buf));
            if (f2Rd == 0) {
                for (std::size_t i = 0; i < 4u; ++i) {
                    f2Buf[10u + i] = f2Patch[i];
                }
                res.error = writeSmbusBlockHelper(0xf2u, f2Buf, sizeof(f2Buf));
            } else if (f2Rd != -EINVAL && f2Rd != -ENOTSUP) {
                res.error = f2Rd;
            }
        }
    }
    if (res.error == 0) {
        res.error = bus_->writeWord(addr_, 0x28u, llWord);
    }
    if (res.error == 0) {
        res.rawValue = llWord;
        res.scaledValue = static_cast<double>(level);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::readOcp(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    const std::uint8_t page = static_cast<std::uint8_t>(rail - 1u);
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    std::uint16_t raw = 0;
    res.error = bus_->writeByte(addr_, 0x00u, page);
    if (res.error == 0) {
        loop_ = page;
        res.error = bus_->readWord(addr_, 0x46u, raw);
    }
    if (res.error == 0) {
        const unsigned val = static_cast<unsigned>(raw & 0x0fffu);
        res.rawValue = val;
        res.scaledValue = static_cast<double>(val);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::writeOcp(unsigned rail, double amps) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    if (!std::isfinite(amps) || amps < 0.0) { res.error = -ERANGE; return res; }
    int clamped = static_cast<int>(std::floor(amps + 0.5));
    if (clamped > 3071) clamped = 3071;
    const std::uint8_t page = static_cast<std::uint8_t>(rail - 1u);

    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, 0x00u, page);
    if (res.error == 0) {
        loop_ = page;
        res.error = bus_->writeWord(addr_, 0x46u, static_cast<std::uint16_t>(clamped));
    }
    if (res.error == 0) {
        res.rawValue = static_cast<std::uint32_t>(clamped);
        res.scaledValue = static_cast<double>(clamped);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::readVmin(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    const std::uint8_t page = static_cast<std::uint8_t>(rail - 1u);
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    std::uint16_t raw = 0;
    res.error = ensureVoutModeCalibratedLocked();
    if (res.error == 0) res.error = bus_->writeByte(addr_, 0x00u, page);
    if (res.error == 0) {
        loop_ = page;
        res.error = bus_->readWord(addr_, 0x2bu, raw);
    }
    if (res.error == 0) {
        res.rawValue = raw;
        res.scaledValue = decodeLinear16Mv(raw, voutExp_);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::writeVmin(unsigned rail, int mv) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    if (mv < 0 || mv > 5000) { res.error = -ERANGE; return res; }
    const std::uint8_t page = static_cast<std::uint8_t>(rail - 1u);
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = ensureVoutModeCalibratedLocked();
    if (res.error == 0) {
        const double lsbMv = std::ldexp(1.0, voutExp_) * 1000.0;
        const std::uint16_t raw = static_cast<std::uint16_t>(
            std::floor(static_cast<double>(mv) / lsbMv + 0.5));
        res.error = bus_->writeByte(addr_, 0x00u, page);
        if (res.error == 0) {
            loop_ = page;
            res.error = bus_->writeWord(addr_, 0x2bu, raw);
        }
        if (res.error == 0) {
            res.rawValue = raw;
            res.scaledValue = decodeLinear16Mv(raw, voutExp_);
        }
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::readVmax(unsigned rail) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    const std::uint8_t page = static_cast<std::uint8_t>(rail - 1u);
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    std::uint16_t raw = 0;
    res.error = ensureVoutModeCalibratedLocked();
    if (res.error == 0) res.error = bus_->writeByte(addr_, 0x00u, page);
    if (res.error == 0) {
        loop_ = page;
        res.error = bus_->readWord(addr_, 0x24u, raw);
    }
    if (res.error == 0) {
        res.rawValue = raw;
        res.scaledValue = decodeLinear16Mv(raw, voutExp_);
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8VrmTransferResult R8Vrm152c::writeVmax(unsigned rail, int mv) {
    R8VrmTransferResult res;
    if (!bus_ || rail < 1u || rail > 2u) { res.error = -EINVAL; return res; }
    if (mv < 0 || mv > 5000) { res.error = -ERANGE; return res; }
    const std::uint8_t page = static_cast<std::uint8_t>(rail - 1u);
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = ensureVoutModeCalibratedLocked();
    if (res.error == 0) {
        const double lsbMv = std::ldexp(1.0, voutExp_) * 1000.0;
        const std::uint16_t raw = static_cast<std::uint16_t>(
            std::floor(static_cast<double>(mv) / lsbMv + 0.5));
        res.error = bus_->writeByte(addr_, 0x00u, page);
        if (res.error == 0) {
            loop_ = page;
            res.error = bus_->writeWord(addr_, 0x24u, raw);
        }
        if (res.error == 0) {
            res.rawValue = raw;
            res.scaledValue = decodeLinear16Mv(raw, voutExp_);
        }
    }
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

R8Vrm1528::R8Vrm1528(R8SmbusI2cTransport *bus, R8EcTransport *ec,
                     std::uint8_t addr, R8ExecutionMode mode,
                     R8EcSmbusTransport *ecSmbus)
    : R8Vrm152c(bus, ec, addr, mode, ecSmbus) {}

void R8Vrm1528::vcoreGridForRail(unsigned rail, int &baseMv, int &stepMv) const {
    if (rail == 1u) {
        // FAON_1.0v_In (page 0): base 250 mV, 5 mV/step
        baseMv = 250;
        stepMv = 5;
    } else {
        // EHV_1.8v_In (page 1): base 500 mV, 10 mV/step
        baseMv = 500;
        stepMv = 10;
    }
}

const std::uint16_t *R8Vrm1528::loadlineThresholdsForRail(unsigned rail) const {
    (void)rail;
    // W790 FAON/EHV thresholds from w790_vrm1528.h -> write words 0xc99a..0xc83d, L8=0xc800.
    static const std::uint16_t kFaonEhvBounds[7] = {
        0xc999u, 0xc972u, 0xc932u, 0xc8f5u, 0xc8b7u, 0xc87au, 0xc83cu
    };
    return kFaonEhvBounds;
}

const std::uint8_t *R8Vrm1528::f2PatchForRail(unsigned rail) const {
    static const std::uint8_t kFaonF2[4] = {0x60u, 0x70u, 0x60u, 0xaau};
    return (rail == 1u) ? kFaonF2 : nullptr;
}

R8VrmTransferResult R8Vrm1528::disableOcp(unsigned channel) {
    R8VrmTransferResult res;
    if (!bus_ || channel > 2u) { res.error = -EINVAL; return res; }
    const std::uint8_t page = (channel == 2u) ? 1u : 0u;
    // Exact vrm1528::dis_ocp1 (0x3c3690): writes 0x46 = 0x0bff.
    R8EcArbitrationGuard guard(ec_, &res.resumeError);
    if (guard.acquireError() != 0) { res.error = guard.acquireError(); return res; }
    res.writeAttempted = true;
    res.error = bus_->writeByte(addr_, 0x00u, page);
    if (res.error == 0) {
        loop_ = page;
        res.error = bus_->writeWord(addr_, 0x46u, 0x0bffu);
    }
    if (res.error == 0) res.rawValue = 0x0bffu;
    (void)guard.release();
    finalizeTransferError(res);
    return res;
}

// --- checkVrm & R8VrmFactory ---

R8VrmCheckResult checkVrm(R8EcTransport &ec, R8SmbusI2cTransport &ecSmbus,
                          const R8VrmProbeContext &ctx,
                          R8EcPortTransport *ecPortForVrmFlag) {
    R8VrmCheckResult out;

    // Strix Halo branch (0x44bab0..0x44bb3e): "Pro WS" + EC-SMB 0x42 -> 0x18 (vrm2825).
    // On 0x42 miss, release EC and fall through to MANGO/VZEDC & subsequent probes (matching ELF).
    if (ctx.isStrixHalo) {
        if (ctx.motherboardProduct.find("Pro WS") == std::string::npos) {
            return out;
        }
        R8EcArbitrationGuard guard(&ec, &out.resumeError);
        if (guard.acquireError() != 0) {
            out.error = guard.acquireError();
            out.probeStatus = R8BusProbeStatus::BusError;
            return out;
        }
        R8BusStatus diag;
        out.probeStatus = ecSmbus.probeAddress(0x42, &diag);
        const int relRc = guard.release();
        if (out.probeStatus == R8BusProbeStatus::BusError) {
            out.error = diag.error != 0 ? diag.error : -EIO;
            return out;
        }
        if (out.probeStatus == R8BusProbeStatus::Hit) {
            out.vrmCode = 0x18;
            out.typeId = R8VrmFactory::TypeVrm2825;
            out.family = R8VrmFamily::Vrm2825;
            if (relRc != 0) out.error = relRc;
            return out;
        }
        if (relRc != 0) {
            out.error = relRc;
            return out;
        }
    }

    // MANGO / VZEDC exclusion (checkvrm() 0x54baec..0x54bb6c): always return 0.
    if (ctx.motherboardProduct.find("MANGO") != std::string::npos ||
        ctx.motherboardProduct.find("VZEDC") != std::string::npos) {
        out.vrmCode = 0;
        return out;
    }

    auto probeWithBusError = [&](std::uint8_t addr, R8BusProbeStatus &stOut) -> bool {
        R8BusStatus diag;
        stOut = ecSmbus.probeAddress(addr, &diag);
        out.probeStatus = stOut;
        if (stOut == R8BusProbeStatus::BusError) {
            out.error = diag.error != 0 ? diag.error : -EIO;
            return false;
        }
        return true;
    };

    auto probeCommonLegacyAddrs = [&]() -> bool {
        R8BusProbeStatus st = R8BusProbeStatus::Miss;
        if (!probeWithBusError(0x80, st)) return true;
        if (st == R8BusProbeStatus::Hit) { out.vrmCode = 0x09; return true; }
        if (!probeWithBusError(0xb0, st)) return true;
        if (st == R8BusProbeStatus::Hit) { out.vrmCode = 0x09; return true; }
        if (!probeWithBusError(0xb4, st)) return true;
        if (st == R8BusProbeStatus::Hit) { out.vrmCode = 0x0a; return true; }
        if (!probeWithBusError(0x86, st)) return true;
        if (st == R8BusProbeStatus::Hit) {
            std::uint8_t b99[1] = {0};
            const std::uint8_t cmd99 = 0x99;
            if (ecSmbus.writeByte(0x86, 0x00, 0x00) == 0 &&
                ecSmbus.readBlock(0x86, &cmd99, 1, b99, 1) == 0 && b99[0] == 0x02u) {
                out.vrmCode = 0x0e;
                out.typeId = R8VrmFactory::TypeVrm2206;
                out.family = R8VrmFamily::Vrm2206;
                return true;
            }
        }
        if (!probeWithBusError(0x88, st)) return true;
        if (st == R8BusProbeStatus::Hit) { out.vrmCode = 0x12; return true; }
        if (!probeWithBusError(0x84, st)) return true;
        if (st == R8BusProbeStatus::Hit) { out.vrmCode = 0x12; return true; }
        if (!probeWithBusError(0xc2, st)) return true;
        if (st == R8BusProbeStatus::Hit) {
            std::uint8_t bad[4] = {0, 0, 0, 0};
            const std::uint8_t cmdAd = 0xad;
            if (ecSmbus.readBlock(0xc2, &cmdAd, 1, bad, 4) == 0 &&
                bad[0] == 0x00u && bad[1] == 0x8au && bad[2] == 0xd2u && bad[3] == 0x49u) {
                out.vrmCode = 0x0d;
                return true;
            }
        }
        return false;
    };

    const bool amdPath = ctx.isAmd || ctx.isStrixHalo;
    if (amdPath) {
        if (probeCommonLegacyAddrs()) return out;
    } else if (ctx.isGnrSp) {
        R8BusProbeStatus st = R8BusProbeStatus::Miss;
        if (!probeWithBusError(0xa0, st)) return out;
        if (st == R8BusProbeStatus::Hit) {
            out.vrmCode = 0x14;
            return out;
        }
    }

    // 0x40 probe: Nova Lake (0x15/0x16/0x17) or Arrow Lake (0x13).
    {
        R8BusProbeStatus st = R8BusProbeStatus::Miss;
        if (!probeWithBusError(0x40, st)) return out;
        if (st == R8BusProbeStatus::Hit) {
            if (ctx.isNvl) {
                if (ecPortForVrmFlag) {
                    out.error = ecPortForVrmFlag->clearEcVrmFlag();
                    if (out.error != 0) return out;
                }
                R8EcArbitrationGuard guard(&ec, &out.resumeError);
                if (guard.acquireError() != 0) {
                    out.error = guard.acquireError();
                    return out;
                }
                out.error = ecSmbus.writeByte(0x40, 0x00, 0x00);
                if (out.error == 0) out.error = ecSmbus.readWord(0x40, 0x99, out.mfrId);
                const int relRc = guard.release();
                if (out.error == 0 && relRc != 0) out.error = relRc;
                if (out.error != 0) return out;

                if (out.mfrId == 0x2502u) {
                    out.vrmCode = 0x16;
                    out.typeId = R8VrmFactory::TypeVrm2902;
                    out.family = R8VrmFamily::Unknown;
                } else if (out.mfrId == 0x5254u || out.mfrId == 0x5452u || out.mfrId == 0x5202u) {
                    out.vrmCode = 0x17;
                    // Disambiguate EC-SMB vrm3701(0) (0x0e76) from NVL-I2C vrm3701(3) (0x0e75)
                    // so createByTypeId(chk.typeId, deps) matches createByVrmCode(chk.vrmCode, deps).
                    out.typeId = R8VrmFactory::TypeVrm3701Ec;
                    out.family = R8VrmFamily::Vrm3701;
                } else {
                    out.vrmCode = 0x15;
                    out.typeId = R8VrmFactory::TypeVrm1356;
                    out.family = R8VrmFamily::Vrm1356;
                }
                return out;
            }
            std::uint8_t adBuf[2] = {0, 0};
            const std::uint8_t cmdAd = 0xad;
            if (ecSmbus.readBlock(0x40, &cmdAd, 1, adBuf, 2) == 0 &&
                adBuf[1] >= 0x96u && adBuf[1] <= 0x99u) {
                out.vrmCode = 0x13;
                return out;
            }
        }
    }

    // W790 (0xbe -> 0x0f) & non-AMD legacy probes (0x09/0x0a/0x0e/0x12/0x0d/0x0b).
    {
        R8BusProbeStatus st = R8BusProbeStatus::Miss;
        if (!probeWithBusError(0xbe, st)) return out;
        if (st == R8BusProbeStatus::Hit) {
            R8EcArbitrationGuard guard(&ec, &out.resumeError);
            if (guard.acquireError() != 0) {
                out.error = guard.acquireError();
                return out;
            }
            std::uint8_t adBuf[2] = {0u, 0u};
            const std::uint8_t cmdAd = 0xad;
            auto *ecSmbConcrete = dynamic_cast<R8EcSmbusTransport *>(&ecSmbus);
            int rdRc = ecSmbus.writeByte(0xbe, 0x00, 0x00);
            if (rdRc == 0) {
                rdRc = ecSmbConcrete
                           ? ecSmbConcrete->readSmbusBlock(0xbe, cmdAd, adBuf, 2u)
                           : ecSmbus.readBlock(0xbe, &cmdAd, 1u, adBuf, 2u);
            }
            const int relRc = guard.release();
            if (relRc != 0) {
                out.error = relRc;
                return out;
            }
            if (rdRc == 0 &&
                (adBuf[0] == 0x8cu ||
                 (adBuf[0] >= 0x01u && adBuf[0] <= 0x04u && adBuf[1] == 0x8cu))) {
                out.vrmCode = 0x0f;
                out.typeId = R8VrmFactory::TypeVrm152c;
                out.family = R8VrmFamily::Vrm152c;
                return out;
            }
        }
    }
    if (!amdPath) {
        if (probeCommonLegacyAddrs()) return out;
    }
    {
        R8BusProbeStatus st = R8BusProbeStatus::Miss;
        if (!probeWithBusError(0xc0, st)) return out;
        if (st == R8BusProbeStatus::Hit) {
            out.vrmCode = 0x0b;
            return out;
        }
    }
    return out;
}

std::unique_ptr<R8VrmController> R8VrmFactory::createByTypeId(
    std::uint16_t typeId, const R8VrmFactoryDeps &deps) {
    switch (typeId) {
    case TypeVrm3701NvlI2c:
        if (!deps.nvlI2c) return std::unique_ptr<R8VrmController>();
        return std::unique_ptr<R8VrmController>(
            new R8Vrm3701(R8Vrm2308BusMode::NvlI2c, deps.nvlI2c, nullptr, 0x40, deps.mode));
    case TypeVrm3701Ec:
        if (!deps.ecSmbus) return std::unique_ptr<R8VrmController>();
        return std::unique_ptr<R8VrmController>(
            new R8Vrm3701(R8Vrm2308BusMode::Ec, deps.ecSmbus, deps.ec, 0x40, deps.mode));
    case TypeVrm2825:
        if (!deps.ecSmbus) return std::unique_ptr<R8VrmController>();
        return std::unique_ptr<R8VrmController>(
            new R8Vrm2825(deps.ecSmbus, deps.ec, 0x42, deps.mode, deps.ecPort));
    case TypeVrm2901:
        if (!deps.ecSmbus) return std::unique_ptr<R8VrmController>();
        return std::unique_ptr<R8VrmController>(
            new R8Vrm2901(deps.ecSmbus, deps.ec, deps.isStrixHalo,
                          deps.isStrixHalo ? 0x48 : 0x40, deps.mode));
    case TypeVrm2308:
        if (!deps.ecSmbus) return std::unique_ptr<R8VrmController>();
        return std::unique_ptr<R8VrmController>(
            new R8Vrm2308(R8Vrm2308BusMode::Ec, deps.ecSmbus, deps.ec, 0x80, deps.mode));
    case TypeVrm1356:
        if (!deps.ecSmbus) return std::unique_ptr<R8VrmController>();
        return std::unique_ptr<R8VrmController>(
            new R8Vrm1356Svid(deps.ecSmbus, deps.ec, 0x40, deps.ecSmbusConcrete));
    case TypeVrm152c:
        if (!deps.ecSmbus) return std::unique_ptr<R8VrmController>();
        return std::unique_ptr<R8VrmController>(
            new R8Vrm152c(deps.ecSmbus, deps.ec, R8Vrm152c::DefaultAddress,
                          deps.mode, deps.ecSmbusConcrete));
    case TypeVrm1528:
        if (!deps.ecSmbus) return std::unique_ptr<R8VrmController>();
        return std::unique_ptr<R8VrmController>(
            new R8Vrm1528(deps.ecSmbus, deps.ec, R8Vrm1528::DefaultAddress1528,
                          deps.mode, deps.ecSmbusConcrete));
    case TypeVrm2206:
        if (!deps.ecSmbus) return std::unique_ptr<R8VrmController>();
        return std::unique_ptr<R8VrmController>(
            new R8Vrm2206(deps.ecSmbus, deps.ec, R8Vrm2206::DefaultAddress, deps.mode));
    default:
        return std::unique_ptr<R8VrmController>();
    }
}

std::unique_ptr<R8VrmController> R8VrmFactory::createByVrmCode(
    std::uint8_t vrmCode, const R8VrmFactoryDeps &deps) {
    switch (vrmCode) {
    case 0x0e: return createByTypeId(TypeVrm2206, deps);
    case 0x0f: return createByTypeId(TypeVrm152c, deps);
    case 0x10: return createByTypeId(TypeVrm1528, deps);
    case 0x15: return createByTypeId(TypeVrm1356, deps);
    case 0x17: return createByTypeId(TypeVrm3701Ec, deps);
    case 0x18: return createByTypeId(TypeVrm2825, deps);
    default: return std::unique_ptr<R8VrmController>();
    }
}

// ===========================================================================
// 6. R8DynamicFreqController
// ===========================================================================

R8DynamicFreqController::R8DynamicFreqController(R8LowLevelBus &bus,
                                                 const R8DynamicFreqConfig &config)
    : bus_(bus), config_(config), mmio_(bus, config.mchbarBase, 0x10000) {}

int R8DynamicFreqController::pollMchbarMailboxDone(unsigned *pollsOut) {
    if (pollsOut) *pollsOut = 0;
    if (config_.maxMailboxPolls == 0) return -EINVAL;
    for (unsigned p = 0; p < config_.maxMailboxPolls; ++p) {
        std::uint32_t st = 0;
        const int rc = mmio_.read32(R8DynamicFreqConfig::RegMailboxInterface, st);
        if (rc != 0) return rc;
        if (pollsOut) ++(*pollsOut);
        if ((st & 0x80000000u) == 0u) return 0;
        if (p + 1u < config_.maxMailboxPolls) {
            const int drc = bus_.clock().delayUs(config_.mailboxPollDelayUs);
            if (drc != 0) return drc;
        }
    }
    return -ETIMEDOUT;
}

int R8DynamicFreqController::getDynamicFreq(std::uint8_t &outPoint, unsigned *pollsOut) {
    outPoint = 0;
    if (pollsOut) *pollsOut = 0;
    if (config_.mchbarBase == 0) return -EINVAL;

    int rc = mmio_.write32(R8DynamicFreqConfig::RegMailboxInterface,
                           R8DynamicFreqConfig::CmdGetDynamicFreq);
    if (rc != 0) return rc;

    rc = pollMchbarMailboxDone(pollsOut);
    if (rc != 0) {
        if (rc == -ETIMEDOUT && config_.mode == R8ExecutionMode::FaithfulElfReplay) {
            // Original GET_DYNAMIC_FREQ (0x241f00) falls through after 200 polls.
        } else {
            return rc;
        }
    }

    std::uint32_t data = 0;
    rc = mmio_.read32(R8DynamicFreqConfig::RegMailboxData, data);
    if (rc != 0) return rc;
    outPoint = static_cast<std::uint8_t>(data & 0xffu);
    return 0;
}

int R8DynamicFreqController::setDynamicFreq(std::uint8_t point, unsigned *pollsOut) {
    if (pollsOut) *pollsOut = 0;
    if (config_.mchbarBase == 0) return -EINVAL;

    int rc = mmio_.write32(R8DynamicFreqConfig::RegMailboxData, static_cast<std::uint32_t>(point));
    if (rc != 0) return rc;
    rc = mmio_.write32(R8DynamicFreqConfig::RegMailboxInterface,
                       R8DynamicFreqConfig::CmdSetDynamicFreq);
    if (rc != 0) return rc;

    if (config_.mode == R8ExecutionMode::SafeHardwareWrite) {
        return pollMchbarMailboxDone(pollsOut);
    }
    return 0;
}

int R8DynamicFreqController::readMemTimingWithSagvGuard(
    std::uint8_t reg, std::uint8_t target, int shift, std::uint64_t mask,
    std::uint32_t &outValue, R8SagvReadTrace *trace) {
    outValue = 0;
    R8SagvReadTrace localTrace;
    if (shift < 0 || shift >= 32 || config_.mchbarBase == 0 || config_.maxOcMailboxPolls == 0) {
        if (trace) *trace = localTrace;
        return -EINVAL;
    }

    std::uint8_t curPt = 0;
    int rc = getDynamicFreq(curPt, &localTrace.mailboxPolls);
    if (rc != 0) {
        if (trace) *trace = localTrace;
        return rc;
    }
    localTrace.initialSagvPoint = curPt;
    localTrace.requestedSagvPoint = static_cast<std::uint8_t>(target >> 5);

    if (localTrace.requestedSagvPoint == curPt) {
        localTrace.alternateSagvPoint =
            (curPt == 3u) ? static_cast<std::uint8_t>(1u)
                          : static_cast<std::uint8_t>(curPt + 1u);
        rc = setDynamicFreq(localTrace.alternateSagvPoint);
        if (rc != 0) {
            if (trace) *trace = localTrace;
            return rc;
        }
        localTrace.sagvSwitched = true;
    }

    // Issue MSR 0x150 OC mailbox command (0x8000001e | (reg << 8) | (target << 16)).
    const std::uint32_t edx =
        0x8000001eu |
        (static_cast<std::uint32_t>(reg) << 8) |
        (static_cast<std::uint32_t>(target) << 16);
    rc = bus_.msrWrite(config_.cpu, R8DynamicFreqConfig::MsrOcMailbox,
                       static_cast<std::uint64_t>(edx) << 32);

    std::uint64_t msrVal = 0;
    if (rc == 0) {
        bool ready = false;
        for (unsigned p = 0; p < config_.maxOcMailboxPolls; ++p) {
            rc = bus_.msrRead(config_.cpu, R8DynamicFreqConfig::MsrOcMailbox, msrVal);
            if (rc != 0) break;
            ++localTrace.ocMailboxPolls;
            if ((msrVal & (1ULL << 63)) == 0ULL) {
                ready = true;
                break;
            }
            if (p + 1u < config_.maxOcMailboxPolls) {
                rc = bus_.clock().delayUs(config_.ocMailboxPollDelayUs);
                if (rc != 0) break;
            }
        }
        if (rc == 0 && !ready) rc = -ETIMEDOUT;
        if (rc == 0) {
            // R8 (0x24e792): performs one final Rdmsr(0x150) after poll exit before extracting eax.
            rc = bus_.msrRead(config_.cpu, R8DynamicFreqConfig::MsrOcMailbox, msrVal);
        }
    }

    // ALWAYS restore original SAGV point if switched, even on MSR failure/timeout!
    if (localTrace.sagvSwitched) {
        const int restoreRc = setDynamicFreq(curPt);
        localTrace.restoreError = restoreRc;
        localTrace.sagvRestored = (restoreRc == 0);
        if (rc == 0 && restoreRc != 0) rc = restoreRc;
    }

    if (rc == 0) {
        localTrace.rawMailboxEax = static_cast<std::uint32_t>(msrVal & 0xffffffffULL);
        outValue = static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(localTrace.rawMailboxEax) & mask) >> shift);
    }
    if (trace) *trace = localTrace;
    return rc;
}

int R8DynamicFreqController::getSaPllStatus(R8SaPllStatus &out) {
    out = R8SaPllStatus{};
    if (config_.mchbarBase == 0) return -EINVAL;
    std::uint64_t raw = 0;
    const int rc = mmio_.read64(R8DynamicFreqConfig::RegSaPllStatus, raw);
    if (rc != 0) return rc;
    out.rawValue = raw;
    out.rawNguRatio = static_cast<std::uint8_t>((raw >> 56) & 0xffu);
    out.effectiveNguRatio =
        (out.rawNguRatio == 0u) ? R8DynamicFreqConfig::SaPllNguZeroFallback : out.rawNguRatio;
    out.midField = static_cast<std::uint8_t>((static_cast<std::uint32_t>(raw) >> 24) & 0xffu);
    return 0;
}

// ===========================================================================
// 7. Offline Board Panel Action Registry (r8BusVrmActions)
// ===========================================================================

namespace {

using capture_json::Json;
using capture_json::check;

class CaptureClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        return 0;
    }
private:
    std::uint64_t now_ = 0;
};

class CaptureBus final : public R8LowLevelBus {
public:
    std::map<std::uint64_t, std::uint64_t> mem;
    std::map<std::uint64_t, std::vector<std::uint64_t>> memSeq;
    std::map<std::uint64_t, std::size_t> memSeqIdx;
    std::map<std::uint16_t, std::uint32_t> io;
    std::map<std::uint16_t, std::vector<std::uint32_t>> ioSeq;
    std::map<std::uint16_t, std::size_t> ioSeqIdx;
    std::map<std::uint64_t, std::uint32_t> pci;
    std::map<std::uint32_t, std::vector<std::uint64_t>> msrSeq;
    std::map<std::uint32_t, std::size_t> msrSeqIdx;
    std::map<std::uint32_t, std::uint64_t> msr;

    // Optional simulated banked EC RAM responder for port 0x66/0x62 captures.
    bool simulateEcPorts = false;
    std::uint8_t ecBank = 0;
    std::uint8_t ecCmd = 0;
    std::uint8_t ecPhase = 0;
    std::uint8_t ecReg = 0;
    std::uint8_t ecPendingData = 0;
    bool ecObf = false;
    std::map<std::uint16_t, std::uint8_t> ecRam; // key = (bank << 8) | reg
    std::vector<std::uint8_t> ecStatusScript;
    std::size_t ecStatusIdx = 0;
    std::vector<std::uint8_t> ecReadReplyBytes;
    unsigned ecWriteCount = 0;

    static std::uint64_t pciKey(unsigned b, unsigned d, unsigned f, std::uint16_t off) {
        return (static_cast<std::uint64_t>(b) << 24) |
               (static_cast<std::uint64_t>(d) << 16) |
               (static_cast<std::uint64_t>(f) << 12) | off;
    }

    int checkpoint() const override { return 0; }

    int ioRead(std::uint16_t port, int width, std::uint32_t &out) override {
        (void)width;
        out = 0;
        if (simulateEcPorts && (port == 0x66 || port == 0x62)) {
            if (port == 0x66) {
                out = ecObf ? 0x01u : 0x00u;
                return 0;
            }
            out = ecPendingData;
            ecObf = false;
            return 0;
        }
        auto seqIt = ioSeq.find(port);
        if (seqIt != ioSeq.end() && !seqIt->second.empty()) {
            std::size_t &idx = ioSeqIdx[port];
            out = seqIt->second[idx < seqIt->second.size() ? idx++ : seqIt->second.size() - 1u];
            return 0;
        }
        auto it = io.find(port);
        if (it != io.end()) out = it->second;
        return 0;
    }

    int ioWrite(std::uint16_t port, int width, std::uint32_t value) override {
        (void)width;
        if (simulateEcPorts && (port == 0x66 || port == 0x62)) {
            const std::uint8_t b = static_cast<std::uint8_t>(value & 0xffu);
            if (port == 0x66) {
                ecCmd = b;
                ecPhase = 1;
                return 0;
            }
            if (ecCmd == kEcCmdRead && ecPhase == 1) {
                ecReg = b;
                const std::uint16_t k = static_cast<std::uint16_t>((static_cast<std::uint16_t>(ecBank) << 8) | ecReg);
                if (ecBank == 0 && ecReg == kEcMbSts && !ecStatusScript.empty()) {
                    ecPendingData = ecStatusScript[ecStatusIdx < ecStatusScript.size()
                                                       ? ecStatusIdx++
                                                       : ecStatusScript.size() - 1u];
                } else {
                    auto it = ecRam.find(k);
                    ecPendingData = (it != ecRam.end()) ? it->second : 0u;
                }
                ecObf = true;
                ecPhase = 0;
                return 0;
            }
            if (ecCmd == kEcCmdWrite && ecPhase == 1) {
                ecReg = b;
                ecPhase = 2;
                return 0;
            }
            if (ecCmd == kEcCmdWrite && ecPhase == 2) {
                if (ecReg == kEcRegBankSelect) {
                    ecBank = b;
                } else {
                    const std::uint16_t k = static_cast<std::uint16_t>((static_cast<std::uint16_t>(ecBank) << 8) | ecReg);
                    ecRam[k] = b;
                    ++ecWriteCount;
                    if (ecBank == 0 && ecReg == kEcMbCmd &&
                        (b == kEcOpRdSmbByte || b == kEcOpRdSmbWord || b == kEcOpRdSmbBlock || b == kEcOpRdI2c)) {
                        for (std::size_t i = 0; i < ecReadReplyBytes.size() && i < kEcMbMaxPayload; ++i) {
                            ecRam[static_cast<std::uint16_t>(kEcMbData0 + i)] = ecReadReplyBytes[i];
                        }
                    }
                }
                ecPhase = 0;
                return 0;
            }
            return 0;
        }
        io[port] = value;
        return 0;
    }

    int ecRead(std::uint8_t index, std::uint8_t &out) override {
        (void)index;
        out = 0;
        return -ENOTSUP;
    }

    int ecWrite(std::uint8_t index, std::uint8_t value) override {
        (void)index;
        (void)value;
        return -ENOTSUP;
    }

    int memRead(std::uint64_t phys, int width, std::uint64_t &out) override {
        (void)width;
        out = 0;
        auto seqIt = memSeq.find(phys);
        if (seqIt != memSeq.end() && !seqIt->second.empty()) {
            std::size_t &idx = memSeqIdx[phys];
            out = seqIt->second[idx < seqIt->second.size() ? idx++ : seqIt->second.size() - 1u];
            return 0;
        }
        auto it = mem.find(phys);
        if (it != mem.end()) out = it->second;
        return 0;
    }

    int memWrite(std::uint64_t phys, int width, std::uint64_t value) override {
        (void)width;
        mem[phys] = value;
        return 0;
    }

    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int width, std::uint32_t &out) override {
        (void)width;
        out = 0;
        auto it = pci.find(pciKey(bus, dev, fn, off));
        if (it != pci.end()) out = it->second;
        return 0;
    }

    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int width, std::uint32_t value) override {
        (void)width;
        pci[pciKey(bus, dev, fn, off)] = value;
        return 0;
    }

    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        (void)cpu;
        out = 0;
        auto seqIt = msrSeq.find(reg);
        if (seqIt != msrSeq.end() && !seqIt->second.empty()) {
            std::size_t &idx = msrSeqIdx[reg];
            out = seqIt->second[idx < seqIt->second.size() ? idx++ : seqIt->second.size() - 1u];
            return 0;
        }
        auto it = msr.find(reg);
        if (it != msr.end()) out = it->second;
        return 0;
    }

    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        (void)cpu;
        msr[reg] = value;
        return 0;
    }

    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) override {
        (void)cpu;
        (void)leaf;
        (void)subleaf;
        return CpuIdReply{};
    }

    R8Clock &clock() override { return clock_; }

private:
    CaptureClock clock_;
};

std::uint64_t parseHex64(const Json &v) {
    check(v.kind == Json::String && v.text.size() >= 3 && v.text.size() <= 18 &&
              v.text.compare(0, 2, "0x") == 0,
          "Expected 0x-prefixed hex integer");
    std::uint64_t out = 0;
    for (std::size_t i = 2; i < v.text.size(); ++i) {
        const unsigned d = capture_json::hexDigit(v.text[i]);
        check(d < 16u, "Invalid hex digit");
        out = (out << 4) | d;
    }
    return out;
}

R8ExecutionMode parseExecutionMode(const Json &inputs) {
    if (!inputs.has("mode")) return R8ExecutionMode::SafeHardwareWrite;
    const Json &m = inputs.at("mode");
    if (capture_json::equals(m, Json::String, "safe")) return R8ExecutionMode::SafeHardwareWrite;
    if (capture_json::equals(m, Json::String, "replay")) return R8ExecutionMode::FaithfulElfReplay;
    check(false, "Expected mode 'safe' or 'replay'");
    return R8ExecutionMode::SafeHardwareWrite;
}

void addField(BoardPanelResult &r, const std::string &id, const std::string &label,
              const std::string &raw, const std::string &display) {
    r.fields.emplace_back(id, label, raw, display);
}

void decodeR8EcI2cCapture(const Json &inputs, BoardPanelResult &r,
                          const std::map<std::string, std::string> *overrides) {
    check(!overrides || overrides->empty(), "r8-ec-i2c-transport is read-only");
    const R8ExecutionMode mode = parseExecutionMode(inputs);
    const std::uint8_t addr = static_cast<std::uint8_t>(capture_json::uint(inputs.at("addr"), 255));
    const std::uint8_t reg = static_cast<std::uint8_t>(capture_json::uint(inputs.at("reg"), 255));
    const auto &statusArr = inputs.at("status");
    const auto &payloadArr = inputs.at("payload");
    check(statusArr.kind == Json::Array && !statusArr.items.empty() && statusArr.items.size() <= 128,
          "Invalid EC status array");
    check(payloadArr.kind == Json::Array && !payloadArr.items.empty() && payloadArr.items.size() <= 32,
          "Invalid EC I2C payload array");

    CaptureBus bus;
    bus.simulateEcPorts = true;
    for (const auto &s : statusArr.items) {
        bus.ecStatusScript.push_back(static_cast<std::uint8_t>(capture_json::uint(s, 255)));
    }
    for (std::size_t i = 0; i < payloadArr.items.size(); ++i) {
        bus.ecReadReplyBytes.push_back(
            static_cast<std::uint8_t>(capture_json::uint(payloadArr.items[i], 255)));
    }

    R8EcPortConfig cfg;
    cfg.mode = mode;
    R8EcPortTransport ec(bus, cfg);
    std::vector<std::uint8_t> out(payloadArr.items.size(), 0);
    R8EcMailboxDiag diag;
    int resumeErr = 0;
    int rc = 0;
    {
        R8EcArbitrationGuard outer(&ec, &resumeErr);
        R8EcArbitrationGuard inner(&ec, &resumeErr);
        rc = ec.readEcI2cWithDiag(addr, reg, out.data(), out.size(), &diag);
    }

    r.panel = "r8_ec_i2c_transport";
    std::ostringstream hexOut;
    for (std::size_t i = 0; i < out.size(); ++i) {
        static const char hex[] = "0123456789abcdef";
        hexOut << hex[out[i] >> 4] << hex[out[i] & 0xf];
    }
    addField(r, "mode", "Execution mode", mode == R8ExecutionMode::SafeHardwareWrite ? "safe" : "replay",
             mode == R8ExecutionMode::SafeHardwareWrite ? "SafeHardwareWrite" : "FaithfulElfReplay");
    addField(r, "rc", "Rd_EC_I2C_Cmd status", std::to_string(rc), rc == 0 ? "ok" : "error");
    addField(r, "launches_polls", "Launches / polls",
             std::to_string(diag.launches) + "/" + std::to_string(diag.polls),
             diag.poll51Reissued ? "poll-51-reissued" : (diag.fellThroughOnTimeout ? "timeout-fallthrough" : "bounded"));
    addField(r, "ec_arb_writes", "Nested stopec / startec writes",
             std::to_string(ec.stopWriteCount()) + "/" + std::to_string(ec.startWriteCount()),
             ec.stopDepth() == 0 ? "balanced" : "leaked");
    addField(r, "payload", "Read payload bytes", hexOut.str(), std::to_string(out.size()) + " bytes");
    r.detail = "Decoded R8.2b banked EC port and Rd_EC_I2C_Cmd (0x31) capture.";
}

void decodeR8NvlI2cCapture(const Json &inputs, BoardPanelResult &r,
                           const std::map<std::string, std::string> *overrides) {
    check(!overrides || overrides->empty(), "r8-nvl-i2c-master is read-only");
    const R8ExecutionMode mode = parseExecutionMode(inputs);
    const std::uint64_t mmioBase =
        inputs.has("mmio_base") ? parseHex64(inputs.at("mmio_base")) : R8NvlI2cMasterConfig::DefaultMmioBase;
    const std::uint8_t addr = static_cast<std::uint8_t>(capture_json::uint(inputs.at("addr"), 255));
    const std::uint8_t cmd = static_cast<std::uint8_t>(capture_json::uint(inputs.at("cmd"), 255));
    const std::uint32_t icStatus = static_cast<std::uint32_t>(parseHex64(inputs.at("ic_status")));
    const std::uint32_t rawIntr = static_cast<std::uint32_t>(parseHex64(inputs.at("raw_intr")));
    const std::uint32_t abrtSrc = static_cast<std::uint32_t>(parseHex64(inputs.at("abrt_src")));
    const std::uint8_t rxByte = static_cast<std::uint8_t>(capture_json::uint(inputs.at("rx_byte"), 255));

    CaptureBus bus;
    bus.mem[mmioBase + kDwIcStatus] = icStatus;
    bus.memSeq[mmioBase + kDwIcStatus] = {icStatus, icStatus, icStatus, icStatus | kDwStsRfne};
    bus.mem[mmioBase + kDwIcRawIntrStat] = rawIntr;
    bus.mem[mmioBase + kDwIcTxAbrtSource] = abrtSrc;
    bus.memSeq[mmioBase + kDwIcDataCmd] = {rxByte};

    R8NvlI2cMasterConfig cfg;
    cfg.mmioBase = mmioBase;
    cfg.mode = mode;
    cfg.maxBusyPolls = 3;
    cfg.maxTransferPolls = 4;
    R8NvlI2cMaster i2c(bus, cfg);

    std::uint8_t outByte = 0;
    R8BusStatus diag;
    const int rc = i2c.readByte(addr, cmd, outByte, &diag);

    r.panel = "r8_nvl_i2c_master";
    addField(r, "mmio_base", "DW_apb_i2c MMIO base", hexU64(mmioBase, 11), "base+offset verified");
    addField(r, "target_7bit", "7-bit IC_TAR target", hexU64(addr >> 1, 2), hexU64(addr, 2));
    addField(r, "rc", "Transfer result", std::to_string(rc), rc == 0 ? "ok" : "error");
    addField(r, "rx_byte", "Read byte", hexU64(outByte, 2), std::to_string(outByte));
    addField(r, "abrt_src", "IC_TX_ABRT_SOURCE", hexU64(diag.rawStatus, 8), std::to_string(diag.polls) + " polls");
    r.detail = "Decoded R8.2b NVL_I2C_MASTER (DW_apb_i2c) capture.";
}

void decodeR8MbSmbCapture(const Json &inputs, BoardPanelResult &r,
                          const std::map<std::string, std::string> *overrides) {
    check(!overrides || overrides->empty(), "r8-mb-smb-probe is read-only");
    const R8ExecutionMode mode = parseExecutionMode(inputs);
    const bool isNvl = capture_json::equals(inputs.at("is_nvl"), Json::Boolean, "true");
    const bool isArl = capture_json::equals(inputs.at("is_arl"), Json::Boolean, "true");
    const std::uint8_t addr = static_cast<std::uint8_t>(capture_json::uint(inputs.at("addr"), 255));
    const auto &stsArr = inputs.at("hst_sts");
    check(stsArr.kind == Json::Array && !stsArr.items.empty() && stsArr.items.size() <= 64,
          "Invalid hst_sts sequence");

    CaptureBus bus;
    if (isNvl || isArl) {
        const std::uint16_t did = isNvl ? R8MbSmbConfig::NvlDeviceId : R8MbSmbConfig::ArlDeviceId;
        bus.pci[CaptureBus::pciKey(0, 0x1f, 4, 0x00)] =
            static_cast<std::uint32_t>(R8MbSmbConfig::IntelVendorId) |
            (static_cast<std::uint32_t>(did) << 16);
        const std::uint64_t bar = inputs.has("mmio_base") ? parseHex64(inputs.at("mmio_base")) : 0xfe004000ULL;
        bus.pci[CaptureBus::pciKey(0, 0x1f, 4, 0x10)] = static_cast<std::uint32_t>(bar & 0xffffffffULL);
        bus.pci[CaptureBus::pciKey(0, 0x1f, 4, 0x14)] = static_cast<std::uint32_t>(bar >> 32);
    }

    R8MbSmbConfig cfg;
    check(R8MbSmbTransport::discover(bus, isNvl, isArl, cfg) == 0, "MB_SMB discovery failed");
    cfg.mode = mode;
    cfg.maxBusyPolls = 4;
    if (cfg.accessMode == R8MbSmbAccessMode::Mmio) {
        for (const auto &v : stsArr.items) {
            bus.memSeq[cfg.mmioBase + kSmbRegHstSts].push_back(capture_json::uint(v, 255));
        }
    } else {
        for (const auto &v : stsArr.items) {
            bus.ioSeq[cfg.ioBase + kSmbRegHstSts].push_back(capture_json::uint(v, 255));
        }
    }

    R8MbSmbTransport smb(bus, cfg);
    R8BusStatus diag;
    const R8BusProbeStatus status = smb.probeAddress(addr, &diag);

    r.panel = "r8_mb_smb_probe";
    addField(r, "access_mode", "PCH SMBus transport",
             cfg.accessMode == R8MbSmbAccessMode::Mmio ? "mmio" : "port_io",
             cfg.accessMode == R8MbSmbAccessMode::Mmio ? hexU64(cfg.mmioBase, 8) : hexU64(cfg.ioBase, 4));
    addField(r, "pci_did", "PCH SMBus PCI DID", hexU64(cfg.pciDeviceId, 4),
             cfg.pciDeviceId == R8MbSmbConfig::NvlDeviceId ? "NVL 8086:6e23"
             : (cfg.pciDeviceId == R8MbSmbConfig::ArlDeviceId ? "ARL 8086:7f23" : "Legacy 0xefa0"));
    addField(r, "probe_status", "3-state probe outcome", probeStatusText(status),
             std::to_string(diag.error));
    addField(r, "last_hst_sts", "Final HST_STS", hexU64(diag.rawStatus, 2),
             std::to_string(diag.polls) + " polls");
    r.detail = "Decoded R8.2b MB_SMB discovery and 3-state probeAddress capture.";
}

void decodeR8VrmCapture(const Json &inputs, BoardPanelResult &r,
                        const std::map<std::string, std::string> *overrides) {
    check(!overrides || overrides->empty(), "r8-vrm-controller is read-only");
    const R8ExecutionMode mode = parseExecutionMode(inputs);
    const Json &kind = inputs.at("controller");
    r.panel = "r8_vrm_controller";
    addField(r, "mode", "Execution mode", mode == R8ExecutionMode::SafeHardwareWrite ? "safe" : "replay",
             mode == R8ExecutionMode::SafeHardwareWrite ? "SafeHardwareWrite" : "FaithfulElfReplay");

    if (capture_json::equals(kind, Json::String, "vrm3701_linear11")) {
        const std::uint16_t raw = static_cast<std::uint16_t>(parseHex64(inputs.at("raw_iout")) & 0xffffu);
        const double amps = r8DecodeLinear11(raw, mode);
        addField(r, "controller", "VRM controller", "vrm3701", "Richtek RT3701 LINEAR11");
        addField(r, "raw_iout", "PMBus 0x8c raw word", hexU64(raw, 4), std::to_string(amps));
        r.detail = "Decoded vrm3701 PMBus LINEAR11 current telemetry.";
        return;
    }

    if (capture_json::equals(kind, Json::String, "checkvrm")) {
        R8VrmProbeContext ctx;
        ctx.isStrixHalo = capture_json::equals(inputs.at("is_strix_halo"), Json::Boolean, "true");
        ctx.isNvl = capture_json::equals(inputs.at("is_nvl"), Json::Boolean, "true");
        check(inputs.at("mobo").kind == Json::String, "Expected mobo string");
        ctx.motherboardProduct = inputs.at("mobo").text;

        CaptureBus bus;
        bus.simulateEcPorts = true;
        const std::uint8_t probeSts = static_cast<std::uint8_t>(capture_json::uint(inputs.at("probe_sts"), 255));
        bus.ecStatusScript = {probeSts, 0x80, 0x80};
        if (inputs.has("mfr_id")) {
            const std::uint16_t mfr = static_cast<std::uint16_t>(parseHex64(inputs.at("mfr_id")) & 0xffffu);
            bus.ecReadReplyBytes.push_back(static_cast<std::uint8_t>(mfr & 0xffu));
            bus.ecReadReplyBytes.push_back(static_cast<std::uint8_t>(mfr >> 8));
        }
        R8EcPortConfig cfg;
        cfg.mode = mode;
        R8EcPortTransport ec(bus, cfg);
        R8EcSmbusTransport ecSmb(ec);
        const R8VrmCheckResult chk = checkVrm(ec, ecSmb, ctx, &ec);

        addField(r, "probe_status", "EC-SMB probe", probeStatusText(chk.probeStatus),
                 std::to_string(chk.error));
        addField(r, "vrm_code", "checkvrm() return code", hexU64(chk.vrmCode, 2),
                 vrmFamilyText(chk.family));
        addField(r, "type_id", "VRM_PARENT type id", hexU64(chk.typeId, 4),
                 hexU64(chk.mfrId, 4));
        r.detail = "Decoded R8.2b checkvrm() probe & VRM_PARENT selection capture.";
        return;
    }

    check(false, "Unknown r8-vrm-controller capture kind");
}

void decodeR8DynamicFreqCapture(const Json &inputs, BoardPanelResult &r,
                                const std::map<std::string, std::string> *overrides) {
    check(!overrides || overrides->empty(), "r8-dynamic-freq is read-only");
    const R8ExecutionMode mode = parseExecutionMode(inputs);
    const std::uint64_t mchbar =
        inputs.has("mchbar") ? parseHex64(inputs.at("mchbar")) : 0x00000000fed10000ULL;
    const std::uint8_t curSagv = static_cast<std::uint8_t>(capture_json::uint(inputs.at("cur_sagv"), 3));
    const std::uint8_t reg = static_cast<std::uint8_t>(capture_json::uint(inputs.at("reg"), 255));
    const std::uint8_t target = static_cast<std::uint8_t>(capture_json::uint(inputs.at("target"), 255));
    const int shift = static_cast<int>(capture_json::uint(inputs.at("shift"), 31));
    const std::uint64_t mask = parseHex64(inputs.at("mask"));
    const std::uint64_t msrReply = parseHex64(inputs.at("msr_150_reply"));
    const std::uint64_t saPllRaw = parseHex64(inputs.at("sa_pll_raw"));

    CaptureBus bus;
    bus.memSeq[mchbar + R8DynamicFreqConfig::RegMailboxInterface] = {0x00000000ULL};
    bus.mem[mchbar + R8DynamicFreqConfig::RegMailboxData] = curSagv;
    bus.mem[mchbar + R8DynamicFreqConfig::RegSaPllStatus] = saPllRaw;
    bus.msrSeq[R8DynamicFreqConfig::MsrOcMailbox] = {msrReply, msrReply};

    R8DynamicFreqConfig cfg;
    cfg.mchbarBase = mchbar;
    cfg.mode = mode;
    R8DynamicFreqController ctrl(bus, cfg);

    std::uint32_t timingVal = 0;
    R8SagvReadTrace trace;
    const int rc = ctrl.readMemTimingWithSagvGuard(reg, target, shift, mask, timingVal, &trace);
    R8SaPllStatus pll;
    const int pllRc = ctrl.getSaPllStatus(pll);

    r.panel = "r8_dynamic_freq";
    addField(r, "sagv_switch", "SAGV initial / alt / restored",
             std::to_string(trace.initialSagvPoint) + "/" +
                 std::to_string(trace.alternateSagvPoint) + "/" +
                 (trace.sagvRestored ? "yes" : "no"),
             trace.sagvSwitched ? "switched" : "direct");
    addField(r, "timing_val", "getval_frommem2 decoded value",
             std::to_string(timingVal), rc == 0 ? "ok" : std::to_string(rc));
    addField(r, "sa_pll_ngu", "get_sa_pll_status NGU ratio",
             std::to_string(pll.rawNguRatio),
             pllRc == 0 ? std::to_string(pll.effectiveNguRatio) : std::to_string(pllRc));
    addField(r, "sa_pll_mid", "get_sa_pll_status [31:24]",
             std::to_string(pll.midField), hexU64(pll.rawValue, 16));
    r.detail = "Decoded R8.2b GET_DYNAMIC_FREQ, SAGV timing guard, and get_sa_pll_status capture.";
}

} // namespace

const PanelActionTable &r8BusVrmActions() {
    static const PanelAction kActions[] = {
        {"global", "r8-ec-i2c-transport", false, decodeR8EcI2cCapture},
        {"nvl", "r8-nvl-i2c-master", false, decodeR8NvlI2cCapture},
        {"global", "r8-mb-smb-probe", false, decodeR8MbSmbCapture},
        {"global", "r8-vrm-controller", false, decodeR8VrmCapture},
        {"nvl", "r8-dynamic-freq", false, decodeR8DynamicFreqCapture},
    };
    static const PanelActionTable kTable{
        kActions, sizeof(kActions) / sizeof(kActions[0])
    };
    return kTable;
}

} } // namespace octool::core
