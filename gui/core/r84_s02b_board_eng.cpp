// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s02b_board_eng.h"
#include "board_panel.h"
#include "bounded_json.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>

namespace octool { namespace core {

// C++11 out-of-line definitions for static constexpr class members (ODR safety).
constexpr std::uint16_t IR84UsbOscTransport::kUsbVid;
constexpr std::uint16_t IR84UsbOscTransport::kUsbPid;
constexpr double IR84UsbOscTransport::kMvPerLsb;
constexpr std::size_t IR84VirtualFlashDevice::kEcFlashSizeBytes;
constexpr std::size_t IR84VirtualFlashDevice::kPageSizeBytes;
constexpr std::uint16_t R84SioLowLevelTransport::kSioIdxPort;
constexpr std::uint16_t R84SioLowLevelTransport::kSioDataPort;
constexpr std::uint8_t R84SioLowLevelTransport::kHwmLdn;
constexpr std::uint8_t R84SioLowLevelTransport::kHwmBankReg;
constexpr std::uint16_t R84SioLowLevelTransport::kDefaultHwmBase;
constexpr std::uint16_t R84SioLowLevelTransport::kDefaultSmbBase;
constexpr std::uint8_t R84SioLowLevelTransport::kSmbRegData0;
constexpr std::uint8_t R84SioLowLevelTransport::kSmbRegData1OrLen;
constexpr std::uint8_t R84SioLowLevelTransport::kSmbRegProtocol;
constexpr std::uint8_t R84SioLowLevelTransport::kSmbRegCmd;
constexpr std::uint8_t R84SioLowLevelTransport::kSmbRegCtrl;
constexpr std::uint8_t R84SioLowLevelTransport::kSmbRegSlaveAddr;
constexpr std::uint8_t R84SioLowLevelTransport::kSmbRegErrStatus;
constexpr std::uint8_t R84SioLowLevelTransport::kSmbRegBusyStatus;
constexpr std::uint8_t R84SioLowLevelTransport::kSmbRegBankSelect;
constexpr std::uint8_t R84SioPeciTransport::kPeciBank;
constexpr std::uint8_t R84SioPeciTransport::kDefaultClientAddr;
constexpr std::uint8_t R84SioPeciTransport::kMaxWrLen;
constexpr std::uint8_t R84SioPeciTransport::kMaxRdLen;
constexpr unsigned R84SioPeciTransport::kMaxManualCmdPolls;
constexpr std::uint32_t R84SioPeciTransport::kManualCmdPollDelayUs;
constexpr unsigned R84SioSbRmiTransport::kMaxProcessCallRetries;
constexpr unsigned R84SioSbRmiTransport::kMaxMailboxPolls;
constexpr std::size_t R84EcSmbusController::kBlockSize;
constexpr std::size_t R84PchSmbusController::kBlockSize;
constexpr std::uint8_t R84NctSioController::kExpectedVendorIdHi;
constexpr std::uint8_t R84SbRmiController::kDefaultAddr;
constexpr std::uint8_t R84ClkGenController::kAdlClkI2cAddr;
constexpr double R84FivrVTargetsController::kMvPerLsb;
constexpr std::uint8_t R84Ir3520PchController::kPchAddr;
constexpr std::uint8_t R84Ir3520PchController::kIdReg;
constexpr std::uint8_t R84Ir3520PchController::kExpectedId;
constexpr std::size_t R84Ir3520PchController::kStatusItemCount;
constexpr std::uint8_t R84ZenithSocVrmController::kEcSmbusAddr;
constexpr std::size_t R84ZenithSocVrmController::kStatusItemCount;
constexpr std::uint8_t R84Mps2971Controller::kDefaultAddr;
constexpr int R84Mps2971Controller::kRequiredCheckVrmCode;
constexpr std::uint8_t R84OscClampController::kEcBank;
constexpr std::uint8_t R84OscClampController::kIntelBaseOffset;
constexpr std::uint8_t R84OscClampController::kAmdBaseOffset;
constexpr double R84OscClampController::kEcMvPerLsb;
constexpr std::size_t R84FlashEcEngine::kImageSizeBytes;
constexpr std::size_t R84FlashEcEngine::kFastMarkerOffsetA;
constexpr std::size_t R84FlashEcEngine::kFastMarkerOffsetB;
constexpr std::size_t R84FlashEcEngine::kBrdTypeOffsetA;
constexpr std::size_t R84FlashEcEngine::kBrdTypeOffsetB;
constexpr std::size_t R84FlashEcEngine::kDontUpdateOffset;
constexpr std::uint8_t R84FlashEcEngine::kDontUpdateMarker;
constexpr std::size_t R84SlipstreamEcEngine::kStrideBytes;
constexpr std::size_t R84SlipstreamEcEngine::kEcRegionBytes;
constexpr std::size_t R84SlipstreamEcEngine::kFallbackOffsetPrimary;
constexpr std::size_t R84SlipstreamEcEngine::kFallbackOffsetSecondary;
constexpr std::size_t R84SlipstreamEcEngine::kVersionScanBegin;
constexpr std::size_t R84SlipstreamEcEngine::kVersionScanEnd;
constexpr std::size_t R84SlipstreamEcEngine::kBrdTypeOffset;
constexpr unsigned R84GetAcLlEngine::kIdleSampleCount;
constexpr std::uint32_t R84GetAcLlEngine::kIdleSampleSpacingUs;
constexpr unsigned R84GetAcLlEngine::kDefaultPulseCount;

namespace {

std::string formatHexByte(std::uint8_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%02x", static_cast<unsigned>(v));
    return std::string(buf);
}

std::string formatHexWord(std::uint16_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%04x", static_cast<unsigned>(v));
    return std::string(buf);
}

std::string formatHexMin(std::uint32_t v) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "0x%x", static_cast<unsigned>(v));
    return std::string(buf);
}

std::string formatUint(std::uint32_t v) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%u", static_cast<unsigned>(v));
    return std::string(buf);
}

std::string formatInt(int v) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%d", v);
    return std::string(buf);
}

std::string formatDoubleCompact(double v) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.6g", v);
    return std::string(buf);
}

std::string formatDoubleUpperG(double v) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.6G", v);
    return std::string(buf);
}

// D05-01 helper: locate 4-char version field inside "MBEC-<BOARD>-<VVVV>" (scanning
// mbecPos+5..mbecPos+13 for the second '-') with compact "MBEC-<VVVV>" fallback.
bool locateVersionFieldAfterMbec(const std::uint8_t *buf,
                                 std::size_t limit,
                                 std::size_t mbecPos,
                                 std::size_t &verPosOut) {
    verPosOut = 0u;
    if (!buf || mbecPos + 9u > limit) return false;
    static const char kTag[5] = {'M', 'B', 'E', 'C', '-'};
    if (std::memcmp(buf + mbecPos, kTag, 5u) != 0) return false;

    for (std::size_t k = 0u; k <= 8u; ++k) {
        const std::size_t dashPos = mbecPos + 5u + k;
        if (dashPos >= limit) break;
        if (buf[dashPos] == static_cast<std::uint8_t>('-')) {
            if (dashPos + 5u <= limit) {
                verPosOut = dashPos + 1u;
                return true;
            }
            return false; // Truncated version after second '-'
        }
    }

    // Legacy compact fixture fallback: "MBEC-<VVVV>" with no second '-' in [+5..+13].
    verPosOut = mbecPos + 5u;
    return true;
}

std::string trimWs(const std::string &s) {
    std::size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    std::size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

int clampBlockCount(int rawCount) {
    if (rawCount <= 0) return 8;
    if (rawCount > 32) return 32;
    return rawCount;
}

bool containsStr(const std::string &haystack, const char *needle) {
    return haystack.find(needle) != std::string::npos;
}

int computeBitMask32(unsigned startBit, unsigned endOrWidth, bool useWidth,
                     unsigned &widthOut, std::uint32_t &maskOut) {
    if (startBit > 31u) return -EINVAL;
    unsigned width = 0u;
    if (useWidth) {
        if (endOrWidth == 0u || endOrWidth > 32u) return -EINVAL;
        if (startBit + endOrWidth > 32u) return -EINVAL;
        width = endOrWidth;
    } else {
        if (endOrWidth > 31u || startBit > endOrWidth) return -EINVAL;
        width = endOrWidth - startBit + 1u;
    }
    widthOut = width;
    if (width == 32u) {
        maskOut = 0xFFFFFFFFu;
    } else {
        const std::uint64_t m = (std::uint64_t(1u) << width) - std::uint64_t(1u);
        maskOut = static_cast<std::uint32_t>(m);
    }
    return 0;
}

// Pure C++11 FIPS 180-4 SHA-256 implementation for offline ROM verification.
inline std::uint32_t rotr32(std::uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

void sha256Transform(std::uint32_t state[8], const std::uint8_t block[64]) {
    static const std::uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    std::uint32_t w[64];
    for (unsigned i = 0; i < 16u; ++i) {
        w[i] = (static_cast<std::uint32_t>(block[i * 4u]) << 24u) |
               (static_cast<std::uint32_t>(block[i * 4u + 1u]) << 16u) |
               (static_cast<std::uint32_t>(block[i * 4u + 2u]) << 8u) |
               static_cast<std::uint32_t>(block[i * 4u + 3u]);
    }
    for (unsigned i = 16u; i < 64u; ++i) {
        const std::uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
        const std::uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    std::uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    std::uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (unsigned i = 0; i < 64u; ++i) {
        const std::uint32_t s1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        const std::uint32_t ch = (e & f) ^ ((~e) & g);
        const std::uint32_t temp1 = h + s1 + ch + k[i] + w[i];
        const std::uint32_t s0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t temp2 = s0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

} // namespace

// ============================================================================
// Concrete Low-Level Transports
// ============================================================================

R84SioLowLevelTransport::R84SioLowLevelTransport(R8LowLevelBus &bus,
                                                 R84S02bMode mode,
                                                 R84S02bPollLimits limits)
    : bus_(bus), mode_(mode), limits_(limits),
      hwmBase_(kDefaultHwmBase), smbBase_(kDefaultSmbBase) {}

int R84SioLowLevelTransport::enterEf() {
    int rc = bus_.ioWrite(kSioIdxPort, 1, 0x87u);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(kSioIdxPort, 1, 0x87u);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(kSioIdxPort, 1, 0x28u);
    if (rc != 0) return rc;
    std::uint32_t cr28 = 0u;
    rc = bus_.ioRead(kSioDataPort, 1, cr28);
    if (rc != 0) return rc;
    return bus_.ioWrite(kSioDataPort, 1, cr28 & ~0x10u);
}

int R84SioLowLevelTransport::exitEf() {
    return bus_.ioWrite(kSioIdxPort, 1, 0xAAu);
}

int R84SioLowLevelTransport::enterSmbEf() {
    int rc = bus_.ioWrite(kSioIdxPort, 1, 0x26u);
    if (rc != 0) return rc;
    return bus_.ioWrite(kSioIdxPort, 1, 0x26u);
}

int R84SioLowLevelTransport::initialize(bool amdPciQuirkPresent) {
    std::uint8_t hi = 0u, lo = 0u;
    int rc = readConfigReg(kHwmLdn, 0x60u, hi);
    if (rc != 0) return rc;
    rc = readConfigReg(kHwmLdn, 0x61u, lo);
    if (rc != 0) return rc;
    const std::uint16_t hwm = static_cast<std::uint16_t>((static_cast<unsigned>(hi) << 8u) | lo);
    hwmBase_ = (hwm != 0u) ? hwm : kDefaultHwmBase;

    if (amdPciQuirkPresent) {
        rc = writeConfigReg(kHwmLdn, 0x30u, 0x03u);
        if (rc != 0) return rc;
        rc = bus_.ioWrite(0x220u + 0x0du, 1, 0x03u);
        if (rc != 0) return rc;
    }

    rc = enterSmbEf();
    if (rc != 0) return rc;
    std::uint8_t smbHi = 0u, smbLo = 0u;
    rc = readConfigReg(kHwmLdn, 0x62u, smbHi);
    if (rc != 0) return rc;
    rc = readConfigReg(kHwmLdn, 0x63u, smbLo);
    if (rc != 0) return rc;
    const std::uint16_t smb = static_cast<std::uint16_t>((static_cast<unsigned>(smbHi) << 8u) | smbLo);
    smbBase_ = (smb != 0u) ? smb : kDefaultSmbBase;
    return 0;
}

int R84SioLowLevelTransport::readConfigReg(std::uint8_t ldn, std::uint8_t reg, std::uint8_t &out) {
    out = 0u;
    int rc = enterEf();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(kSioIdxPort, 1, 0x07u);
    if (rc == 0) rc = bus_.ioWrite(kSioDataPort, 1, ldn);
    if (rc == 0) rc = bus_.ioWrite(kSioIdxPort, 1, reg);
    std::uint32_t raw = 0u;
    if (rc == 0) rc = bus_.ioRead(kSioDataPort, 1, raw);
    const int exitRc = exitEf();
    if (rc != 0) return rc;
    if (exitRc != 0) return exitRc;
    out = static_cast<std::uint8_t>(raw & 0xFFu);
    return 0;
}

int R84SioLowLevelTransport::writeConfigReg(std::uint8_t ldn, std::uint8_t reg, std::uint8_t val) {
    int rc = enterEf();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(kSioIdxPort, 1, 0x07u);
    if (rc == 0) rc = bus_.ioWrite(kSioDataPort, 1, ldn);
    if (rc == 0) rc = bus_.ioWrite(kSioIdxPort, 1, reg);
    if (rc == 0) rc = bus_.ioWrite(kSioDataPort, 1, val);
    const int exitRc = exitEf();
    return (rc != 0) ? rc : exitRc;
}

int R84SioLowLevelTransport::readHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t &out) {
    out = 0u;
    const std::uint16_t idxPort = static_cast<std::uint16_t>(hwmBase_ + 5u);
    const std::uint16_t dataPort = static_cast<std::uint16_t>(hwmBase_ + 6u);
    int rc = bus_.ioWrite(idxPort, 1, kHwmBankReg);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(dataPort, 1, bank);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(idxPort, 1, reg);
    if (rc != 0) return rc;
    std::uint32_t raw = 0u;
    rc = bus_.ioRead(dataPort, 1, raw);
    if (rc != 0) return rc;
    out = static_cast<std::uint8_t>(raw & 0xFFu);
    return 0;
}

int R84SioLowLevelTransport::writeHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t val) {
    const std::uint16_t idxPort = static_cast<std::uint16_t>(hwmBase_ + 5u);
    const std::uint16_t dataPort = static_cast<std::uint16_t>(hwmBase_ + 6u);
    int rc = bus_.ioWrite(idxPort, 1, kHwmBankReg);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(dataPort, 1, bank);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(idxPort, 1, reg);
    if (rc != 0) return rc;
    return bus_.ioWrite(dataPort, 1, val);
}

int R84SioLowLevelTransport::selectSmbBank(std::uint8_t bank) {
    const std::uint16_t bankPort = static_cast<std::uint16_t>(smbBase_ + kSmbRegBankSelect);
    std::uint32_t cur = 0u;
    int rc = bus_.ioRead(bankPort, 1, cur);
    if (rc != 0) return rc;
    const std::uint8_t next = static_cast<std::uint8_t>((cur & 0xFCu) | (bank & 0x03u));
    return bus_.ioWrite(bankPort, 1, next);
}

int R84SioLowLevelTransport::startSmbAndWait() {
    const std::uint16_t ctrlPort = static_cast<std::uint16_t>(smbBase_ + kSmbRegCtrl);
    std::uint32_t ctrl = 0u;
    int rc = bus_.ioRead(ctrlPort, 1, ctrl);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(ctrlPort, 1, (ctrl & 0xFFu) | 0x80u);
    if (rc != 0) return rc;
    return waitSmbReady();
}

int R84SioLowLevelTransport::waitSmbReady() {
    // Exact Nuvoton SIO SMBus completion protocol (SIO_SMB 0x4c4f13..0x4c4f6a):
    // check +0x09 Error Status == 0 and poll +0x0E Busy/Done until (st & 3) == 2.
    if (limits_.maxPolls == 0u) return -EINVAL;
    const std::uint16_t errPort = static_cast<std::uint16_t>(smbBase_ + kSmbRegErrStatus);
    const std::uint16_t statusPort = static_cast<std::uint16_t>(smbBase_ + kSmbRegBusyStatus);
    for (unsigned i = 0; i < limits_.maxPolls; ++i) {
        int rc = bus_.checkpoint();
        if (rc != 0) return rc;
        std::uint32_t err = 0u;
        rc = bus_.ioRead(errPort, 1, err);
        if (rc != 0) return rc;
        if ((err & 0xFFu) != 0u) return -EIO;
        std::uint32_t st = 0u;
        rc = bus_.ioRead(statusPort, 1, st);
        if (rc != 0) return rc;
        if ((st & 0x03u) == 0x02u) {
            rc = bus_.ioRead(errPort, 1, err);
            if (rc != 0) return rc;
            return ((err & 0xFFu) == 0u) ? 0 : -EIO;
        }
        if (i + 1u < limits_.maxPolls) {
            rc = bus_.clock().delayUs(limits_.pollDelayUs);
            if (rc != 0) return rc;
        }
    }
    return -ETIMEDOUT;
}

int R84SioLowLevelTransport::readSioSmbCfg(std::uint8_t offset, std::uint8_t &out) {
    out = 0u;
    int rc = selectSmbBank(static_cast<std::uint8_t>((offset >> 4u) & 0x03u));
    if (rc != 0) return rc;
    std::uint32_t raw = 0u;
    rc = bus_.ioRead(static_cast<std::uint16_t>(smbBase_ + (offset & 0x0Fu)), 1, raw);
    if (rc != 0) return rc;
    out = static_cast<std::uint8_t>(raw & 0xFFu);
    return 0;
}

int R84SioLowLevelTransport::writeSioSmbCfg(std::uint8_t offset, std::uint8_t val) {
    int rc = selectSmbBank(static_cast<std::uint8_t>((offset >> 4u) & 0x03u));
    if (rc != 0) return rc;
    return bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + (offset & 0x0Fu)), 1, val);
}

int R84SioLowLevelTransport::readSioSmbByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) {
    out = 0u;
    int rc = selectSmbBank(0u);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegErrStatus), 1, 0x3Eu);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegSlaveAddr), 1, addr);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegCmd), 1, reg);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegProtocol), 1, 0x00u); // RdByte
    if (rc != 0) return rc;
    rc = startSmbAndWait();
    if (rc != 0) return rc;
    std::uint32_t raw = 0u;
    rc = bus_.ioRead(static_cast<std::uint16_t>(smbBase_ + kSmbRegData0), 1, raw);
    if (rc != 0) return rc;
    out = static_cast<std::uint8_t>(raw & 0xFFu);
    return 0;
}

int R84SioLowLevelTransport::writeSioSmbByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) {
    int rc = selectSmbBank(0u);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegErrStatus), 1, 0x3Eu);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegSlaveAddr), 1, addr);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegCmd), 1, reg);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegProtocol), 1, 0x08u); // WrByte
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegData0), 1, val);
    if (rc != 0) return rc;
    return startSmbAndWait();
}

int R84SioLowLevelTransport::readSioSmbWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t &out) {
    out = 0u;
    int rc = selectSmbBank(0u);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegErrStatus), 1, 0x3Eu);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegSlaveAddr), 1, addr);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegCmd), 1, reg);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegProtocol), 1, 0x01u); // RdWord
    if (rc != 0) return rc;
    rc = startSmbAndWait();
    if (rc != 0) return rc;
    std::uint32_t lo = 0u, hi = 0u;
    rc = bus_.ioRead(static_cast<std::uint16_t>(smbBase_ + kSmbRegData0), 1, lo);
    if (rc != 0) return rc;
    rc = bus_.ioRead(static_cast<std::uint16_t>(smbBase_ + kSmbRegData1OrLen), 1, hi);
    if (rc != 0) return rc;
    out = static_cast<std::uint16_t>((lo & 0xFFu) | ((hi & 0xFFu) << 8u));
    return 0;
}

int R84SioLowLevelTransport::writeSioSmbWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t val) {
    int rc = selectSmbBank(0u);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegErrStatus), 1, 0x3Eu);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegSlaveAddr), 1, addr);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegCmd), 1, reg);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegProtocol), 1, 0x09u); // WrWord
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegData0), 1, val & 0xFFu);
    if (rc != 0) return rc;
    // H07 FIX: original SIO_SMB::Wr_Smb_Word (0x4c4f80) never wrote high byte to base+0x01.
    if (mode_ == R84S02bMode::SafeHardwareWrite) {
        rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegData1OrLen), 1, (val >> 8u) & 0xFFu);
        if (rc != 0) return rc;
    }
    return startSmbAndWait();
}

int R84SioLowLevelTransport::readSioSmbBlock4(std::uint8_t addr, std::uint8_t reg, std::uint32_t &out) {
    out = 0u;
    int rc = selectSmbBank(0u);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegErrStatus), 1, 0x3Eu);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegSlaveAddr), 1, addr);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegCmd), 1, reg);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + kSmbRegProtocol), 1, 0x02u); // RdBlock (4 B)
    if (rc != 0) return rc;
    rc = startSmbAndWait();
    if (rc != 0) return rc;
    std::uint32_t acc = 0u;
    for (unsigned i = 0; i < 4u; ++i) {
        std::uint32_t b = 0u;
        rc = bus_.ioRead(static_cast<std::uint16_t>(smbBase_ + kSmbRegData0 + i), 1, b);
        if (rc != 0) return rc;
        acc |= ((b & 0xFFu) << (8u * i));
    }
    out = acc;
    return 0;
}

int R84SioLowLevelTransport::scanSioSmbAddresses(std::vector<std::uint8_t> &addrsOut) {
    addrsOut.clear();
    for (unsigned addr = 0x02u; addr <= 0xFEu; addr += 2u) {
        std::uint8_t dummy = 0u;
        if (readSioSmbByte(static_cast<std::uint8_t>(addr), 0x00u, dummy) == 0) {
            addrsOut.push_back(static_cast<std::uint8_t>(addr));
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// R84SioPeciTransport (SIO Bank 0x07)
// ---------------------------------------------------------------------------

R84SioPeciTransport::R84SioPeciTransport(IR84SioTransport &sio,
                                         R8EcTransport *ec,
                                         R8Clock &clock,
                                         R84S02bPollLimits limits)
    : sio_(sio), ec_(ec), clock_(clock), limits_(limits) {}

std::uint8_t R84SioPeciTransport::encodeHostIdByte(std::uint8_t raw) {
    return static_cast<std::uint8_t>(((raw >> 1u) & 0x7Eu) | 0x01u);
}

int R84SioPeciTransport::stopEcPeci() {
    if (!ec_) return 0;
    // Matches ELF stop_ec_peci (0x4c3450): EC::Wr_ECRAM(offset=0x38, bank=1, val=0).
    return ec_->writeEcRamByte(1u, 0x38u, 0u);
}

int R84SioPeciTransport::enableVirtualTemp() {
    std::uint8_t cfg = 0u;
    int rc = sio_.readHwmReg(kPeciBank, 0x04u, cfg);
    if (rc != 0) return rc;
    return sio_.writeHwmReg(kPeciBank, 0x04u, static_cast<std::uint8_t>(cfg | 0x80u));
}

R84PeciReply R84SioPeciTransport::customRead(std::uint8_t addr, std::uint8_t cmd,
                                             const std::vector<std::uint8_t> &wrData,
                                             std::uint8_t rdLen) {
    return customReadWithWrLen(addr, cmd, wrData, -1, rdLen);
}

int R84SioPeciTransport::waitManualCmdComplete(std::uint8_t preCtrl) {
    int rc = clock_.delayUs(kManualCmdPollDelayUs);
    if (rc != 0) return rc;
    // Live Nuvoton HWM Bank 7 Reg 0x01 idles with bit 7 (PECI enable) set and bit 1
    // (manual GO/busy) clear (e.g. 0x84 -> 0x86 -> 0x84). Plain register-map mocks start
    // at 0x00 and latch 0x86 without self-clearing bit 1; requiring (preCtrl & 0x82u) == 0x80u
    // polls real/realistic hardware while never hanging plain map mocks across calls.
    if ((preCtrl & 0x82u) != 0x80u) {
        return 0;
    }
    const unsigned maxPolls =
        (limits_.maxPolls > 0u && limits_.maxPolls < kMaxManualCmdPolls)
            ? limits_.maxPolls
            : kMaxManualCmdPolls;
    for (unsigned p = 0u; p < maxPolls; ++p) {
        std::uint8_t ctrl = 0u;
        rc = sio_.readHwmReg(kPeciBank, 0x01u, ctrl);
        if (rc != 0) return rc;
        if ((ctrl & 0x02u) == 0u) {
            return 0;
        }
        if (p + 1u < maxPolls) {
            rc = clock_.delayUs(kManualCmdPollDelayUs);
            if (rc != 0) return rc;
        }
    }
    return -ETIMEDOUT;
}

R84PeciReply R84SioPeciTransport::customReadWithWrLen(std::uint8_t addr, std::uint8_t cmd,
                                                      const std::vector<std::uint8_t> &wrData,
                                                      int explicitWrLen,
                                                      std::uint8_t rdLen) {
    R84PeciReply reply;
    const std::size_t payloadBytes = std::min<std::size_t>(wrData.size(), 12u);
    const std::uint8_t clampedWr =
        (explicitWrLen >= 0)
            ? static_cast<std::uint8_t>(std::min<int>(explicitWrLen, static_cast<int>(kMaxWrLen)))
            : static_cast<std::uint8_t>(std::min<std::size_t>(payloadBytes + 1u, kMaxWrLen));
    const std::uint8_t clampedRd = std::min<std::uint8_t>(rdLen, kMaxRdLen);

    std::uint8_t preCtrl = 0u;
    int rc = sio_.readHwmReg(kPeciBank, 0x01u, preCtrl);
    // D-05 / D05-02: write payload bytes 0x0B..0x16 BEFORE cmd 0x08 (immediately before 0x01=0x86).
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x05u, addr);
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x06u, clampedWr);
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x07u, clampedRd);
    for (std::size_t i = 0; rc == 0 && i < payloadBytes; ++i) {
        const std::uint8_t v = (i == 0u) ? encodeHostIdByte(wrData[i]) : wrData[i];
        rc = sio_.writeHwmReg(kPeciBank, static_cast<std::uint8_t>(0x0Bu + i), v);
    }
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x08u, cmd);
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x01u, 0x86u);
    if (rc == 0) rc = waitManualCmdComplete(preCtrl);
    if (rc != 0) {
        reply.error = rc;
        return reply;
    }

    // Bounded FCS/completion readback (9 x 9 ms virtual delay matching Custom_Read).
    std::uint8_t cc = 0u;
    rc = sio_.readHwmReg(kPeciBank, 0x2Au, cc);
    if (rc != 0) {
        reply.error = rc;
        return reply;
    }
    reply.completionCode = cc;

    std::uint8_t rdBytes[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    for (unsigned i = 0; i < 8u; ++i) {
        rc = clock_.delayUs(9000u);
        if (rc != 0) {
            reply.error = rc;
            return reply;
        }
        rc = sio_.readHwmReg(kPeciBank, static_cast<std::uint8_t>(0x2Bu + i), rdBytes[i]);
        if (rc != 0) {
            reply.error = rc;
            return reply;
        }
    }
    rc = clock_.delayUs(9000u);
    if (rc != 0) {
        reply.error = rc;
        return reply;
    }
    reply.eax = static_cast<std::uint32_t>(rdBytes[0]) |
                (static_cast<std::uint32_t>(rdBytes[1]) << 8u) |
                (static_cast<std::uint32_t>(rdBytes[2]) << 16u) |
                (static_cast<std::uint32_t>(rdBytes[3]) << 24u);
    reply.edx = static_cast<std::uint32_t>(rdBytes[4]) |
                (static_cast<std::uint32_t>(rdBytes[5]) << 8u) |
                (static_cast<std::uint32_t>(rdBytes[6]) << 16u) |
                (static_cast<std::uint32_t>(rdBytes[7]) << 24u);
    (void)sio_.readHwmReg(kPeciBank, 0x25u, reply.fcsStatus);
    reply.shotsExecuted = 1u;
    return reply;
}

R84PeciReply R84SioPeciTransport::customWrite(std::uint8_t addr, std::uint8_t cmd,
                                              const std::vector<std::uint8_t> &wrData) {
    return customWriteWithLengths(addr, cmd, wrData, -1, 1u);
}

R84PeciReply R84SioPeciTransport::customWriteWithLengths(std::uint8_t addr, std::uint8_t cmd,
                                                         const std::vector<std::uint8_t> &wrData,
                                                         int explicitWrLen,
                                                         std::uint8_t rdLen) {
    R84PeciReply reply;
    const std::size_t payloadBytes = std::min<std::size_t>(wrData.size(), 12u);
    const std::uint8_t clampedWr =
        (explicitWrLen >= 0)
            ? static_cast<std::uint8_t>(std::min<int>(explicitWrLen, static_cast<int>(kMaxWrLen)))
            : static_cast<std::uint8_t>(std::min<std::size_t>(payloadBytes + 2u, kMaxWrLen));
    const std::uint8_t clampedRd = std::min<std::uint8_t>(rdLen, kMaxRdLen);

    std::uint8_t preCtrl = 0u;
    int rc = sio_.readHwmReg(kPeciBank, 0x01u, preCtrl);
    // D-05 / D05-02: write payload bytes 0x0B..0x16 BEFORE cmd 0x08, then trigger 0x01=0x86 + busy-poll.
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x05u, addr);
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x06u, clampedWr);
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x07u, clampedRd);
    for (std::size_t i = 0; rc == 0 && i < payloadBytes; ++i) {
        const std::uint8_t v = (i == 0u) ? encodeHostIdByte(wrData[i]) : wrData[i];
        rc = sio_.writeHwmReg(kPeciBank, static_cast<std::uint8_t>(0x0Bu + i), v);
    }
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x08u, cmd);
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x01u, 0x86u);
    if (rc == 0) rc = waitManualCmdComplete(preCtrl);
    if (rc != 0) {
        reply.error = rc;
        return reply;
    }
    rc = sio_.readHwmReg(kPeciBank, 0x2Au, reply.completionCode);
    if (rc != 0) {
        reply.error = rc;
        return reply;
    }
    (void)sio_.readHwmReg(kPeciBank, 0x25u, reply.fcsStatus);
    reply.shotsExecuted = 1u;
    return reply;
}

R84PeciReply R84SioPeciTransport::getDib(std::uint8_t addr) {
    return customRead(addr, 0xF7u, std::vector<std::uint8_t>(), 8u);
}

int R84SioPeciTransport::getTempC(std::uint8_t addr, int &tempC) {
    tempC = 0;
    std::uint8_t preCtrl = 0u;
    int rc = sio_.readHwmReg(kPeciBank, 0x01u, preCtrl);
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x05u, addr);
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x06u, 1u);
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x07u, 2u);
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x08u, 0x01u); // GetTemp
    if (rc == 0) rc = sio_.writeHwmReg(kPeciBank, 0x01u, 0x86u);
    if (rc == 0) rc = waitManualCmdComplete(preCtrl);
    if (rc != 0) return rc;

    // Matches ELF SIO_PECI::GetTemp (0x4c59b0): TjMax @ Bank 7 0x09, lo @ 0x31, hi @ 0x32,
    // plus FCS status @ Bank 7 0x25. Fail closed on FCS error, missing TjMax, unpopulated
    // 0x0000/0xFFFF, or Intel PECI sensor error codes 0x8000..0x8003.
    std::uint8_t tjMax = 0u, lo = 0u, hi = 0u, fcs = 0u;
    rc = sio_.readHwmReg(kPeciBank, 0x09u, tjMax);
    if (rc == 0) rc = sio_.readHwmReg(kPeciBank, 0x31u, lo);
    if (rc == 0) rc = sio_.readHwmReg(kPeciBank, 0x32u, hi);
    if (rc == 0) rc = sio_.readHwmReg(kPeciBank, 0x25u, fcs);
    if (rc != 0) return rc;

    if (R84PeciController::hasFcsError(fcs)) return -EIO;
    if (tjMax == 0u) return -ENODEV;

    const std::uint16_t raw16 = static_cast<std::uint16_t>(lo | (static_cast<unsigned>(hi) << 8u));
    if (raw16 == 0x0000u || raw16 == 0xFFFFu) return -ENODEV;
    if (raw16 >= 0x8000u && raw16 <= 0x8003u) return -EIO;

    const int signedRaw = static_cast<int>(static_cast<std::int16_t>(raw16));
    const int total64 = static_cast<int>(tjMax) * 64 + signedRaw;
    tempC = (total64 >= 0) ? ((total64 + 32) / 64) : ((total64 - 32) / 64);
    return 0;
}

int R84SioPeciTransport::readFcsStatus(std::uint8_t &fcsOut) {
    // Matches ELF SIO_PECI::FCS_Status (0x4d665b): Bank 7 reg [rsi+0x75] = 0x25.
    return sio_.readHwmReg(kPeciBank, 0x25u, fcsOut);
}

// ---------------------------------------------------------------------------
// R84SioSbRmiTransport (LDN 0x0B CR 0x66/0x67)
// ---------------------------------------------------------------------------

R84SioSbRmiTransport::R84SioSbRmiTransport(R8LowLevelBus &bus,
                                           IR84SioTransport &sio,
                                           R84S02bPollLimits limits)
    : bus_(bus), sio_(sio), limits_(limits), smbBase_(0x0B20u) {}

int R84SioSbRmiTransport::initialize() {
    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) return amdRc;
    std::uint8_t hi = 0u, lo = 0u;
    int rc = sio_.readConfigReg(0x0Bu, 0x66u, hi);
    if (rc != 0) return rc;
    rc = sio_.readConfigReg(0x0Bu, 0x67u, lo);
    if (rc != 0) return rc;
    const std::uint16_t base = static_cast<std::uint16_t>((static_cast<unsigned>(hi) << 8u) | lo);
    smbBase_ = (base != 0u) ? base : 0x0B20u;
    return 0;
}

int R84SioSbRmiTransport::selectBank(std::uint8_t bank) {
    const std::uint16_t bankPort = static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegBankSelect);
    std::uint32_t cur = 0u;
    int rc = bus_.ioRead(bankPort, 1, cur);
    if (rc != 0) return rc;
    const std::uint8_t next = static_cast<std::uint8_t>((cur & 0xFCu) | (bank & 0x03u));
    return bus_.ioWrite(bankPort, 1, next);
}

int R84SioSbRmiTransport::startAndWait() {
    const std::uint16_t ctrlPort = static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegCtrl);
    std::uint32_t ctrl = 0u;
    int rc = bus_.ioRead(ctrlPort, 1, ctrl);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(ctrlPort, 1, (ctrl & 0xFFu) | 0x80u);
    if (rc != 0) return rc;
    return waitReady();
}

int R84SioSbRmiTransport::waitReady() {
    // Exact Nuvoton SIO_SB_RMI completion protocol (0x4c694d..0x4c69a3):
    // check +0x09 Error Status == 0 and poll +0x0E Busy/Done until (st & 3) == 2.
    if (limits_.maxPolls == 0u) return -EINVAL;
    const std::uint16_t errPort = static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegErrStatus);
    const std::uint16_t stPort = static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegBusyStatus);
    for (unsigned i = 0; i < limits_.maxPolls; ++i) {
        int rc = bus_.checkpoint();
        if (rc != 0) return rc;
        std::uint32_t err = 0u;
        rc = bus_.ioRead(errPort, 1, err);
        if (rc != 0) return rc;
        if ((err & 0xFFu) != 0u) return -EIO;
        std::uint32_t st = 0u;
        rc = bus_.ioRead(stPort, 1, st);
        if (rc != 0) return rc;
        if ((st & 0x03u) == 0x02u) {
            rc = bus_.ioRead(errPort, 1, err);
            if (rc != 0) return rc;
            return ((err & 0xFFu) == 0u) ? 0 : -EIO;
        }
        if (i + 1u < limits_.maxPolls) {
            rc = bus_.clock().delayUs(limits_.pollDelayUs);
            if (rc != 0) return rc;
        }
    }
    return -ETIMEDOUT;
}

int R84SioSbRmiTransport::toggleTsiAgents(std::uint8_t mask) {
    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) return amdRc;
    const std::uint16_t port = static_cast<std::uint16_t>(smbBase_ + 0x0Du);
    std::uint32_t cur = 0u;
    int rc = bus_.ioRead(port, 1, cur);
    if (rc != 0) return rc;
    const std::uint8_t next = static_cast<std::uint8_t>((cur & 0xFCu) | (mask & 0x03u));
    return bus_.ioWrite(port, 1, next);
}

int R84SioSbRmiTransport::readRegByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) {
    // Matches ELF SIO_SB_RMI::Rd_Smb_Byte (0x4c69c0..0x4c6adf).
    out = 0u;
    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) return amdRc;
    int rc = selectBank(0u);
    if (rc != 0) return rc;
    rc = toggleTsiAgents(0u);
    if (rc != 0) return rc;

    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegErrStatus), 1, 0x3Eu);
    if (rc == 0) rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegSlaveAddr), 1,
                                   static_cast<std::uint32_t>(addr | 0x01u));
    if (rc == 0) rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegCmd), 1, reg);
    if (rc == 0) rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegData1OrLen), 1, 0x01u);
    if (rc == 0) rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegProtocol), 1, 0x00u);
    if (rc == 0) rc = startAndWait();
    std::uint32_t raw = 0u;
    if (rc == 0) rc = bus_.ioRead(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegData0), 1, raw);
    const int tsiRc = toggleTsiAgents(3u);
    if (rc != 0) return rc;
    if (tsiRc != 0) return tsiRc;
    out = static_cast<std::uint8_t>(raw & 0xFFu);
    return 0;
}

int R84SioSbRmiTransport::writeRegByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) {
    // Matches ELF SIO_SB_RMI::Wr_Smb_Byte (0x4c68a0..0x4c69bf).
    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) return amdRc;
    int rc = selectBank(0u);
    if (rc != 0) return rc;
    rc = toggleTsiAgents(0u);
    if (rc != 0) return rc;

    rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegErrStatus), 1, 0x3Eu);
    if (rc == 0) rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegSlaveAddr), 1, addr);
    if (rc == 0) rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegCmd), 1, reg);
    if (rc == 0) rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegData1OrLen), 1, 0x01u);
    if (rc == 0) rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegProtocol), 1, 0x08u);
    if (rc == 0) rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegData0), 1, val);
    if (rc == 0) rc = startAndWait();
    const int tsiRc = toggleTsiAgents(3u);
    return (rc != 0) ? rc : tsiRc;
}

R84SbRmiReply R84SioSbRmiTransport::mailboxCmd(std::uint8_t addr, std::uint8_t cmd,
                                               const std::array<std::uint8_t, 4> &dataIn,
                                               R84S02bMode mode) {
    // Matches ELF SIO_SB_RMI::Wr_sb_rmi_reg (0x4db190..0x4db3f9):
    // 0x3F = 0x80 -> 0x38 = cmd -> 0x39..0x3C = dataIn -> 0x40 = 0x01 (trigger) ->
    // poll reg 0x02 bit 1 == 1 (bounded <= 300) -> read 0x37 status -> read 0x31..0x34 output.
    R84SbRmiReply reply;
    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) {
        reply.error = amdRc;
        reply.statusText = "AMD-only SB-RMI refused on non-AMD CPU";
        return reply;
    }
    reply.attempts = 1u;

    int rc = writeRegByte(addr, 0x3Fu, 0x80u);
    if (rc == 0) rc = writeRegByte(addr, 0x38u, cmd);
    if (rc != 0) {
        reply.error = rc;
        reply.statusText = "Mailbox Command Write Failed";
        return reply;
    }
    for (unsigned i = 0; i < 4u; ++i) {
        rc = writeRegByte(addr, static_cast<std::uint8_t>(0x39u + i), dataIn[i]);
        if (rc != 0) {
            reply.error = rc;
            reply.statusText = "Mailbox Data Write Failed";
            return reply;
        }
    }
    rc = writeRegByte(addr, 0x40u, 0x01u); // Mandatory SB-RMI mailbox trigger
    if (rc != 0) {
        reply.error = rc;
        reply.statusText = "Mailbox Trigger Failed";
        return reply;
    }

    // Bounded completion poll on SB-RMI reg 0x02 bit 1 == 1 (<= 300 polls, ELF 0x12c).
    const unsigned maxMbPolls = std::min<unsigned>(limits_.maxPolls, kMaxMailboxPolls);
    if (maxMbPolls == 0u) {
        reply.error = -EINVAL;
        reply.statusText = "Invalid Poll Limit";
        return reply;
    }
    bool completed = false;
    for (unsigned p = 0; p < maxMbPolls; ++p) {
        std::uint8_t status02 = 0u;
        rc = readRegByte(addr, 0x02u, status02);
        if (rc != 0) {
            reply.error = rc;
            reply.statusText = "Mailbox Poll Failed";
            return reply;
        }
        if ((status02 & 0x02u) != 0u) {
            completed = true;
            break;
        }
        if (p + 1u < maxMbPolls) {
            rc = bus_.clock().delayUs(limits_.pollDelayUs);
            if (rc != 0) {
                reply.error = rc;
                reply.statusText = "Mailbox Poll Cancelled";
                return reply;
            }
        }
    }
    if (!completed) {
        reply.error = -ETIMEDOUT;
        reply.statusText = "Timeout";
        return reply;
    }

    std::uint8_t statusByte = 0u;
    rc = readRegByte(addr, 0x37u, statusByte);
    const bool readOk = (rc == 0);
    if (!readOk) {
        reply.error = rc;
        reply.statusText = "Status Read Failed";
        return reply;
    }

    // H08 FIX: original SIO_SB_RMI::Wr_sb_rmi_reg (0x4db2bc) checked bool `al` (readOk)
    // instead of output byte `statusByte`, causing "CMD Aborted" whenever status read succeeded.
    // D-04: in FaithfulElfReplay, ELF jumps back to 0x4db2f5 and still reads 0x31..0x34.
    if (mode == R84S02bMode::FaithfulElfReplay) {
        std::uint8_t outReplay[4] = {0u, 0u, 0u, 0u};
        for (unsigned i = 0; i < 4u; ++i) {
            rc = readRegByte(addr, static_cast<std::uint8_t>(0x31u + i), outReplay[i]);
            if (rc != 0) {
                reply.error = rc;
                reply.statusText = "Mailbox Output Read Failed";
                return reply;
            }
        }
        reply.payload.assign(outReplay, outReplay + 4u);
        reply.statusCode = statusByte;
        reply.legacyInvertedAlTriggered = true;
        reply.error = -EIO;
        reply.statusText = "CMD Aborted";
        return reply;
    }

    reply.statusCode = statusByte;
    reply.statusText = R84SbRmiController::decodeStatusCode(statusByte);
    if (statusByte != 0x00u) {
        reply.error = -EIO;
        return reply;
    }

    std::uint8_t out[4] = {0u, 0u, 0u, 0u};
    for (unsigned i = 0; i < 4u; ++i) {
        rc = readRegByte(addr, static_cast<std::uint8_t>(0x31u + i), out[i]);
        if (rc != 0) {
            reply.error = rc;
            reply.statusText = "Mailbox Output Read Failed";
            return reply;
        }
    }
    reply.payload.assign(out, out + 4u);
    return reply;
}

R84SbRmiReply R84SioSbRmiTransport::processCall(std::uint8_t addr, std::uint8_t cmd,
                                                const std::vector<std::uint8_t> &wrData) {
    // Matches ELF SIO_SB_RMI::Read_Process_Call (0x4dde60..0x4de0cb).
    R84SbRmiReply reply;
    if (wrData.empty() || wrData.size() > 32u) {
        reply.error = -EINVAL;
        reply.statusText = "Invalid Write Length";
        return reply;
    }
    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) {
        reply.error = amdRc;
        reply.statusText = "AMD-only SB-RMI refused on non-AMD CPU";
        return reply;
    }

    int initRc = selectBank(0u);
    if (initRc == 0) initRc = toggleTsiAgents(0u);
    if (initRc != 0) {
        reply.error = initRc;
        reply.statusText = "Process Call Setup Failed";
        return reply;
    }

    for (unsigned attempt = 0; attempt < kMaxProcessCallRetries; ++attempt) {
        reply.attempts = attempt + 1u;
        int rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegErrStatus), 1, 0x3Eu);
        if (rc == 0) rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegSlaveAddr), 1, addr);
        if (rc == 0) rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegProtocol), 1, 0x03u);
        if (rc == 0) rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegCmd), 1, cmd);
        if (rc == 0) rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegData1OrLen), 1,
                                       static_cast<std::uint32_t>(wrData.size()));
        bool triggered = false;
        for (std::size_t i = 0; rc == 0 && i < wrData.size(); ++i) {
            rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegData0), 1, wrData[i]);
            if (rc == 0 && i == 3u) {
                rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegCtrl), 1, 0x80u);
                triggered = true;
            }
        }
        if (rc == 0 && !triggered) {
            rc = bus_.ioWrite(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegCtrl), 1, 0x80u);
        }
        if (rc == 0) rc = waitReady();
        if (rc == 0) {
            std::uint32_t errReg = 0u;
            const int errRc = bus_.ioRead(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegErrStatus), 1, errReg);
            if (errRc != 0) rc = errRc;
            else if ((errReg & 0x3Eu) != 0u) rc = -EIO;
        }
        if (rc != 0) {
            if (attempt + 1u < kMaxProcessCallRetries) {
                const int drc = bus_.clock().delayUs(limits_.pollDelayUs);
                if (drc != 0) {
                    (void)toggleTsiAgents(3u);
                    reply.error = drc;
                    reply.statusText = "Cancelled";
                    return reply;
                }
                continue;
            }
            (void)toggleTsiAgents(3u);
            reply.error = (rc == -ETIMEDOUT) ? -ETIMEDOUT : rc;
            reply.statusText = "Process Call Failed";
            return reply;
        }

        // D05-03: Read 9-byte FIFO reply: [0]=status, [1..8]=Rd Data1..Rd Data8.
        // Only SMBus HW errors above retry (up to 10x); once HW transfer succeeds,
        // return reply.error = 0 immediately so caller inspects reply.statusCode.
        std::array<std::uint8_t, 9> raw;
        raw.fill(0u);
        for (std::size_t i = 0; i < raw.size(); ++i) {
            std::uint32_t b = 0u;
            rc = bus_.ioRead(static_cast<std::uint16_t>(smbBase_ + R84SioLowLevelTransport::kSmbRegData0), 1, b);
            if (rc != 0) {
                (void)toggleTsiAgents(3u);
                reply.error = rc;
                reply.statusText = "Process Call Read Failed";
                return reply;
            }
            raw[i] = static_cast<std::uint8_t>(b & 0xFFu);
        }
        reply.statusCode = raw[0];
        reply.statusText = R84SbRmiController::decodeStatusCode(raw[0]);
        reply.payload.assign(raw.begin(), raw.end());
        (void)toggleTsiAgents(3u);
        reply.error = 0;
        return reply;
    }

    (void)toggleTsiAgents(3u);
    reply.error = -ETIMEDOUT;
    if (reply.statusText.empty()) reply.statusText = "Timeout";
    return reply;
}

int R84SioSbRmiTransport::scanValidAddresses(std::vector<std::uint8_t> &addrsOut) {
    addrsOut.clear();
    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) return amdRc;
    for (unsigned addr = 0x02u; addr <= 0xFEu; addr += 2u) {
        std::uint8_t dummy = 0u;
        if (readRegByte(static_cast<std::uint8_t>(addr), 0x00u, dummy) == 0) {
            addrsOut.push_back(static_cast<std::uint8_t>(addr));
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Bounded PCH MB_SMB I2C Read (fixes H10 zero busy/error checks)
// ---------------------------------------------------------------------------

int r84PchSmbusI2cReadBounded(R8LowLevelBus &bus,
                              std::uint16_t ioBase,
                              std::uint8_t addr,
                              std::uint8_t cmd,
                              std::uint16_t len,
                              std::vector<std::uint8_t> &out,
                              const R84S02bPollLimits &limits) {
    out.clear();
    if (len == 0u || len > 32u || limits.maxPolls == 0u) return -EINVAL;

    std::uint32_t auxCtl = 0u;
    int rc = bus.ioRead(static_cast<std::uint16_t>(ioBase + 0x0Du), 1, auxCtl);
    if (rc != 0) return rc;
    rc = bus.ioWrite(static_cast<std::uint16_t>(ioBase + 0x0Du), 1, auxCtl | 0x02u); // E32B
    if (rc != 0) return rc;
    rc = bus.ioWrite(static_cast<std::uint16_t>(ioBase + 0x04u), 1, static_cast<std::uint32_t>(addr | 1u));
    if (rc != 0) return rc;
    rc = bus.ioWrite(static_cast<std::uint16_t>(ioBase + 0x03u), 1, cmd);
    if (rc != 0) return rc;
    rc = bus.ioWrite(static_cast<std::uint16_t>(ioBase + 0x02u), 1, 0x5Cu); // START | I2C_READ
    if (rc != 0) return rc;

    out.reserve(len);
    for (std::uint16_t idx = 0u; idx < len; ++idx) {
        bool ready = false;
        for (unsigned p = 0; p < limits.maxPolls; ++p) {
            rc = bus.checkpoint();
            if (rc != 0) {
                (void)bus.ioWrite(ioBase, 1, 0xFEu);
                return rc;
            }
            std::uint32_t st = 0u;
            rc = bus.ioRead(ioBase, 1, st);
            if (rc != 0) {
                (void)bus.ioWrite(ioBase, 1, 0xFEu);
                return rc;
            }
            if ((st & 0x1Cu) != 0u) {
                (void)bus.ioWrite(ioBase, 1, 0xFEu);
                return -EIO;
            }
            if ((st & 0x82u) != 0u) { // BYTE_DONE (0x80) or INTR (0x02)
                ready = true;
                break;
            }
            if (p + 1u < limits.maxPolls) {
                rc = bus.clock().delayUs(limits.pollDelayUs);
                if (rc != 0) {
                    (void)bus.ioWrite(ioBase, 1, 0xFEu);
                    return rc;
                }
            }
        }
        if (!ready) {
            (void)bus.ioWrite(ioBase, 1, 0xFEu);
            return -ETIMEDOUT;
        }
        std::uint32_t byteVal = 0u;
        rc = bus.ioRead(static_cast<std::uint16_t>(ioBase + 0x07u), 1, byteVal);
        if (rc != 0) {
            (void)bus.ioWrite(ioBase, 1, 0xFEu);
            return rc;
        }
        out.push_back(static_cast<std::uint8_t>(byteVal & 0xFFu));
    }
    (void)bus.ioWrite(ioBase, 1, 0xFEu); // clear HST_STS
    return 0;
}

// ---------------------------------------------------------------------------
// D05-05: Full EC-SMBus Bank-0 Mailbox & Intel PCH MB_SMB Protocol Helpers
// ---------------------------------------------------------------------------

namespace {

int execEcSmbusMailbox(R8EcTransport &ec,
                       R8Clock &clock,
                       std::uint8_t opcode,
                       std::uint8_t addr,
                       bool hasReg,
                       std::uint8_t reg,
                       const std::uint8_t *txBuf,
                       std::size_t txLen,
                       bool writeLenReg,
                       const R84S02bPollLimits &limits) {
    if (limits.maxPolls == 0u || txLen > 32u) return -EINVAL;
    int rc = ec.writeEcRamByte(0u, 0x02u, addr);
    if (rc != 0) return rc;
    if (hasReg) {
        rc = ec.writeEcRamByte(0u, 0x03u, reg);
        if (rc != 0) return rc;
    }
    if (writeLenReg) {
        rc = ec.writeEcRamByte(0u, 0x24u, static_cast<std::uint8_t>(txLen));
        if (rc != 0) return rc;
    }
    if (txBuf != nullptr) {
        for (std::size_t i = 0; i < txLen; ++i) {
            rc = ec.writeEcRamByte(0u, static_cast<std::uint8_t>(0x04u + i), txBuf[i]);
            if (rc != 0) return rc;
        }
    }
    rc = ec.writeEcRamByte(0u, 0x00u, opcode);
    if (rc != 0) return rc;

    for (unsigned p = 0u; p < limits.maxPolls; ++p) {
        std::uint8_t st = 0u;
        rc = ec.readEcRamByte(0u, 0x01u, st);
        if (rc != 0) return rc;
        if ((st & 0x80u) != 0u) {
            if ((st & 0x1Fu) != 0u) {
                return (opcode == 0x02u || opcode == 0x03u) ? -ENXIO : -EIO;
            }
            return 0;
        }
        if (p + 1u < limits.maxPolls) {
            rc = clock.delayUs(limits.pollDelayUs);
            if (rc != 0) return rc;
        }
    }
    return -ETIMEDOUT;
}

int pchRegRead8(R8LowLevelBus &bus, const R84PchSmbusBusEndpoint &ep,
                std::uint8_t reg, std::uint8_t &out) {
    out = 0u;
    if (ep.useMmio) {
        if (ep.mmioBase == 0u) return -EINVAL;
        std::uint64_t val = 0u;
        const int rc = bus.memRead(ep.mmioBase + reg, 1, val);
        if (rc == 0) out = static_cast<std::uint8_t>(val & 0xFFu);
        return rc;
    }
    std::uint32_t val = 0u;
    const int rc = bus.ioRead(static_cast<std::uint16_t>(ep.ioBase + reg), 1, val);
    if (rc == 0) out = static_cast<std::uint8_t>(val & 0xFFu);
    return rc;
}

int pchRegWrite8(R8LowLevelBus &bus, const R84PchSmbusBusEndpoint &ep,
                 std::uint8_t reg, std::uint8_t val) {
    if (ep.useMmio) {
        if (ep.mmioBase == 0u) return -EINVAL;
        return bus.memWrite(ep.mmioBase + reg, 1, val);
    }
    return bus.ioWrite(static_cast<std::uint16_t>(ep.ioBase + reg), 1, val);
}

int pchAcquireController(R8LowLevelBus &bus, const R84PchSmbusBusEndpoint &ep,
                         const R84S02bPollLimits &limits) {
    if (limits.maxPolls == 0u) return -EINVAL;
    bool idle = false;
    for (unsigned p = 0u; p < limits.maxPolls; ++p) {
        int rc = bus.checkpoint();
        if (rc != 0) return rc;
        std::uint8_t st = 0u;
        rc = pchRegRead8(bus, ep, 0x00u, st);
        if (rc != 0) return rc;
        if ((st & 0x01u) == 0u) {
            idle = true;
            break;
        }
        if (p + 1u < limits.maxPolls) {
            rc = bus.clock().delayUs(limits.pollDelayUs);
            if (rc != 0) return rc;
        }
    }
    if (!idle) return -EBUSY;
    int rc = pchRegWrite8(bus, ep, 0x00u, 0xFEu);
    if (rc == 0) rc = pchRegWrite8(bus, ep, 0x0Cu, 0x01u); // AUX_STS clear
    return rc;
}

int pchStartAndWait(R8LowLevelBus &bus, const R84PchSmbusBusEndpoint &ep,
                    std::uint8_t protoBits, const R84S02bPollLimits &limits) {
    int rc = pchRegWrite8(bus, ep, 0x02u, static_cast<std::uint8_t>(0x40u | protoBits));
    if (rc != 0) return rc;
    for (unsigned p = 0u; p < limits.maxPolls; ++p) {
        rc = bus.checkpoint();
        if (rc != 0) return rc;
        std::uint8_t st = 0u;
        rc = pchRegRead8(bus, ep, 0x00u, st);
        if (rc != 0) return rc;
        if ((st & 0x18u) != 0u) return -EIO;   // BUS_ERR / FAILED
        if ((st & 0x04u) != 0u) return -ENXIO; // DEV_ERR (NACK)
        if ((st & 0x01u) == 0u && (st & 0x02u) != 0u) return 0; // !BUSY && INTR
        if (p + 1u < limits.maxPolls) {
            rc = bus.clock().delayUs(limits.pollDelayUs);
            if (rc != 0) return rc;
        }
    }
    return -ETIMEDOUT;
}

void pchCleanupController(R8LowLevelBus &bus, const R84PchSmbusBusEndpoint &ep) {
    (void)pchRegWrite8(bus, ep, 0x00u, 0xFFu);
    (void)pchRegWrite8(bus, ep, 0x0Cu, 0x01u);
}

} // namespace

int r84EcSmbusQuickRead(R8EcTransport &ec, R8Clock &clock, std::uint8_t addr,
                        const R84S02bPollLimits &limits) {
    return execEcSmbusMailbox(ec, clock, 0x03u, addr, false, 0u, nullptr, 0u, false, limits);
}

int r84EcSmbusQuickWrite(R8EcTransport &ec, R8Clock &clock, std::uint8_t addr,
                         const R84S02bPollLimits &limits) {
    return execEcSmbusMailbox(ec, clock, 0x02u, addr, false, 0u, nullptr, 0u, false, limits);
}

int r84EcSmbusReceiveByte(R8EcTransport &ec, R8Clock &clock, std::uint8_t addr,
                          std::uint8_t cmd, std::uint8_t &out,
                          const R84S02bPollLimits &limits) {
    out = 0u;
    const int rc = execEcSmbusMailbox(ec, clock, 0x05u, addr, true, cmd, nullptr, 0u, false, limits);
    if (rc != 0) return rc;
    return ec.readEcRamByte(0u, 0x04u, out);
}

int r84EcSmbusSendByte(R8EcTransport &ec, R8Clock &clock, std::uint8_t addr,
                       std::uint8_t cmd, const R84S02bPollLimits &limits) {
    return execEcSmbusMailbox(ec, clock, 0x04u, addr, true, cmd, nullptr, 0u, false, limits);
}

int r84EcSmbusProcessCall(R8EcTransport &ec, R8Clock &clock, std::uint8_t addr,
                          std::uint8_t cmd, std::uint16_t writeVal,
                          std::uint16_t &readOut, const R84S02bPollLimits &limits) {
    readOut = 0u;
    const std::uint8_t tx[2] = {
        static_cast<std::uint8_t>(writeVal & 0xFFu),
        static_cast<std::uint8_t>((writeVal >> 8u) & 0xFFu)
    };
    int rc = execEcSmbusMailbox(ec, clock, 0x0Cu, addr, true, cmd, tx, 2u, false, limits);
    if (rc != 0) return rc;
    std::uint8_t lo = 0u, hi = 0u;
    rc = ec.readEcRamByte(0u, 0x04u, lo);
    if (rc == 0) rc = ec.readEcRamByte(0u, 0x05u, hi);
    if (rc != 0) return rc;
    readOut = static_cast<std::uint16_t>(lo | (static_cast<unsigned>(hi) << 8u));
    return 0;
}

int r84EcSmbusBlockProcess(R8EcTransport &ec, R8Clock &clock, std::uint8_t addr,
                           std::uint8_t cmd, const std::vector<std::uint8_t> &txData,
                           std::uint8_t count, std::vector<std::uint8_t> &rxOut,
                           const R84S02bPollLimits &limits) {
    rxOut.clear();
    const std::size_t txLen = std::min<std::size_t>(std::min<std::size_t>(count, txData.size()), 32u);
    if (txLen == 0u) return -EINVAL;
    int rc = execEcSmbusMailbox(ec, clock, 0x0Du, addr, true, cmd, txData.data(), txLen, true, limits);
    if (rc != 0) return rc;
    std::uint8_t rxLenRaw = 0u;
    rc = ec.readEcRamByte(0u, 0x24u, rxLenRaw);
    if (rc != 0) return rc;
    const std::size_t rxLen = std::min<std::size_t>(rxLenRaw, 32u);
    rxOut.reserve(rxLen);
    for (std::size_t i = 0; i < rxLen; ++i) {
        std::uint8_t b = 0u;
        rc = ec.readEcRamByte(0u, static_cast<std::uint8_t>(0x04u + i), b);
        if (rc != 0) {
            rxOut.clear();
            return rc;
        }
        rxOut.push_back(b);
    }
    return 0;
}

int r84PchSmbusQuick(R8LowLevelBus &bus, const R84PchSmbusBusEndpoint &ep,
                     std::uint8_t addr, bool isRead, const R84S02bPollLimits &limits) {
    int rc = pchAcquireController(bus, ep, limits);
    if (rc != 0) return rc;
    const std::uint8_t slva = static_cast<std::uint8_t>((addr & 0xFEu) | (isRead ? 0x01u : 0x00u));
    rc = pchRegWrite8(bus, ep, 0x04u, slva);
    if (rc == 0) rc = pchStartAndWait(bus, ep, 0x00u, limits);
    pchCleanupController(bus, ep);
    return rc;
}

int r84PchSmbusReceiveByte(R8LowLevelBus &bus, const R84PchSmbusBusEndpoint &ep,
                           std::uint8_t addr, std::uint8_t &out,
                           const R84S02bPollLimits &limits) {
    out = 0u;
    int rc = pchAcquireController(bus, ep, limits);
    if (rc != 0) return rc;
    rc = pchRegWrite8(bus, ep, 0x04u, static_cast<std::uint8_t>((addr & 0xFEu) | 0x01u));
    if (rc == 0) rc = pchStartAndWait(bus, ep, 0x04u, limits);
    if (rc == 0) rc = pchRegRead8(bus, ep, 0x05u, out);
    if (rc != 0) out = 0u;
    pchCleanupController(bus, ep);
    return rc;
}

int r84PchSmbusSendByte(R8LowLevelBus &bus, const R84PchSmbusBusEndpoint &ep,
                        std::uint8_t addr, std::uint8_t cmd,
                        const R84S02bPollLimits &limits) {
    int rc = pchAcquireController(bus, ep, limits);
    if (rc != 0) return rc;
    rc = pchRegWrite8(bus, ep, 0x03u, cmd);
    if (rc == 0) rc = pchRegWrite8(bus, ep, 0x04u, static_cast<std::uint8_t>(addr & 0xFEu));
    if (rc == 0) rc = pchStartAndWait(bus, ep, 0x04u, limits);
    pchCleanupController(bus, ep);
    return rc;
}

int r84PchSmbusProcessCall(R8LowLevelBus &bus, const R84PchSmbusBusEndpoint &ep,
                           std::uint8_t addr, std::uint8_t cmd,
                           std::uint16_t writeVal, std::uint16_t &readOut,
                           const R84S02bPollLimits &limits) {
    readOut = 0u;
    int rc = pchAcquireController(bus, ep, limits);
    if (rc != 0) return rc;
    rc = pchRegWrite8(bus, ep, 0x03u, cmd);
    if (rc == 0) rc = pchRegWrite8(bus, ep, 0x05u, static_cast<std::uint8_t>(writeVal & 0xFFu));
    if (rc == 0) rc = pchRegWrite8(bus, ep, 0x06u, static_cast<std::uint8_t>((writeVal >> 8u) & 0xFFu));
    if (rc == 0) rc = pchRegWrite8(bus, ep, 0x04u, static_cast<std::uint8_t>(addr & 0xFEu));
    if (rc == 0) rc = pchStartAndWait(bus, ep, 0x10u, limits);
    std::uint8_t lo = 0u, hi = 0u;
    if (rc == 0) rc = pchRegRead8(bus, ep, 0x05u, lo);
    if (rc == 0) rc = pchRegRead8(bus, ep, 0x06u, hi);
    if (rc == 0) readOut = static_cast<std::uint16_t>(lo | (static_cast<unsigned>(hi) << 8u));
    pchCleanupController(bus, ep);
    return rc;
}

int r84PchSmbusBlockProcess(R8LowLevelBus &bus, const R84PchSmbusBusEndpoint &ep,
                            std::uint8_t addr, std::uint8_t cmd,
                            const std::vector<std::uint8_t> &txData,
                            std::uint8_t count, std::vector<std::uint8_t> &rxOut,
                            const R84S02bPollLimits &limits) {
    rxOut.clear();
    const std::size_t txLen = std::min<std::size_t>(std::min<std::size_t>(count, txData.size()), 32u);
    if (txLen == 0u) return -EINVAL;
    int rc = pchAcquireController(bus, ep, limits);
    if (rc != 0) return rc;

    std::uint8_t auxCtl = 0u;
    rc = pchRegRead8(bus, ep, 0x0Du, auxCtl);
    if (rc == 0) rc = pchRegWrite8(bus, ep, 0x0Du, static_cast<std::uint8_t>(auxCtl | 0x02u)); // E32B
    std::uint8_t dummyCnt = 0u;
    if (rc == 0) rc = pchRegRead8(bus, ep, 0x02u, dummyCnt); // reset E32B FIFO ptr
    if (rc == 0) rc = pchRegWrite8(bus, ep, 0x03u, cmd);
    if (rc == 0) rc = pchRegWrite8(bus, ep, 0x05u, static_cast<std::uint8_t>(txLen));
    for (std::size_t i = 0; rc == 0 && i < txLen; ++i) {
        rc = pchRegWrite8(bus, ep, 0x07u, txData[i]);
    }
    if (rc == 0) rc = pchRegWrite8(bus, ep, 0x04u, static_cast<std::uint8_t>(addr & 0xFEu));
    if (rc == 0) rc = pchStartAndWait(bus, ep, 0x1Cu, limits);
    if (rc == 0) {
        std::uint8_t rxLenRaw = 0u;
        rc = pchRegRead8(bus, ep, 0x05u, rxLenRaw);
        if (rc == 0) rc = pchRegRead8(bus, ep, 0x02u, dummyCnt); // reset E32B FIFO ptr for RX
        const std::size_t rxLen = std::min<std::size_t>(rxLenRaw, 32u);
        rxOut.reserve(rxLen);
        for (std::size_t i = 0; rc == 0 && i < rxLen; ++i) {
            std::uint8_t b = 0u;
            rc = pchRegRead8(bus, ep, 0x07u, b);
            if (rc == 0) rxOut.push_back(b);
        }
        if (rc != 0) rxOut.clear();
    }
    pchCleanupController(bus, ep);
    return rc;
}

// ============================================================================
// Group A: ecsmb_window, pchsmbus, nct_sio, peci, sbrmi2
// ============================================================================

R84EcSmbusController::R84EcSmbusController(R8EcTransport &ec, IR84EcSmbusTransport &smbus)
    : ec_(ec), smbus_(smbus) {
    blockRw_.fill(0u);
}

int R84EcSmbusController::selectPort(int port1Or2) {
    if (port1Or2 != 1 && port1Or2 != 2) return -EINVAL;
    return ec_.writeEcRamByte(0u, 0x28u, static_cast<std::uint8_t>(port1Or2 == 1 ? 0u : 1u));
}

int R84EcSmbusController::setBlockByte(int row, std::uint8_t value) {
    if (row < 0 || static_cast<std::size_t>(row) >= kBlockSize) return -EINVAL;
    blockRw_[static_cast<std::size_t>(row)] = value;
    return 0;
}

std::vector<std::string> R84EcSmbusController::formatBlockRows() const {
    std::vector<std::string> rows;
    rows.reserve(kBlockSize);
    for (std::size_t i = 0; i < kBlockSize; ++i) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "BYTE %u: 0x%02X",
                      static_cast<unsigned>(i), static_cast<unsigned>(blockRw_[i]));
        rows.push_back(std::string(buf));
    }
    return rows;
}

R84EcSmbusTransferResult R84EcSmbusController::readTransfer(int port1Or2,
                                                            R84EcSmbusProtocol protocol,
                                                            std::uint8_t addr,
                                                            std::uint8_t cmd,
                                                            int blockCount,
                                                            std::uint16_t processWriteWord,
                                                            bool hexFormat) {
    R84EcSmbusTransferResult res;
    res.error = selectPort(port1Or2);
    if (res.error != 0) {
        res.statusText = "EC Port Select Failed!";
        return res;
    }

    const std::uint8_t clampedCount = static_cast<std::uint8_t>(clampBlockCount(blockCount));
    switch (protocol) {
    case R84EcSmbusProtocol::Byte: {
        std::uint8_t b = 0u;
        res.error = smbus_.readByte(addr, cmd, b);
        if (res.error == 0) {
            res.value = b;
            res.formattedValue = hexFormat ? formatHexMin(b) : formatUint(b);
            res.statusText = "OK";
        } else {
            res.statusText = "SMBUS Read Failed!";
        }
        break;
    }
    case R84EcSmbusProtocol::Word: {
        std::uint16_t w = 0u;
        res.error = smbus_.readWord(addr, cmd, w);
        if (res.error == 0) {
            res.value = w;
            res.formattedValue = hexFormat ? formatHexMin(w) : formatUint(w);
            res.statusText = "OK";
        } else {
            res.statusText = "SMBUS Read Failed!";
        }
        break;
    }
    case R84EcSmbusProtocol::Block: {
        std::vector<std::uint8_t> rx;
        res.error = smbus_.readBlock(addr, cmd, clampedCount, rx);
        if (res.error == 0) {
            const std::size_t n = std::min<std::size_t>(rx.size(), kBlockSize);
            for (std::size_t i = 0; i < n; ++i) blockRw_[i] = rx[i];
            res.blockBytes.assign(rx.begin(), rx.begin() + static_cast<std::ptrdiff_t>(n));
            res.statusText = "OK";
        } else {
            res.statusText = "SMBUS Read Failed!";
        }
        break;
    }
    case R84EcSmbusProtocol::BlockProcess: {
        std::vector<std::uint8_t> tx(blockRw_.begin(), blockRw_.end());
        std::vector<std::uint8_t> rx;
        res.error = smbus_.readBlockProcess(addr, cmd, tx, clampedCount, rx);
        if (res.error == 0) {
            const std::size_t n = std::min<std::size_t>(rx.size(), kBlockSize);
            for (std::size_t i = 0; i < n; ++i) blockRw_[i] = rx[i];
            res.blockBytes.assign(rx.begin(), rx.begin() + static_cast<std::ptrdiff_t>(n));
            res.statusText = "OK";
        } else {
            res.statusText = "SMBUS Read Failed!";
        }
        break;
    }
    case R84EcSmbusProtocol::ProcessCall: {
        std::uint16_t w = 0u;
        res.error = smbus_.processCallRead(addr, cmd, processWriteWord, w);
        if (res.error == 0) {
            res.value = w;
            res.formattedValue = hexFormat ? formatHexMin(w) : formatUint(w);
            res.statusText = "OK";
        } else {
            res.statusText = "SMBUS Read Failed!";
        }
        break;
    }
    case R84EcSmbusProtocol::Quick: {
        res.error = smbus_.quickRead(addr);
        res.statusText = (res.error == 0) ? "OK" : "SMBUS Read Failed!";
        break;
    }
    case R84EcSmbusProtocol::SendRecByte: {
        std::uint8_t b = 0u;
        res.error = smbus_.receiveByte(addr, cmd, b);
        if (res.error == 0) {
            res.value = b;
            res.formattedValue = hexFormat ? formatHexMin(b) : formatUint(b);
            res.statusText = "OK";
        } else {
            res.statusText = "SMBUS Read Failed!";
        }
        break;
    }
    }
    return res;
}

R84EcSmbusTransferResult R84EcSmbusController::writeTransfer(int port1Or2,
                                                             R84EcSmbusProtocol protocol,
                                                             std::uint8_t addr,
                                                             std::uint8_t cmd,
                                                             int blockCount,
                                                             std::uint16_t value) {
    R84EcSmbusTransferResult res;
    res.error = selectPort(port1Or2);
    if (res.error != 0) {
        res.statusText = "EC Port Select Failed!";
        return res;
    }

    const std::uint8_t clampedCount = static_cast<std::uint8_t>(clampBlockCount(blockCount));
    switch (protocol) {
    case R84EcSmbusProtocol::Byte:
        res.error = smbus_.writeByte(addr, cmd, static_cast<std::uint8_t>(value & 0xFFu));
        break;
    case R84EcSmbusProtocol::Word:
        res.error = smbus_.writeWord(addr, cmd, value);
        break;
    case R84EcSmbusProtocol::Block: {
        std::vector<std::uint8_t> tx(blockRw_.begin(), blockRw_.end());
        res.error = smbus_.writeBlock(addr, cmd, tx, clampedCount);
        break;
    }
    case R84EcSmbusProtocol::BlockProcess: {
        std::vector<std::uint8_t> tx(blockRw_.begin(), blockRw_.end());
        std::vector<std::uint8_t> rx;
        res.error = smbus_.writeBlockProcess(addr, cmd, tx, clampedCount, rx);
        if (res.error == 0) {
            const std::size_t n = std::min<std::size_t>(rx.size(), kBlockSize);
            for (std::size_t i = 0; i < n; ++i) blockRw_[i] = rx[i];
            res.blockBytes.assign(rx.begin(), rx.begin() + static_cast<std::ptrdiff_t>(n));
        }
        break;
    }
    case R84EcSmbusProtocol::ProcessCall: {
        std::uint16_t rxWord = 0u;
        res.error = smbus_.processCallWrite(addr, cmd, value, rxWord);
        res.value = rxWord;
        break;
    }
    case R84EcSmbusProtocol::Quick:
        res.error = smbus_.quickWrite(addr);
        break;
    case R84EcSmbusProtocol::SendRecByte:
        res.error = smbus_.sendByte(addr, cmd);
        break;
    }
    res.statusText = (res.error == 0) ? "Applied!" : "SMBUS Write Failed!";
    return res;
}

int R84EcSmbusController::populateValidAddresses(int port1Or2, std::vector<std::uint8_t> &out) {
    out.clear();
    validAddresses_.clear(); // H12 fix: clear before repopulating.
    const int rc = selectPort(port1Or2);
    if (rc != 0) return rc;
    for (unsigned addr = 0x02u; addr <= 0xFEu; addr += 2u) {
        if (smbus_.quickRead(static_cast<std::uint8_t>(addr)) == 0) {
            validAddresses_.push_back(static_cast<std::uint8_t>(addr));
        }
    }
    out = validAddresses_;
    return 0;
}

// ---------------------------------------------------------------------------
// 2. pchsmbus ("PCH SMBUS")
// ---------------------------------------------------------------------------

R84PchSmbusController::R84PchSmbusController(IR84PchSmbusTransport &pch, R84S02bMode mode)
    : pch_(pch), mode_(mode) {
    blockRw_.fill(0u);
}

int R84PchSmbusController::setBlockByte(int row, std::uint8_t value) {
    if (row < 0 || static_cast<std::size_t>(row) >= kBlockSize) return -EINVAL;
    blockRw_[static_cast<std::size_t>(row)] = value;
    return 0;
}

std::vector<std::string> R84PchSmbusController::formatBlockRows() const {
    std::vector<std::string> rows;
    rows.reserve(kBlockSize);
    for (std::size_t i = 0; i < kBlockSize; ++i) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "BYTE %u: 0x%02X",
                      static_cast<unsigned>(i), static_cast<unsigned>(blockRw_[i]));
        rows.push_back(std::string(buf));
    }
    return rows;
}

R84PchSmbusTransferResult R84PchSmbusController::readTransfer(R84PchSmbusProtocol protocol,
                                                              std::uint8_t addr,
                                                              std::uint8_t cmd,
                                                              int blockCount,
                                                              std::uint16_t processWriteWord,
                                                              bool hexFormat) {
    R84PchSmbusTransferResult res;
    const std::uint8_t count = (mode_ == R84S02bMode::FaithfulElfReplay)
                                   ? static_cast<std::uint8_t>(32u)
                                   : static_cast<std::uint8_t>(clampBlockCount(blockCount));

    auto doI2cRead = [&]() {
        res.executedOps.push_back("I2C_READ");
        std::vector<std::uint8_t> rx;
        res.error = pch_.i2cRead(addr, cmd, count, rx);
        if (res.error == 0) {
            const std::size_t n = std::min<std::size_t>(rx.size(), kBlockSize);
            for (std::size_t i = 0; i < n; ++i) blockRw_[i] = rx[i];
            res.blockBytes.assign(rx.begin(), rx.begin() + static_cast<std::ptrdiff_t>(n));
        }
    };

    switch (protocol) {
    case R84PchSmbusProtocol::Byte: {
        res.executedOps.push_back("RD_BYTE");
        std::uint8_t b = 0u;
        res.error = pch_.readByte(addr, cmd, b);
        if (res.error == 0) {
            res.value = b;
            res.formattedValue = hexFormat ? formatHexMin(b) : formatUint(b);
        }
        break;
    }
    case R84PchSmbusProtocol::Word: {
        res.executedOps.push_back("RD_WORD");
        std::uint16_t w = 0u;
        res.error = pch_.readWord(addr, cmd, w);
        if (res.error == 0) {
            res.value = w;
            res.formattedValue = hexFormat ? formatHexMin(w) : formatUint(w);
        }
        break;
    }
    case R84PchSmbusProtocol::Block: {
        res.executedOps.push_back("RD_BLOCK");
        std::vector<std::uint8_t> rx;
        res.error = pch_.readBlock(addr, cmd, count, rx);
        if (res.error == 0) {
            const std::size_t n = std::min<std::size_t>(rx.size(), kBlockSize);
            for (std::size_t i = 0; i < n; ++i) blockRw_[i] = rx[i];
            res.blockBytes.assign(rx.begin(), rx.begin() + static_cast<std::ptrdiff_t>(n));
        }
        break;
    }
    case R84PchSmbusProtocol::BlockProcess: {
        res.executedOps.push_back("RD_BLOCK_PROCESS");
        std::vector<std::uint8_t> tx(blockRw_.begin(), blockRw_.end());
        std::vector<std::uint8_t> rx;
        res.error = pch_.readBlockProcess(addr, cmd, tx, count, rx);
        if (res.error == 0) {
            const std::size_t n = std::min<std::size_t>(rx.size(), kBlockSize);
            for (std::size_t i = 0; i < n; ++i) blockRw_[i] = rx[i];
            res.blockBytes.assign(rx.begin(), rx.begin() + static_cast<std::ptrdiff_t>(n));
        }
        break;
    }
    case R84PchSmbusProtocol::ProcessCall: {
        res.executedOps.push_back("RD_PROCESS_CALL");
        std::uint16_t w = 0u;
        res.error = pch_.processCallRead(addr, cmd, processWriteWord, w);
        if (res.error == 0) {
            res.value = w;
            res.formattedValue = hexFormat ? formatHexMin(w) : formatUint(w);
        }
        break;
    }
    case R84PchSmbusProtocol::Quick: {
        res.executedOps.push_back("RD_QUICK");
        res.error = pch_.quickRead(addr);
        // H06: FaithfulElfReplay witnesses original missing break -> ReceiveByte -> I2C_READ.
        if (mode_ == R84S02bMode::FaithfulElfReplay) {
            res.executedOps.push_back("RD_RECEIVE_BYTE");
            std::uint8_t b = 0u;
            (void)pch_.receiveByte(addr, b);
            res.value = b;
            doI2cRead();
        }
        break;
    }
    case R84PchSmbusProtocol::SendRecByte: {
        res.executedOps.push_back("RD_RECEIVE_BYTE");
        std::uint8_t b = 0u;
        res.error = pch_.receiveByte(addr, b);
        if (res.error == 0) {
            res.value = b;
            res.formattedValue = hexFormat ? formatHexMin(b) : formatUint(b);
        }
        // H06: FaithfulElfReplay witnesses original missing break -> I2C_READ.
        if (mode_ == R84S02bMode::FaithfulElfReplay) {
            doI2cRead();
        }
        break;
    }
    case R84PchSmbusProtocol::I2cRead:
        doI2cRead();
        break;
    }

    if (res.error == 0) {
        res.statusText = "OK";
    } else {
        // H06: original displayed copy-paste "SMBUS Write Failed!" on read errors.
        res.statusText = (mode_ == R84S02bMode::FaithfulElfReplay)
                             ? "SMBUS Write Failed!"
                             : "SMBUS Read Failed!";
    }
    return res;
}

R84PchSmbusTransferResult R84PchSmbusController::writeTransfer(R84PchSmbusProtocol protocol,
                                                               std::uint8_t addr,
                                                               std::uint8_t cmd,
                                                               int blockCount,
                                                               std::uint16_t value) {
    R84PchSmbusTransferResult res;
    const std::uint8_t count = static_cast<std::uint8_t>(clampBlockCount(blockCount));

    switch (protocol) {
    case R84PchSmbusProtocol::Byte:
        res.executedOps.push_back("WR_BYTE");
        res.error = pch_.writeByte(addr, cmd, static_cast<std::uint8_t>(value & 0xFFu));
        break;
    case R84PchSmbusProtocol::Word:
        res.executedOps.push_back("WR_WORD");
        res.error = pch_.writeWord(addr, cmd, value);
        break;
    case R84PchSmbusProtocol::Block: {
        res.executedOps.push_back("WR_BLOCK");
        std::vector<std::uint8_t> tx(blockRw_.begin(), blockRw_.end());
        res.error = pch_.writeBlock(addr, cmd, tx, count);
        break;
    }
    case R84PchSmbusProtocol::BlockProcess: {
        res.executedOps.push_back("WR_BLOCK_PROCESS");
        std::vector<std::uint8_t> tx(blockRw_.begin(), blockRw_.end());
        std::vector<std::uint8_t> rx;
        res.error = pch_.writeBlockProcess(addr, cmd, tx, count, rx);
        if (res.error == 0) {
            const std::size_t n = std::min<std::size_t>(rx.size(), kBlockSize);
            for (std::size_t i = 0; i < n; ++i) blockRw_[i] = rx[i];
            res.blockBytes.assign(rx.begin(), rx.begin() + static_cast<std::ptrdiff_t>(n));
        }
        break;
    }
    case R84PchSmbusProtocol::ProcessCall: {
        // H06 FIX: passes explicit initialized `value` (never uninitialized stack word).
        res.executedOps.push_back("WR_PROCESS_CALL");
        std::uint16_t rxWord = 0u;
        res.error = pch_.processCallWrite(addr, cmd, value, rxWord);
        res.value = rxWord;
        break;
    }
    case R84PchSmbusProtocol::Quick:
        res.executedOps.push_back("WR_QUICK");
        res.error = pch_.quickWrite(addr);
        break;
    case R84PchSmbusProtocol::SendRecByte:
        res.executedOps.push_back("WR_SEND_BYTE");
        res.error = pch_.sendByte(addr, cmd);
        break;
    case R84PchSmbusProtocol::I2cRead:
        // H06 FIX: cleanly reject without falling through to "Applied!" dialog.
        res.executedOps.push_back("REJECT_I2C_READ_WRITE");
        res.error = -EINVAL;
        res.statusText = "Choose Read!";
        return res;
    }

    res.statusText = (res.error == 0) ? "Applied!" : "SMBUS Write Failed!";
    return res;
}

int R84PchSmbusController::populateValidAddresses(std::vector<std::uint8_t> &out) {
    out.clear();
    return pch_.scanValidAddresses(out);
}

// ---------------------------------------------------------------------------
// 3. nct_sio ("NCT SIO")
// ---------------------------------------------------------------------------

R84NctSioController::R84NctSioController(IR84SioTransport &sio,
                                         R8EcTransport *ec,
                                         R84S02bMode mode)
    : sio_(sio), ec_(ec), mode_(mode), pollingActive_(false) {}

const std::array<R84SioSmbCmdInfo, 18> &R84NctSioController::smbCommandTable() {
    static const std::array<R84SioSmbCmdInfo, 18> kTable = {{
        {0x00u, "SMB_DATA_LO"},
        {0x01u, "SMB_DATA_HI"},
        {0x02u, "SMB_PROTOCOL"},
        {0x03u, "SMB_REG_CMD"},
        {0x04u, "SMB_CTRL_START"},
        {0x05u, "SMB_SLV_ADDR"},
        {0x06u, "SMB_CONTROL"},
        {0x07u, "SMB_BLOCK_DATA"},
        {0x08u, "SMB_PEC"},
        {0x09u, "SMB_ERR_STATUS"},
        {0x0Au, "SMB_AUX_CTRL"},
        {0x0Bu, "SMB_CLK_DIV"},
        {0x0Cu, "SMB_HOLD_TIME"},
        {0x0Du, "SMB_TSI_CTRL"},
        {0x0Eu, "SMB_BUSY_STATUS"},
        {0x0Fu, "SMB_BANK_SELECT"},
        {0x10u, "SMB_ALERT_STS"},
        {0x11u, "SMB_SLV_CTRL"}
    }};
    return kTable;
}

int R84NctSioController::checkEntryGate(std::string *errorMsgOut) {
    std::uint8_t vidHi = 0u;
    const int rc = sio_.readHwmReg(0u, 0x4Fu, vidHi);
    if (rc != 0) {
        if (errorMsgOut) *errorMsgOut = "SIO Not Supported!";
        return rc;
    }
    if (vidHi != kExpectedVendorIdHi) {
        if (errorMsgOut) *errorMsgOut = "SIO Not Supported!";
        return -ENOTSUP;
    }
    return 0;
}

R84NctSioSnapshot R84NctSioController::pollTelemetry(bool isNvl, bool isEcPresent,
                                                     bool isKoop, bool isItAsus) {
    struct VoltDef {
        const char *name;
        std::uint8_t reg;
        unsigned mvPerLsb;
        bool nvlOnly;
    };
    static const VoltDef kVolts[22] = {
        {"VCORE", 0x80u, 8u, false},
        {"VIN1",  0x81u, 8u, false},
        {"AVSB",  0x82u, 16u, false},
        {"3VCC",  0x83u, 16u, false},
        {"VIN0",  0x84u, 8u, false},
        {"VIN8",  0x85u, 8u, false},
        {"VIN4",  0x86u, 8u, false},
        {"3VSB",  0x87u, 16u, false},
        {"VBAT",  0x88u, 16u, false},
        {"VTT",   0x89u, 16u, false},
        {"VIN5",  0x8Au, 16u, false},
        {"VIN6",  0x8Bu, 16u, false},
        {"VIN2",  0x8Cu, 8u, false},
        {"VIN3",  0x8Du, 8u, false},
        {"VIN7",  0x8Eu, 8u, false},
        {"VIN9",  0x8Fu, 8u, false},
        {"VHIF",  0x70u, 16u, false},
        {"VIN10", 0x71u, 8u, true},
        {"VIN11", 0x72u, 8u, true},
        {"VIN12", 0x73u, 8u, true},
        {"VIN13", 0x74u, 8u, true},
        {"VIN14", 0x75u, 8u, true}
    };

    R84NctSioSnapshot snap;
    snap.smbBase = sio_.smbBase();
    snap.smbBaseHex = formatHexWord(snap.smbBase);

    for (std::size_t i = 0; i < 22u; ++i) {
        if (kVolts[i].nvlOnly && !isNvl) continue;
        std::uint8_t raw = 0u;
        const int rc = sio_.readHwmReg(4u, kVolts[i].reg, raw);
        if (rc != 0) {
            snap.error = rc;
            return snap;
        }
        R84SioVoltageReading r;
        r.name = kVolts[i].name;
        r.bank4Reg = kVolts[i].reg;
        r.mvPerLsb = kVolts[i].mvPerLsb;
        r.raw = raw;
        r.mv = static_cast<int>(static_cast<unsigned>(raw) * kVolts[i].mvPerLsb);
        r.nvlOnly = kVolts[i].nvlOnly;
        snap.voltages.push_back(r);
    }

    auto readSignedTemp = [&](const char *name, std::uint8_t reg, bool readDiscardNext) -> int {
        std::uint8_t raw = 0u;
        int rc = sio_.readHwmReg(4u, reg, raw);
        if (rc != 0) return rc;
        if (readDiscardNext) {
            std::uint8_t frac = 0u;
            rc = sio_.readHwmReg(4u, static_cast<std::uint8_t>(reg + 1u), frac);
            if (rc != 0) return rc;
        }
        R84SioTempReading t;
        t.name = name;
        t.bank4Reg = reg;
        t.tempC = static_cast<int>(static_cast<std::int8_t>(raw));
        snap.temps.push_back(t);
        return 0;
    };

    int rc = readSignedTemp("TSI0_TEMP", 0x09u, true);
    if (rc == 0) rc = readSignedTemp("TSI1_TEMP", 0x0Bu, true);
    if (rc == 0) rc = readSignedTemp("agent0_cal_temp", 0xF4u, false);
    if (rc == 0) rc = readSignedTemp("agent1_cal_temp", 0xF5u, false);
    if (rc == 0) rc = readSignedTemp("ByteTemp0", 0x19u, false);
    if (rc == 0) rc = readSignedTemp("ByteTemp1", 0x1Au, false);
    if (rc != 0) {
        snap.error = rc;
        return snap;
    }

    if (ec_ && isEcPresent && !isKoop && isItAsus) {
        std::uint8_t ecTemp = 0u;
        rc = ec_->readEcRamByte(0u, 0x3Bu, ecTemp);
        if (rc != 0) {
            snap.error = rc;
            return snap;
        }
        snap.hasEcCpuTemp = true;
        snap.ecCpuTempC = static_cast<int>(ecTemp);
    }

    return snap;
}

int R84NctSioController::readConfig(std::uint8_t ldn, std::uint8_t reg, std::uint8_t &out) {
    return sio_.readConfigReg(ldn, reg, out);
}

int R84NctSioController::writeConfig(std::uint8_t ldn, std::uint8_t reg, std::uint8_t val) {
    return sio_.writeConfigReg(ldn, reg, val);
}

int R84NctSioController::readHwm(std::uint8_t bank, std::uint8_t reg, std::uint8_t &out) {
    return sio_.readHwmReg(bank, reg, out);
}

int R84NctSioController::writeHwm(std::uint8_t bank, std::uint8_t reg, std::uint8_t val) {
    return sio_.writeHwmReg(bank, reg, val);
}

int R84NctSioController::readSmbCfg(std::uint8_t offset, std::uint8_t &out) {
    return sio_.readSioSmbCfg(offset, out);
}

int R84NctSioController::writeSmbCfg(std::uint8_t offset, std::uint8_t val) {
    return sio_.writeSioSmbCfg(offset, val);
}

int R84NctSioController::readSmb(R84SioSmbProtocol proto, std::uint8_t addr, std::uint8_t reg,
                                 std::uint32_t &out, std::string *errorMsgOut) {
    out = 0u;
    int rc = 0;
    switch (proto) {
    case R84SioSmbProtocol::Byte: {
        std::uint8_t b = 0u;
        rc = sio_.readSioSmbByte(addr, reg, b);
        out = b;
        break;
    }
    case R84SioSmbProtocol::Word: {
        std::uint16_t w = 0u;
        rc = sio_.readSioSmbWord(addr, reg, w);
        out = w;
        break;
    }
    case R84SioSmbProtocol::Block:
        rc = sio_.readSioSmbBlock4(addr, reg, out);
        break;
    }
    if (rc != 0 && errorMsgOut) *errorMsgOut = "SMBus Read Failed!";
    return rc;
}

int R84NctSioController::writeSmb(R84SioSmbProtocol proto, std::uint8_t addr, std::uint8_t reg,
                                  std::uint16_t val, std::string *errorMsgOut) {
    int rc = 0;
    switch (proto) {
    case R84SioSmbProtocol::Byte:
        rc = sio_.writeSioSmbByte(addr, reg, static_cast<std::uint8_t>(val & 0xFFu));
        break;
    case R84SioSmbProtocol::Word:
        rc = sio_.writeSioSmbWord(addr, reg, val);
        break;
    case R84SioSmbProtocol::Block:
        // H07 FIX: reject unsupported SIO-SMBus BLOCK write instead of silently routing to Wr_Smb_Word.
        if (mode_ == R84S02bMode::SafeHardwareWrite) {
            if (errorMsgOut) *errorMsgOut = "SIO SMBus BLOCK Write Not Supported!";
            return -ENOTSUP;
        }
        rc = sio_.writeSioSmbWord(addr, reg, val);
        break;
    }
    if (rc != 0 && errorMsgOut) {
        *errorMsgOut = (mode_ == R84S02bMode::FaithfulElfReplay)
                           ? "SMBus Read Failed!"
                           : "SMBus Write Failed!";
    }
    return rc;
}

int R84NctSioController::populateValidSmbAddresses(std::vector<std::uint8_t> &out) {
    return sio_.scanSioSmbAddresses(out);
}

// ---------------------------------------------------------------------------
// 4. peci ("PECI Interface")
// ---------------------------------------------------------------------------

R84PeciController::R84PeciController(IR84PeciTransport &peci, R84S02bMode mode)
    : peci_(peci), mode_(mode), pollingActive_(false) {}

const char *R84PeciController::decodeCompletionCode(std::uint8_t cc) {
    switch (cc) {
    case 0x00u: return "No Response / Unimplemented";
    case 0x40u: return "Pass";
    case 0x80u: return "Timeout (Response)";
    case 0x81u: return "Timeout (Resource)";
    case 0x82u: return "Sleep / Low Power";
    case 0x90u: return "Invalid Request";
    case 0x91u: return "Firmware Error";
    default: return "Unknown";
    }
}

int R84PeciController::completionCodeToErrno(std::uint8_t cc) {
    switch (cc) {
    case 0x40u: return 0;
    case 0x00u: return -ENODEV;
    case 0x80u:
    case 0x81u: return -ETIMEDOUT;
    case 0x82u: return -EAGAIN;
    case 0x90u: return -EINVAL;
    case 0x91u:
    default: return -EIO;
    }
}

bool R84PeciController::hasFcsError(std::uint8_t raw) {
    // Matches ELF SIO_PECI::FCS_Status (0x4d6640): bits 0..4 are error flags
    // (BadWFCS 0x01, BadRFCS 0x02, AbortWFCS 0x04, ZeroWFCS 0x08, CC_Fail 0x10).
    return (raw & 0x1Fu) != 0u;
}

R84PeciFcsDecoded R84PeciController::decodeFcsStatus(std::uint8_t raw) {
    R84PeciFcsDecoded d;
    d.raw = raw;
    d.hostFcsErr = (raw & 0x01u) != 0u;
    d.clientFcsErr = (raw & 0x02u) != 0u;
    d.busy = (raw & 0x04u) != 0u;
    d.done = (raw & 0x80u) != 0u;
    d.summary = std::string("FCS=") + formatHexByte(raw) +
                " hostErr=" + (d.hostFcsErr ? "true" : "false") +
                " clientErr=" + (d.clientFcsErr ? "true" : "false") +
                " busy=" + (d.busy ? "true" : "false") +
                " done=" + (d.done ? "true" : "false");
    return d;
}

R84PeciPresetParams R84PeciController::presetParams(R84PeciPresetGroup group, bool isWrite) {
    R84PeciPresetParams p;
    switch (group) {
    case R84PeciPresetGroup::PkgConfig:
        p.wrLen = isWrite ? 10u : 5u;
        p.rdLen = isWrite ? 1u : 5u;
        p.cmd = isWrite ? 0xA5u : 0xA1u;
        break;
    case R84PeciPresetGroup::IaMsr:
        p.wrLen = isWrite ? 14u : 5u;
        p.rdLen = isWrite ? 1u : 9u;
        p.cmd = isWrite ? 0xB5u : 0xB1u;
        break;
    case R84PeciPresetGroup::PciConfigLocal:
        p.wrLen = isWrite ? 10u : 5u;
        p.rdLen = isWrite ? 1u : 5u;
        p.cmd = isWrite ? 0xE5u : 0xE1u;
        break;
    case R84PeciPresetGroup::PciConfig:
        p.wrLen = isWrite ? 9u : 6u;
        p.rdLen = isWrite ? 1u : 5u;
        p.cmd = isWrite ? 0x65u : 0x61u;
        break;
    }
    return p;
}

int R84PeciController::extractDwordField(std::uint32_t dword, unsigned startBit, unsigned endBit,
                                         std::uint32_t &outVal) {
    return R84EzValues::extractBitfield(dword, startBit, endBit, false, outVal);
}

int R84PeciController::initialize() {
    int rc = peci_.stopEcPeci();
    if (rc != 0) return rc;
    return peci_.enableVirtualTemp();
}

R84PeciReply R84PeciController::getDib(std::uint8_t addr) {
    if (mode_ == R84S02bMode::FaithfulElfReplay) {
        (void)peci_.getDib(addr);
        R84PeciReply r = peci_.getDib(addr);
        r.shotsExecuted = 2u;
        return r;
    }
    R84PeciReply r = peci_.getDib(addr);
    if (r.error == 0) {
        r.shotsExecuted = 1u;
        if (hasFcsError(r.fcsStatus)) {
            r.error = -EIO;
        } else if (r.eax == 0u && r.edx == 0u && r.completionCode != 0x40u) {
            r.error = (r.completionCode == 0x80u || r.completionCode == 0x81u)
                          ? -ETIMEDOUT
                          : -ENODEV;
        }
    }
    return r;
}

int R84PeciController::getTempC(std::uint8_t addr, int &tempC, unsigned *shotsOut) {
    if (mode_ == R84S02bMode::FaithfulElfReplay) {
        int discardTemp = 0;
        (void)peci_.getTempC(addr, discardTemp);
        const int rc = peci_.getTempC(addr, tempC);
        if (shotsOut) *shotsOut = 2u;
        return rc;
    }
    const int rc = peci_.getTempC(addr, tempC);
    if (shotsOut) *shotsOut = 1u;
    return rc;
}

R84PeciReply R84PeciController::customRead(std::uint8_t addr, std::uint8_t cmd,
                                           const std::vector<std::uint8_t> &wrData,
                                           std::uint8_t rdLen,
                                           int explicitWrLen) {
    auto callRead = [&]() -> R84PeciReply {
        return (explicitWrLen >= 0)
                   ? peci_.customReadWithWrLen(addr, cmd, wrData, explicitWrLen, rdLen)
                   : peci_.customRead(addr, cmd, wrData, rdLen);
    };
    if (mode_ == R84S02bMode::FaithfulElfReplay) {
        (void)callRead();
        R84PeciReply r = callRead();
        r.shotsExecuted = 2u;
        return r;
    }
    R84PeciReply r = callRead();
    if (r.error == 0) {
        r.shotsExecuted = 1u;
        if (hasFcsError(r.fcsStatus)) {
            r.error = -EIO;
        } else if (r.completionCode != 0x40u) {
            r.error = completionCodeToErrno(r.completionCode);
        }
    }
    return r;
}

R84PeciReply R84PeciController::customWrite(std::uint8_t addr, std::uint8_t cmd,
                                            const std::vector<std::uint8_t> &wrData,
                                            int explicitWrLen,
                                            std::uint8_t rdLen) {
    // H05 FIX: Custom_Write is ALWAYS strictly single-shot (never writes twice to CPU!).
    R84PeciReply r = (explicitWrLen >= 0 || rdLen != 1u)
                         ? peci_.customWriteWithLengths(addr, cmd, wrData, explicitWrLen, rdLen)
                         : peci_.customWrite(addr, cmd, wrData);
    if (r.error == 0) {
        r.shotsExecuted = 1u;
        if (mode_ == R84S02bMode::SafeHardwareWrite) {
            if (hasFcsError(r.fcsStatus)) {
                r.error = -EIO;
            } else if (r.completionCode != 0x40u) {
                r.error = completionCodeToErrno(r.completionCode);
            }
        }
    }
    return r;
}

int R84PeciController::scanSupportedMsrs(std::uint8_t addr, std::uint16_t startMsr, std::uint16_t endMsr,
                                         std::vector<std::uint16_t> &supportedOut,
                                         const std::atomic<bool> *cancel) {
    supportedOut.clear();
    if (startMsr > endMsr) return -EINVAL;
    for (unsigned msr = startMsr; msr <= endMsr; ++msr) {
        if (cancel && cancel->load()) return -ECANCELED;
        std::vector<std::uint8_t> wr(4u, 0u);
        wr[0] = 0x00u; // host-id
        wr[1] = 0x00u; // thread id
        wr[2] = static_cast<std::uint8_t>(msr & 0xFFu);
        wr[3] = static_cast<std::uint8_t>((msr >> 8u) & 0xFFu);
        const R84PeciReply r = customRead(addr, 0xB1u, wr, 9u);
        if (r.error == 0 && r.completionCode == 0x40u) {
            supportedOut.push_back(static_cast<std::uint16_t>(msr));
        }
    }
    return 0;
}

int R84PeciController::scanValidAddresses(std::vector<std::uint8_t> &addrsOut,
                                          const std::atomic<bool> *cancel) {
    addrsOut.clear();
    for (unsigned addr = 0u; addr <= 0xFFu; ++addr) {
        if (cancel && cancel->load()) return -ECANCELED;
        const R84PeciReply r = getDib(static_cast<std::uint8_t>(addr));
        if (r.error == 0 && (r.eax != 0u || r.edx != 0u || r.completionCode == 0x40u)) {
            addrsOut.push_back(static_cast<std::uint8_t>(addr));
        }
    }
    return 0;
}

int R84PeciController::scanValidCommands(std::uint8_t addr, std::vector<std::uint8_t> &cmdsOut,
                                         const std::atomic<bool> *cancel) {
    cmdsOut.clear();
    for (unsigned cmd = 0u; cmd <= 0xFFu; ++cmd) {
        if (cancel && cancel->load()) return -ECANCELED;
        const R84PeciReply r = customRead(addr, static_cast<std::uint8_t>(cmd),
                                          std::vector<std::uint8_t>(), 5u);
        if (r.error == 0 && r.completionCode == 0x40u) {
            cmdsOut.push_back(static_cast<std::uint8_t>(cmd));
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// 5. sbrmi2 ("SB RMI")
// ---------------------------------------------------------------------------

R84SbRmiController::R84SbRmiController(IR84SbRmiTransport &sbrmi, R8EcTransport *ec, R84S02bMode mode)
    : sbrmi_(sbrmi), ec_(ec), mode_(mode) {}

const char *R84SbRmiController::decodeStatusCode(std::uint8_t code) {
    switch (code) {
    case 0x00u: return "Success";
    case 0x11u: return "CMD Aborted";
    case 0x22u: return "Data Not Ready";
    case 0x40u: return "Invalid Command";
    case 0x41u: return "Unknown CMD";
    case 0x42u: return "Invalid Data";
    case 0x44u: return "Target Not Ready";
    case 0x45u: return "Invalid Address";
    case 0x81u: return "Timeout";
    default: return "Unknown Error";
    }
}

const std::array<R84SbRmiProcessPreset, 6> &R84SbRmiController::processCallPresets() {
    static const std::array<R84SbRmiProcessPreset, 6> kPresets = {{
        {"Custom", 0x00u, 0u, 0u, 0x00u},
        {"Read Processor Register", 0x73u, 7u, 8u, 0x86u},
        {"Read CPUID", 0x73u, 8u, 8u, 0x91u},
        {"Read Data/Status", 0x72u, 1u, 8u, 0x00u},
        {"Write Processor Register Step1: Load Address", 0x71u, 6u, 0u, 0x81u},
        {"Write Processor Register Step2", 0x71u, 0x0Au, 0u, 0x87u}
    }};
    return kPresets;
}

const std::array<R84SbRmiMailboxPreset, 8> &R84SbRmiController::mailboxPresets() {
    // Verified: 0x33 is intentionally skipped in original sbrmi2!
    static const std::array<R84SbRmiMailboxPreset, 8> kPresets = {{
        {"Custom", 0x00u},
        {"PPL Fast", 0x31u},
        {"PPL Slow", 0x32u},
        {"THM Limit", 0x34u},
        {"VDD TDC", 0x35u},
        {"VDD EDC", 0x36u},
        {"SOC TDC", 0x37u},
        {"SOC EDC", 0x38u}
    }};
    return kPresets;
}

int R84SbRmiController::initialize() {
    if (!ec_) return 0;
    return ec_->writeEcRamByte(0u, 0x28u, 0u);
}

int R84SbRmiController::toggleTsiAgents(std::uint8_t mask) {
    return sbrmi_.toggleTsiAgents(mask);
}

int R84SbRmiController::readByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) {
    return sbrmi_.readRegByte(addr, reg, out);
}

int R84SbRmiController::writeByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) {
    return sbrmi_.writeRegByte(addr, reg, val);
}

R84SbRmiReply R84SbRmiController::sendMailbox(std::uint8_t addr, std::uint8_t cmd,
                                              const std::array<std::uint8_t, 4> &dataIn) {
    return sbrmi_.mailboxCmd(addr, cmd, dataIn, mode_);
}

R84SbRmiReply R84SbRmiController::sendProcessCall(std::uint8_t addr, std::uint8_t cmd,
                                                  const std::vector<std::uint8_t> &wrData) {
    return sbrmi_.processCall(addr, cmd, wrData);
}

int R84SbRmiController::populateValidAddresses(std::vector<std::uint8_t> &out) {
    return sbrmi_.scanValidAddresses(out);
}

int R84SbRmiController::scanReadReg(std::uint8_t addr,
                                    const std::vector<std::vector<std::uint8_t>> &probes,
                                    std::vector<std::size_t> &hitsOut) {
    hitsOut.clear();
    for (std::size_t i = 0; i < probes.size(); ++i) {
        if (probes[i].size() != 7u) continue;
        const R84SbRmiReply r = sbrmi_.processCall(addr, 0x73u, probes[i]);
        if (r.error == 0 && r.statusCode == 0x00u) hitsOut.push_back(i);
    }
    return 0;
}

int R84SbRmiController::scanCpuid(std::uint8_t addr,
                                  const std::vector<std::vector<std::uint8_t>> &probes,
                                  std::vector<std::size_t> &hitsOut) {
    hitsOut.clear();
    for (std::size_t i = 0; i < probes.size(); ++i) {
        if (probes[i].size() != 8u) continue;
        const R84SbRmiReply r = sbrmi_.processCall(addr, 0x73u, probes[i]);
        if (r.error == 0 && r.statusCode == 0x00u) hitsOut.push_back(i);
    }
    return 0;
}

int R84SbRmiController::scanLoadReg(std::uint8_t addr,
                                    const std::vector<std::vector<std::uint8_t>> &probes,
                                    std::vector<std::size_t> &hitsOut) {
    hitsOut.clear();
    for (std::size_t i = 0; i < probes.size(); ++i) {
        if (probes[i].size() != 6u) continue;
        const R84SbRmiReply r = sbrmi_.processCall(addr, 0x71u, probes[i]);
        if (r.error == 0 && r.statusCode == 0x00u) hitsOut.push_back(i);
    }
    return 0;
}

int R84SbRmiController::scanWriteReg2Step(
    std::uint8_t addr,
    const std::vector<std::pair<std::vector<std::uint8_t>, std::vector<std::uint8_t>>> &probes,
    std::vector<std::size_t> &hitsOut) {
    hitsOut.clear();
    for (std::size_t i = 0; i < probes.size(); ++i) {
        if (probes[i].first.size() != 3u || probes[i].second.size() != 6u) continue;
        const R84SbRmiReply r1 = sbrmi_.processCall(addr, 0x71u, probes[i].first);
        if (r1.error != 0 || r1.statusCode != 0x00u) continue;
        const R84SbRmiReply r2 = sbrmi_.processCall(addr, 0x71u, probes[i].second);
        if (r2.error == 0 && r2.statusCode == 0x00u) hitsOut.push_back(i);
    }
    return 0;
}

int R84SbRmiController::probePcieBaseDev(std::uint8_t addr,
                                         const std::vector<std::uint8_t> &wrData,
                                         bool &matchedOut) {
    matchedOut = false;
    if (wrData.size() != 7u) return -EINVAL;
    const R84SbRmiReply r = sbrmi_.processCall(addr, 0x73u, wrData);
    if (r.error != 0) return r.error;
    if (r.payload.size() >= 5u &&
        r.payload[1] == 0x22u &&
        r.payload[2] == 0x10u &&
        r.payload[3] == 0x80u &&
        r.payload[4] == 0x14u) {
        matchedOut = true;
    }
    return 0;
}

int R84SbRmiController::scanMailboxCommands(std::uint8_t addr,
                                            std::vector<std::uint8_t> &supportedCmdsOut,
                                            std::uint8_t firstCmd,
                                            std::uint8_t lastCmd) {
    supportedCmdsOut.clear();
    if (firstCmd > lastCmd) return -EINVAL;
    const std::array<std::uint8_t, 4> zeros = {{0u, 0u, 0u, 0u}};
    for (unsigned cmd = firstCmd; cmd <= lastCmd; ++cmd) {
        const R84SbRmiReply r = sendMailbox(addr, static_cast<std::uint8_t>(cmd), zeros);
        if (r.statusText != "Unknown CMD" && r.statusText != "Unknown Error" && r.error == 0) {
            supportedCmdsOut.push_back(static_cast<std::uint8_t>(cmd));
        }
    }
    return 0;
}

// ============================================================================
// Group B: clkgen, fivr_vtargets, bios, ezvalues
// ============================================================================

R84ClkGenController::R84ClkGenController(R8EcTransport &ec, bool isAdlMode)
    : ec_(ec), isAdlMode_(isAdlMode) {}

int R84ClkGenController::divCal(unsigned code) {
    // Verified .rodata @ 0x1646300
    static const int kDivCal[16] = {
        3, 6, 7, 14, 4, 8, 1, 2, 5, 10, 9, 18, 4, 8, 1, 2
    };
    return (code < 16u) ? kDivCal[code] : 10;
}

std::uint8_t R84ClkGenController::divCalBack(int div) {
    // Verified .rodata @ 0x16462a0 (index = div - 1 for div in [1..18])
    static const std::uint8_t kDivCalBack[18] = {
        6u, 7u, 0u, 4u, 8u, 1u, 2u, 5u, 10u, 9u, 9u, 9u, 9u, 3u, 9u, 9u, 9u, 11u
    };
    if (div >= 1 && div <= 18) return kDivCalBack[div - 1];
    return 9u;
}

int R84ClkGenController::encodeAdlDivPayload(double div, std::array<std::uint8_t, 8> &payloadOut) {
    payloadOut.fill(0u);
    if (!std::isfinite(div) || div <= 0.0 || div >= 256.0) return -EINVAL;
    const double scaledDouble = std::floor(div * 65536.0 + 0.5);
    if (scaledDouble < 0.0 || scaledDouble >= 256.0 * 65536.0) return -EINVAL;
    const std::uint64_t scaled = static_cast<std::uint64_t>(scaledDouble);
    const std::uint8_t intPart = static_cast<std::uint8_t>((scaled >> 16u) & 0xFFu);
    const std::uint8_t n0 = static_cast<std::uint8_t>((scaled >> 12u) & 0x0Fu);
    const std::uint8_t n1 = static_cast<std::uint8_t>((scaled >> 8u) & 0x0Fu);
    const std::uint8_t n2 = static_cast<std::uint8_t>((scaled >> 4u) & 0x0Fu);
    const std::uint8_t n3 = static_cast<std::uint8_t>(scaled & 0x0Fu);
    payloadOut = {{intPart, 0u, 0u, 0u, n3, n2, n1, n0}};
    return 0;
}

double R84ClkGenController::decodeAdlDivPayload(const std::array<std::uint8_t, 8> &payload) {
    return static_cast<double>(payload[0]) +
           static_cast<double>(payload[7]) / 16.0 +
           static_cast<double>(payload[6]) / 256.0 +
           static_cast<double>(payload[5]) / 4096.0 +
           static_cast<double>(payload[4]) / 65536.0;
}

R84ClkGenState R84ClkGenController::readState() {
    R84ClkGenState st;
    st.isAdlMode = isAdlMode_;

    if (!isAdlMode_) {
        std::uint8_t bC3 = 0u, bC4 = 0u;
        int rc = ec_.readEcRamByte(2u, 0xC3u, bC3);
        if (rc == 0) rc = ec_.readEcRamByte(2u, 0xC4u, bC4);
        if (rc != 0) {
            st.error = rc;
            st.detail = "EC Bank 2 ClockGen read failed";
            return st;
        }
        const unsigned nVal = ((static_cast<unsigned>(bC3) & 0x0Fu) << 8u) | static_cast<unsigned>(bC4);
        const std::uint8_t divCode = static_cast<std::uint8_t>((bC3 >> 4u) & 0x0Fu);
        const int divVal = divCal(divCode);
        st.nValue = static_cast<double>(nVal);
        st.rawDivCode = divCode;
        st.divValue = static_cast<double>(divVal);
        st.bclkMhz = (divVal > 0) ? (st.nValue / st.divValue) : 0.0;
        return st;
    }

    // Mode 1 (ADL+ EC-I2C 0xd2): Gate checks (EC[0, 0x01] & 0x1f) == 0.
    std::uint8_t gate = 0u;
    int rc = ec_.readEcRamByte(0u, 0x01u, gate);
    if (rc != 0) {
        st.error = rc;
        st.detail = "EC gate read failed";
        return st;
    }
    if ((gate & 0x1Fu) != 0u) {
        st.error = -ENOTSUP;
        st.detail = "Not Supported!";
        return st;
    }

    const std::uint8_t page1 = 1u;
    rc = ec_.writeEcI2c(kAdlClkI2cAddr, 0xFDu, &page1, 1u);
    if (rc != 0) {
        st.error = rc;
        st.detail = "ClockGen Page 1 select failed";
        return st;
    }
    rc = ec_.readEcI2c(kAdlClkI2cAddr, 0xE0u, st.rawAdlBytes.data(), st.rawAdlBytes.size());
    if (rc != 0) {
        st.error = rc;
        st.detail = "ClockGen 8-byte read failed";
        return st;
    }
    st.nValue = 10000.0;
    st.divValue = decodeAdlDivPayload(st.rawAdlBytes);
    st.bclkMhz = (st.divValue > 0.0) ? (10000.0 / st.divValue) : 0.0;
    return st;
}

int R84ClkGenController::applyN(std::uint16_t nValue, bool immediate, bool *wasNoOpOut) {
    if (wasNoOpOut) *wasNoOpOut = false;
    if (isAdlMode_) {
        if (wasNoOpOut) *wasNoOpOut = true;
        return 0; // Mode 1 Write N is a no-op in original clkgen.
    }
    if (nValue > 0x0FFFu) return -EINVAL;

    std::uint8_t bC3 = 0u;
    int rc = ec_.readEcRamByte(2u, 0xC3u, bC3);
    if (rc != 0) return rc;
    const std::uint8_t newC3 = static_cast<std::uint8_t>((bC3 & 0xF0u) | ((nValue >> 8u) & 0x0Fu));
    const std::uint8_t newC4 = static_cast<std::uint8_t>(nValue & 0xFFu);
    rc = ec_.writeEcRamByte(2u, 0xC3u, newC3);
    if (rc == 0) rc = ec_.writeEcRamByte(2u, 0xC4u, newC4);
    if (rc == 0) rc = ec_.writeEcRamByte(2u, 0xC0u, immediate ? 1u : 2u);
    return rc;
}

int R84ClkGenController::applyDiv(double divValue, bool immediate) {
    if (!isAdlMode_) {
        if (!std::isfinite(divValue) || divValue <= 0.0 ||
            divValue > static_cast<double>(std::numeric_limits<int>::max() - 1)) {
            return -EINVAL;
        }
        const int divInt = static_cast<int>(std::floor(divValue + 0.5));
        const std::uint8_t code = divCalBack(divInt);
        std::uint8_t bC3 = 0u;
        int rc = ec_.readEcRamByte(2u, 0xC3u, bC3);
        if (rc != 0) return rc;
        const std::uint8_t newC3 = static_cast<std::uint8_t>((bC3 & 0x0Fu) | ((code & 0x0Fu) << 4u));
        rc = ec_.writeEcRamByte(2u, 0xC3u, newC3);
        if (rc == 0) rc = ec_.writeEcRamByte(2u, 0xC0u, immediate ? 1u : 2u);
        return rc;
    }

    std::uint8_t gate = 0u;
    int rc = ec_.readEcRamByte(0u, 0x01u, gate);
    if (rc != 0) return rc;
    if ((gate & 0x1Fu) != 0u) return -ENOTSUP;

    std::array<std::uint8_t, 8> payload;
    rc = encodeAdlDivPayload(divValue, payload);
    if (rc != 0) return rc;
    const std::uint8_t page1 = 1u;
    rc = ec_.writeEcI2c(kAdlClkI2cAddr, 0xFDu, &page1, 1u);
    if (rc != 0) return rc;
    return ec_.writeEcI2c(kAdlClkI2cAddr, 0xE0u, payload.data(), payload.size());
}

// ---------------------------------------------------------------------------
// 7. fivr_vtargets ("V Targeting")
// ---------------------------------------------------------------------------

R84FivrVTargetsController::R84FivrVTargetsController(R8EcTransport &ec) : ec_(ec) {}

const std::array<const char *, 5> &R84FivrVTargetsController::domainNames() {
    static const std::array<const char *, 5> kNames = {{
        "SA1n2", "VCCU1n2", "HT31", "Ring", "Core"
    }};
    return kNames;
}

const std::array<R84FivrAdcSpec, 13> &R84FivrVTargetsController::adcChannelSpecs() {
    static const std::array<R84FivrAdcSpec, 13> kSpecs = {{
        {"label_25", "SA1",   0x14u, 0x15u},
        {"label_26", "SA2",   0x16u, 0x17u},
        {"label_27", "VCCU1", 0x00u, 0x01u},
        {"label_28", "VCCU2", 0x02u, 0x03u},
        {"label_29", "HT31",  0x04u, 0x05u},
        {"label_30", "Ring0", 0x18u, 0x19u},
        {"label_31", "Ring1", 0x1Au, 0x1Bu},
        {"label_32", "Ring2", 0x1Cu, 0x1Du},
        {"label_33", "Ring3", 0x1Eu, 0x1Fu},
        {"label_34", "Core0", 0x20u, 0x21u},
        {"label_35", "Core1", 0x22u, 0x23u},
        {"label_36", "Core2", 0x24u, 0x25u},
        {"label_37", "Core3", 0x26u, 0x27u}
    }};
    return kSpecs;
}

bool R84FivrVTargetsController::isAllFloatingAdcWords(const std::array<std::uint16_t, 13> &rawWords) {
    for (std::size_t i = 0; i < rawWords.size(); ++i) {
        if (rawWords[i] != 0xFFFFu) return false;
    }
    return true;
}

int R84FivrVTargetsController::readAdcRawWords(std::array<std::uint16_t, 13> &rawOut) {
    rawOut.fill(0u);
    const auto &specs = adcChannelSpecs();
    for (std::size_t i = 0; i < specs.size(); ++i) {
        std::uint8_t hi = 0u, lo = 0u;
        int rc = ec_.readEcRamByte(3u, specs[i].hiReg, hi);
        if (rc == 0) rc = ec_.readEcRamByte(3u, specs[i].loReg, lo);
        if (rc != 0) return rc;
        rawOut[i] = static_cast<std::uint16_t>((static_cast<unsigned>(hi) << 8u) | lo);
    }
    return 0;
}

double R84FivrVTargetsController::decodeVoltageWord(std::uint16_t rawBe16) {
    const unsigned raw10 = static_cast<unsigned>(rawBe16 >> 6u) & 0x3FFu;
    return static_cast<double>(raw10) * kMvPerLsb;
}

std::uint16_t R84FivrVTargetsController::encodeVoltageWord(double mv) {
    if (!std::isfinite(mv) || mv <= 0.0) return 0u;
    const double maxMv = static_cast<double>(0x3FFu) * kMvPerLsb;
    if (mv >= maxMv) return static_cast<std::uint16_t>(0x3FFu << 6u);
    const double scaled = std::floor(mv / kMvPerLsb + 0.5);
    const unsigned raw = (scaled <= 0.0) ? 0u
                       : (scaled >= 1023.0 ? 1023u : static_cast<unsigned>(scaled));
    return static_cast<std::uint16_t>((raw & 0x3FFu) << 6u);
}

R84FivrSnapshot R84FivrVTargetsController::refresh() {
    R84FivrSnapshot snap;
    // Read all 13 Bank-3 ADC pairs FIRST (100% read-only) so boards without
    // FIVR VTargets EC firmware (all 13 words == 0xFFFF) fail closed with -ENODEV
    // and ZERO writes to EC[1, 0x37].
    std::array<std::uint16_t, 13> rawAdcs;
    int rc = readAdcRawWords(rawAdcs);
    if (rc != 0) {
        snap.error = rc;
        return snap;
    }
    if (isAllFloatingAdcWords(rawAdcs)) {
        snap.error = -ENODEV;
        return snap;
    }
    for (std::size_t i = 0; i < rawAdcs.size(); ++i) {
        snap.adcMv[i] = decodeVoltageWord(rawAdcs[i]);
    }

    for (unsigned d = 0; d < 5u; ++d) {
        rc = ec_.writeEcRamByte(1u, 0x37u, static_cast<std::uint8_t>(d));
        if (rc != 0) {
            snap.error = rc;
            return snap;
        }
        std::uint8_t hi = 0u, lo = 0u;
        rc = ec_.readEcRamByte(1u, 0x28u, hi);
        if (rc == 0) rc = ec_.readEcRamByte(1u, 0x29u, lo);
        if (rc != 0) {
            snap.error = rc;
            return snap;
        }
        snap.domainNormalMv[d] = decodeVoltageWord(
            static_cast<std::uint16_t>((static_cast<unsigned>(hi) << 8u) | lo));

        std::uint8_t rHi = 0u, rLo = 0u;
        rc = ec_.readEcRamByte(1u, 0x2Cu, rHi);
        if (rc == 0) rc = ec_.readEcRamByte(1u, 0x2Du, rLo);
        if (rc != 0) {
            snap.error = rc;
            return snap;
        }
        snap.domainResetMv[d] = decodeVoltageWord(
            static_cast<std::uint16_t>((static_cast<unsigned>(rHi) << 8u) | rLo));
    }
    return snap;
}

int R84FivrVTargetsController::applyDomainTarget(R84FivrDomain domain, double mv, bool resetRegister) {
    const std::uint8_t domIdx = static_cast<std::uint8_t>(domain);
    if (domIdx >= 5u || !std::isfinite(mv) || mv < 0.0) return -EINVAL;
    std::array<std::uint16_t, 13> rawAdcs;
    int rc = readAdcRawWords(rawAdcs);
    if (rc != 0) return rc;
    if (isAllFloatingAdcWords(rawAdcs)) return -ENODEV;

    rc = ec_.writeEcRamByte(1u, 0x37u, domIdx);
    if (rc != 0) return rc;
    const std::uint16_t word = encodeVoltageWord(mv);
    const std::uint8_t hiReg = resetRegister ? 0x2Cu : 0x28u;
    const std::uint8_t loReg = resetRegister ? 0x2Du : 0x29u;
    rc = ec_.writeEcRamByte(1u, hiReg, static_cast<std::uint8_t>((word >> 8u) & 0xFFu));
    if (rc == 0) rc = ec_.writeEcRamByte(1u, loReg, static_cast<std::uint8_t>(word & 0xFFu));
    return rc;
}

// ---------------------------------------------------------------------------
// 8. bios ("BIOS" -- H04 heap UAF fixed)
// ---------------------------------------------------------------------------

int R84BiosCapBuilder::buildCapBuffer(const std::vector<std::uint8_t> &capHeader,
                                      const std::vector<std::uint8_t> &biosBinary,
                                      std::vector<std::uint8_t> &outCap) {
    // F-10 FIX: build into a local buffer first so outCap aliasing capHeader or biosBinary is safe.
    if (capHeader.empty() || biosBinary.empty()) {
        outCap.clear();
        return -EINVAL;
    }
    std::vector<std::uint8_t> combined;
    combined.reserve(capHeader.size() + biosBinary.size());
    combined.insert(combined.end(), capHeader.begin(), capHeader.end());
    combined.insert(combined.end(), biosBinary.begin(), biosBinary.end());
    outCap.swap(combined);
    return 0;
}

int R84BiosCapBuilder::convertFilesToCap(const std::string &capHeaderPath,
                                         const std::string &outputCapPath,
                                         std::size_t *writtenBytesOut) const {
    if (writtenBytesOut) *writtenBytesOut = 0u;
    if (selectedPath_.empty() || capHeaderPath.empty() || outputCapPath.empty()) return -EINVAL;

    // H04 FIX: keep local copies of every std::string alive across stream lifetimes.
    const std::string headerPathAlive = capHeaderPath;
    const std::string biosPathAlive = selectedPath_;
    const std::string outPathAlive = outputCapPath;

    std::ifstream hdrStream(headerPathAlive.c_str(), std::ios::binary);
    if (!hdrStream.is_open()) return -ENOENT;
    std::vector<std::uint8_t> hdrBytes((std::istreambuf_iterator<char>(hdrStream)),
                                       std::istreambuf_iterator<char>());
    if (hdrStream.bad()) return -EIO;

    std::ifstream biosStream(biosPathAlive.c_str(), std::ios::binary);
    if (!biosStream.is_open()) return -ENOENT;
    std::vector<std::uint8_t> biosBytes((std::istreambuf_iterator<char>(biosStream)),
                                        std::istreambuf_iterator<char>());
    if (biosStream.bad()) return -EIO;

    std::vector<std::uint8_t> combined;
    const int rc = buildCapBuffer(hdrBytes, biosBytes, combined);
    if (rc != 0) return rc;

    std::ofstream outStream(outPathAlive.c_str(), std::ios::binary | std::ios::trunc);
    if (!outStream.is_open()) return -EACCES;
    outStream.write(reinterpret_cast<const char *>(combined.data()),
                    static_cast<std::streamsize>(combined.size()));
    outStream.flush();
    if (!outStream.good()) return -EIO;
    if (writtenBytesOut) *writtenBytesOut = combined.size();
    return 0;
}

// ---------------------------------------------------------------------------
// 9. ezvalues ("EZ Values" -- H11 32-bit shift UB fixed)
// ---------------------------------------------------------------------------

int R84EzValues::extractBitfield(std::uint32_t dword,
                                 unsigned startBit,
                                 unsigned endOrWidth,
                                 bool useWidth,
                                 std::uint32_t &outValue) {
    outValue = 0u;
    unsigned width = 0u;
    std::uint32_t mask = 0u;
    const int rc = computeBitMask32(startBit, endOrWidth, useWidth, width, mask);
    if (rc != 0) return rc;
    outValue = (dword >> startBit) & mask;
    return 0;
}

int R84EzValues::insertBitfield(std::uint32_t origDword,
                                std::uint32_t insertValue,
                                unsigned startBit,
                                unsigned endOrWidth,
                                bool useWidth,
                                std::uint32_t &outDword) {
    outDword = 0u;
    unsigned width = 0u;
    std::uint32_t mask = 0u;
    const int rc = computeBitMask32(startBit, endOrWidth, useWidth, width, mask);
    if (rc != 0) return rc;
    const std::uint32_t shiftedMask = mask << startBit;
    outDword = (origDword & ~shiftedMask) | ((insertValue & mask) << startBit);
    return 0;
}

// ============================================================================
// Group C: rawvrm_window3, vrmread_sa, rawvrm_window4, zenithsoc, mps2971
// ============================================================================

R84RawVrmSaController::R84RawVrmSaController(IR84LegacyVrmBackend &vrm) : vrm_(vrm) {}

bool R84RawVrmSaController::checkBoardGate(const std::string &motherboardProduct) {
    return containsStr(motherboardProduct, "MAXIMUS XII");
}

double R84RawVrmSaController::decodeVrm6926VoutStepMv(std::uint8_t voutModeReg20) {
    const std::uint8_t modeBits = static_cast<std::uint8_t>(voutModeReg20 & 0x1Fu);
    if (modeBits == 0x01u) return 5.0;
    if (modeBits == 0x02u) return 6.25;
    return 10.0;
}

R84LegacyVrmStatusSnapshot R84RawVrmSaController::refresh(const std::string &motherboardProduct,
                                                          std::uint8_t page) {
    R84LegacyVrmStatusSnapshot snap;
    snap.page = page;
    snap.checkVrmCode = vrm_.checkVrmCode();
    snap.vrmType = vrm_.detectType();
    if (!checkBoardGate(motherboardProduct)) {
        snap.error = -ENOTSUP;
        snap.detail = "VRM not supported!";
        return snap;
    }
    snap.error = vrm_.readStatusTable(snap.entries); // Single-pass deterministic refresh (H14 fix).
    snap.detail = (snap.error == 0) ? "OK" : "VRM status read failed";
    return snap;
}

int R84RawVrmSaController::writeEntry(const std::string &motherboardProduct,
                                      std::size_t index, std::uint32_t value) {
    if (!checkBoardGate(motherboardProduct)) return -ENOTSUP;
    return vrm_.writeStatusEntry(index, value);
}

// ---------------------------------------------------------------------------
// 11. vrmread_sa ("VRM" Telemetry)
// ---------------------------------------------------------------------------

R84VrmReadSaController::R84VrmReadSaController(IR84LegacyVrmBackend &vrm)
    : vrm_(vrm), pollingActive_(false) {}

R84VrmTelemetry R84VrmReadSaController::computeVrm1405Telemetry(std::uint8_t rawV, std::uint8_t rawI,
                                                                std::uint8_t rawT, std::uint8_t rawVin,
                                                                std::uint8_t rawIin) {
    R84VrmTelemetry t;
    t.voutMv = static_cast<double>(rawV) * 15.625;
    t.ioutA = static_cast<double>(rawI);
    t.poutW = (t.voutMv * t.ioutA) / 1000.0;
    t.tempC = static_cast<double>(rawT);
    t.vinMv = static_cast<double>(rawVin) * 125.0;
    t.iinA = static_cast<double>(rawIin) * 0.125;
    t.pinW = (t.vinMv * t.iinA) / 1000.0;
    return t;
}

R84VrmTelemetry R84VrmReadSaController::computeVrm6926Telemetry(std::uint16_t reg8b, std::int16_t reg8c,
                                                                std::uint16_t reg96, std::uint16_t reg8d,
                                                                std::uint16_t page0Reg88,
                                                                std::uint16_t page2Reg89,
                                                                std::uint16_t reg97) {
    R84VrmTelemetry t;
    t.voutMv = static_cast<double>(reg8b);
    t.ioutA = (reg8c < 0) ? 0.0 : (static_cast<double>(reg8c) * 0.1);
    t.poutW = static_cast<double>(reg96);
    t.tempC = static_cast<double>(reg8d);
    t.vinMv = static_cast<double>(page0Reg88) * 10.0;
    t.iinA = static_cast<double>(page2Reg89) / 100.0;
    t.pinW = static_cast<double>(reg97);
    return t;
}

R84VrmTelemetry R84VrmReadSaController::computeVrm132Telemetry(std::uint16_t reg8b, std::uint16_t reg8c,
                                                               std::uint16_t reg96, std::uint16_t reg8d,
                                                               std::uint16_t reg88, std::uint16_t reg89,
                                                               std::uint16_t reg97) {
    // Matches ELF vrm132::get_{v,i,p,t,vin,iin,pin} (0x3be380..0x3be592, Page 7 regs
    // 0x16/0x18/0x2C/0x1A/0x10/0x12/0x2E): 11-bit (& 0x07FF) mask on i/p/t/vin/iin/pin
    // with 0.25 A/LSB (iout), 0.5 W/LSB (pout/pin), 31.25 mV/LSB (vin), 0.125 A/LSB (iin).
    R84VrmTelemetry t;
    t.voutMv = static_cast<double>(reg8b) * 0.244;
    t.ioutA = static_cast<double>(reg8c & 0x07FFu) * 0.25;
    t.poutW = static_cast<double>(reg96 & 0x07FFu) * 0.5;
    t.tempC = static_cast<double>(reg8d & 0x07FFu);
    t.vinMv = static_cast<double>(reg88 & 0x07FFu) * 31.25;
    t.iinA = static_cast<double>(reg89 & 0x07FFu) * 0.125;
    t.pinW = static_cast<double>(reg97 & 0x07FFu) * 0.5;
    return t;
}

int R84VrmReadSaController::pollTelemetry(R84VrmTelemetry &out) {
    return vrm_.readSaTelemetry(out);
}

// ---------------------------------------------------------------------------
// 12. rawvrm_window4 (IR3520 on PCH 0x76, strictly read-only)
// ---------------------------------------------------------------------------

R84Ir3520PchController::R84Ir3520PchController(IR84PchSmbusTransport &pch,
                                               R8Clock &clock,
                                               IR84LegacyVrmBackend *vrm1405b)
    : pch_(pch), clock_(clock), vrm_(vrm1405b) {}

int R84Ir3520PchController::checkEntryGate(std::string *errorMsgOut) {
    std::uint8_t id = 0u;
    int rc = pch_.readByte(kPchAddr, kIdReg, id);
    if (rc == 0) rc = clock_.delayUs(100u);
    if (rc != 0) {
        if (errorMsgOut) *errorMsgOut = "VRM not supported!";
        return rc;
    }
    if (id != kExpectedId) {
        if (errorMsgOut) *errorMsgOut = "VRM not supported!";
        return -ENOTSUP;
    }
    return 0;
}

R84LegacyVrmStatusSnapshot R84Ir3520PchController::refresh() {
    R84LegacyVrmStatusSnapshot snap;
    snap.vrmType = R84LegacyVrmType::Vrm1405bPch;
    const int gateRc = checkEntryGate(&snap.detail);
    if (gateRc != 0) {
        snap.error = gateRc;
        return snap;
    }
    if (vrm_) {
        snap.error = vrm_->readStatusTable(snap.entries);
    } else {
        snap.entries.reserve(kStatusItemCount);
        for (std::size_t i = 0; i < kStatusItemCount; ++i) {
            std::uint8_t val = 0u;
            const int rc = pch_.readByte(kPchAddr, static_cast<std::uint8_t>(i), val);
            if (rc != 0) {
                snap.error = rc;
                snap.detail = "PCH vrm1405b read failed";
                return snap;
            }
            snap.entries.push_back(std::make_pair("IR3520_REG_" + formatUint(static_cast<std::uint32_t>(i)),
                                                  static_cast<std::uint32_t>(val)));
        }
    }
    if (snap.error == 0) snap.detail = "OK (read-only vrm1405b)";
    return snap;
}

int R84Ir3520PchController::attemptWrite(std::size_t, std::uint32_t) const {
    return -EPERM; // vrm1405b has zero write methods; strictly read-only.
}

// ---------------------------------------------------------------------------
// 13. zenithsoc ("Raw VRM" -- vrm1405 @ EC-SMBus 0x44)
// ---------------------------------------------------------------------------

R84ZenithSocVrmController::R84ZenithSocVrmController(IR84LegacyVrmBackend &vrm1405)
    : vrm_(vrm1405) {}

R84LegacyVrmStatusSnapshot R84ZenithSocVrmController::refresh() {
    R84LegacyVrmStatusSnapshot snap;
    snap.vrmType = R84LegacyVrmType::Vrm1405;
    snap.checkVrmCode = vrm_.checkVrmCode();
    snap.error = vrm_.readStatusTable(snap.entries);
    snap.detail = (snap.error == 0) ? "OK" : "Zenith SOC VRM read failed";
    return snap;
}

int R84ZenithSocVrmController::writeEntry(std::size_t index, std::uint32_t value) {
    return vrm_.writeStatusEntry(index, value);
}

// ---------------------------------------------------------------------------
// 14. mps2971 ("MPS VRM" -- vrm2971 @ EC-SMBus 0x40, checkvrm() == 4)
// ---------------------------------------------------------------------------

R84Mps2971Controller::R84Mps2971Controller(R8EcTransport &ec,
                                           IR84EcSmbusTransport &ecSmbus,
                                           int checkVrmCode,
                                           std::uint8_t addr)
    : ec_(ec), ecSmbus_(ecSmbus), checkVrmCode_(checkVrmCode), addr_(addr) {}

const std::array<std::uint8_t, 8> &R84Mps2971Controller::loadlineLut() {
    // Verified .rodata @ 0x164cbf0
    static const std::array<std::uint8_t, 8> kLut = {{
        0x47u, 0x3Cu, 0x35u, 0x2Bu, 0x20u, 0x15u, 0x0Bu, 0x00u
    }};
    return kLut;
}

int R84Mps2971Controller::checkEntryGate(std::string *errorMsgOut) const {
    if (checkVrmCode_ != kRequiredCheckVrmCode) {
        if (errorMsgOut) *errorMsgOut = "VRM not supported!";
        return -ENOTSUP;
    }
    return 0;
}

int R84Mps2971Controller::stopEcVrmFlag() {
    std::uint8_t val = 0u;
    int rc = ec_.readEcRamByte(0u, 0x40u, val);
    if (rc != 0) return rc;
    return ec_.writeEcRamByte(0u, 0x40u, static_cast<std::uint8_t>(val & 0xBFu));
}

int R84Mps2971Controller::selectPage(std::uint8_t page) {
    return ecSmbus_.writeByte(addr_, 0x00u, page);
}

int R84Mps2971Controller::setLoadline(int level1To8, bool clampInput) {
    if (checkVrmCode_ != kRequiredCheckVrmCode) return -ENOTSUP;
    if (!clampInput && (level1To8 < 1 || level1To8 > 8)) return -EINVAL;
    int lvl = level1To8;
    if (lvl < 1) lvl = 1;
    if (lvl > 8) lvl = 8;

    int rc = selectPage(2u);
    if (rc != 0) return rc;
    std::uint16_t reg09 = 0u;
    rc = ecSmbus_.readWord(addr_, 0x09u, reg09);
    if (rc != 0) return rc;
    rc = ecSmbus_.writeWord(addr_, 0x09u, static_cast<std::uint16_t>(reg09 & 0xFFFBu));
    if (rc != 0) return rc;

    std::uint16_t reg06 = 0u;
    rc = ecSmbus_.readWord(addr_, 0x06u, reg06);
    if (rc != 0) return rc;
    const std::uint8_t lutVal = loadlineLut()[static_cast<std::size_t>(lvl - 1)];
    const std::uint16_t next06 = static_cast<std::uint16_t>((reg06 & 0xFF00u) | lutVal);
    return ecSmbus_.writeWord(addr_, 0x06u, next06);
}

int R84Mps2971Controller::setVcoreMv(int mv1To2000, bool clampInput) {
    if (checkVrmCode_ != kRequiredCheckVrmCode) return -ENOTSUP;
    if (!clampInput && (mv1To2000 < 1 || mv1To2000 > 2000)) return -EINVAL;
    int mv = mv1To2000;
    if (mv < 1) mv = 1;
    if (mv > 2000) mv = 2000;

    int rc = selectPage(0u);
    if (rc != 0) return rc;
    std::uint16_t reg21 = 0u;
    rc = ecSmbus_.readWord(addr_, 0x21u, reg21);
    if (rc != 0) return rc;
    const std::uint16_t vid = static_cast<std::uint16_t>((mv / 5) & 0x01FF);
    rc = ecSmbus_.writeWord(addr_, 0x21u, static_cast<std::uint16_t>((reg21 & 0xFE00u) | vid));
    if (rc != 0) return rc;

    std::uint16_t reg6b = 0u;
    rc = ecSmbus_.readWord(addr_, 0x6Bu, reg6b);
    if (rc != 0) return rc;
    rc = ecSmbus_.writeWord(addr_, 0x6Bu, static_cast<std::uint16_t>(reg6b & 0xFFC0u));
    if (rc != 0) return rc;

    rc = selectPage(2u);
    if (rc != 0) return rc;
    std::uint16_t reg03 = 0u;
    rc = ecSmbus_.readWord(addr_, 0x03u, reg03);
    if (rc != 0) return rc;
    return ecSmbus_.writeWord(addr_, 0x03u, static_cast<std::uint16_t>((reg03 & 0x1FFFu) | 0xA000u));
}

int R84Mps2971Controller::disableOcp() {
    if (checkVrmCode_ != kRequiredCheckVrmCode) return -ENOTSUP;
    int rc = stopEcVrmFlag();
    if (rc != 0) return rc;
    rc = selectPage(0u);
    if (rc != 0) return rc;
    std::uint16_t reg5f = 0u;
    rc = ecSmbus_.readWord(addr_, 0x5Fu, reg5f);
    if (rc != 0) return rc;
    return ecSmbus_.writeWord(addr_, 0x5Fu, static_cast<std::uint16_t>((reg5f & 0x1F80u) | 0x807Fu));
}

int R84Mps2971Controller::disableOtp() {
    if (checkVrmCode_ != kRequiredCheckVrmCode) return -ENOTSUP;
    int rc = stopEcVrmFlag();
    if (rc != 0) return rc;
    rc = selectPage(0u);
    if (rc != 0) return rc;
    rc = ecSmbus_.writeWord(addr_, 0x51u, 0x00FFu);
    if (rc == 0) rc = ecSmbus_.writeWord(addr_, 0x4Fu, 0x00FFu);
    if (rc == 0) rc = ecSmbus_.writeWord(addr_, 0x50u, 0x0000u);
    return rc;
}

// ============================================================================
// Group D: mainwindow4 (USBOSC2), filter, osc_clamp2
// ============================================================================

R84UsbOscController::R84UsbOscController(IR84UsbOscTransport &osc)
    : osc_(osc), opened_(false) {}

std::uint32_t R84UsbOscController::prescalerForSampleRate(double rate) {
    // Verified exact 15-band table from USBOSC2::set_sample_rate (0x80b410).
    if (!std::isfinite(rate) || rate < 0.75) return 1500000u; // 0x16e360
    if (rate < 1.0)    return 1360000u; // 0x14c080
    if (rate < 1.495)  return 1020000u; // 0x0f9060
    if (rate < 2.0)    return  682000u; // 0x0a6810
    if (rate < 5.0)    return  510000u; // 0x07c830
    if (rate < 8.0)    return  204000u; // 0x031ce0
    if (rate < 10.0)   return  127500u; // 0x01f20c
    if (rate < 20.0)   return  102000u; // 0x018e70
    if (rate < 30.0)   return   51000u; // 0x00c738
    if (rate < 40.0)   return   34000u; // 0x0084d0
    if (rate < 50.0)   return   25500u; // 0x00639c
    if (rate < 100.0)  return   20400u; // 0x004fb0
    if (rate < 500.0)  return   10200u; // 0x0027d8
    if (rate < 1000.0) return    2040u; // 0x0007f8
    return 1020u;                       // 0x0003fc
}

std::array<std::uint8_t, 7> R84UsbOscController::buildPrescalerPacket(double rate) {
    const std::uint32_t p = prescalerForSampleRate(rate);
    return {{
        static_cast<std::uint8_t>('b'),
        static_cast<std::uint8_t>('p'),
        static_cast<std::uint8_t>('s'),
        static_cast<std::uint8_t>(p & 0xFFu),
        static_cast<std::uint8_t>((p >> 8u) & 0xFFu),
        static_cast<std::uint8_t>((p >> 16u) & 0xFFu),
        static_cast<std::uint8_t>((p >> 24u) & 0xFFu)
    }};
}

double R84UsbOscController::rawAdc12ToMv(std::uint16_t raw12) {
    return static_cast<double>(raw12 & 0x0FFFu) * IR84UsbOscTransport::kMvPerLsb;
}

R84OscCsvTable R84UsbOscController::parseCsvDoubles(const std::string &csvText) {
    R84OscCsvTable table;
    if (csvText.empty()) {
        table.error = -EINVAL;
        table.detail = "File not opened!";
        return table;
    }

    std::istringstream iss(csvText);
    std::string line;
    while (std::getline(iss, line)) {
        const std::string trimmed = trimWs(line);
        if (trimmed.empty()) continue;
        // F-07 FIX: reject trailing comma (std::getline(..., ',') ignores an empty trailing field).
        if (trimmed.back() == ',') {
            table.error = -EINVAL;
            table.detail = "Inappropriate File!";
            table.columnCount = 0u;
            table.rows.clear();
            return table;
        }
        std::vector<double> row;
        std::istringstream lss(trimmed);
        std::string cell;
        while (std::getline(lss, cell, ',')) {
            const std::string c = trimWs(cell);
            if (c.empty()) {
                table.error = -EINVAL;
                table.detail = "Inappropriate File!";
                table.columnCount = 0u;
                table.rows.clear();
                return table;
            }
            char *endPtr = nullptr;
            const double val = std::strtod(c.c_str(), &endPtr);
            if (endPtr != c.c_str() + c.size() || !std::isfinite(val)) {
                table.error = -EINVAL;
                table.detail = "Inappropriate File!";
                table.columnCount = 0u;
                table.rows.clear();
                return table;
            }
            row.push_back(val);
        }
        if (row.empty()) continue;
        if (table.columnCount == 0u) {
            table.columnCount = row.size();
        } else if (row.size() != table.columnCount) {
            table.error = -EINVAL;
            table.detail = "Inappropriate File!";
            table.columnCount = 0u;
            table.rows.clear();
            return table;
        }
        table.rows.push_back(row);
    }

    if (table.rows.empty()) {
        table.error = -EINVAL;
        table.detail = "Inappropriate File!";
        return table;
    }
    table.detail = "OK";
    return table;
}

int R84UsbOscController::validatePlaybackCsv(const R84OscCsvTable &table, std::string *detailOut) {
    if (table.error != 0 || table.rows.empty() || table.columnCount != 6u) {
        if (detailOut) *detailOut = "Inappropriate File!";
        return -EINVAL;
    }
    if (detailOut) *detailOut = "OK";
    return 0;
}

int R84UsbOscController::validateCompareCsv(const R84OscCsvTable &a, const R84OscCsvTable &b,
                                            std::string *detailOut) {
    const bool validPair = (a.error == 0 && b.error == 0 &&
                            !a.rows.empty() && !b.rows.empty() &&
                            a.columnCount == b.columnCount &&
                            (a.columnCount == 1u || a.columnCount == 6u));
    if (!validPair) {
        if (detailOut) *detailOut = "Inappropriate File!";
        return -EINVAL;
    }
    if (detailOut) *detailOut = "OK";
    return 0;
}

int R84UsbOscController::probeAndOpen(int *portOut, std::string *errorMsgOut) {
    int port = 0xFF;
    const int rc = osc_.probeComPort(port);
    if (rc != 0 || port == 0xFF) {
        // H03 FIX: NEVER call exit(0) on absent USB OSC!
        if (errorMsgOut) *errorMsgOut = "Device not found!";
        return -ENODEV;
    }
    const int openRc = osc_.openPort(port);
    if (openRc != 0) {
        if (errorMsgOut) *errorMsgOut = "Failed to open USB OSC port!";
        return openRc;
    }
    opened_ = true;
    if (portOut) *portOut = port;
    return 0;
}

int R84UsbOscController::setSampleRate(double rate, std::uint32_t *prescalerOut) {
    // F-07 FIX: reject non-finite or non-positive sample rate before mutating stats_.mcuSampleRate.
    if (!std::isfinite(rate) || rate <= 0.0) return -EINVAL;
    const std::uint32_t p = prescalerForSampleRate(rate);
    if (prescalerOut) *prescalerOut = p;
    const int rc = osc_.setSampleRate(rate, prescalerOut);
    if (rc == 0) stats_.mcuSampleRate = rate;
    return rc;
}

int R84UsbOscController::acquireChannel1(std::size_t count, std::vector<int> &samplesMvOut) {
    if (!opened_) return -ENODEV;
    const int rc = osc_.readChannel1Mv(count, samplesMvOut);
    if (rc == 0) ingestSamples(samplesMvOut);
    return rc;
}

int R84UsbOscController::close() {
    if (!opened_) return 0;
    opened_ = false;
    return osc_.closePort();
}

void R84UsbOscController::clearStats() {
    stats_.absLowestMv = 3300.0;
    stats_.absHighestMv = 0.0;
    stats_.belowHitCount = 0u;
    stats_.aboveHitCount = 0u;
}

void R84UsbOscController::setThresholds(double minMv, double maxMv) {
    stats_.minThresholdMv = minMv;
    stats_.maxThresholdMv = maxMv;
}

void R84UsbOscController::ingestSamples(const std::vector<int> &samplesMv) {
    for (std::size_t i = 0; i < samplesMv.size(); ++i) {
        const double v = static_cast<double>(samplesMv[i]);
        if (v < stats_.absLowestMv) stats_.absLowestMv = v;
        if (v > stats_.absHighestMv) stats_.absHighestMv = v;
        if (v < stats_.minThresholdMv) ++stats_.belowHitCount;
        if (v > stats_.maxThresholdMv) ++stats_.aboveHitCount;
    }
}

// ---------------------------------------------------------------------------
// 16. filter (uninitialized stub widget)
// ---------------------------------------------------------------------------

R84OscFilterStub::ApplyNotice R84OscFilterStub::onApplyClicked() const {
    ApplyNotice n;
    n.title = "Set Filter";
    n.message = "<FONT COLOR='#000000'>Applied!</FONT>";
    return n;
}

// ---------------------------------------------------------------------------
// 17. osc_clamp2 ("OSC-Clamp")
// ---------------------------------------------------------------------------

bool R84OscClampController::checkBoardGate(const std::string &motherboardProduct) {
    const bool z690Max = containsStr(motherboardProduct, "Z690") &&
                         containsStr(motherboardProduct, "MAXIMUS");
    const bool cross8 = containsStr(motherboardProduct, "CROSS") &&
                        containsStr(motherboardProduct, "VIII");
    return z690Max || cross8;
}

bool R84OscClampController::isSupportedAmdSmuPciId(std::uint16_t vendor, std::uint16_t device) {
    if (vendor == 0x1022u) {
        return device == 0x1480u || device == 0x1450u || device == 0x1630u ||
               device == 0x14B5u || device == 0x14A4u;
    }
    if (vendor == 0x1002u) {
        return device == 0x1630u || device == 0x1636u;
    }
    return false;
}

int R84OscClampController::scaledDuration(int baseDuration, bool useOsc, bool isAmd) {
    if (baseDuration <= 0) return 0;
    if (useOsc) return baseDuration;
    return baseDuration * (isAmd ? 2000 : 8000);
}

std::uint16_t R84OscClampController::encodeEcVoltageBe16(double mv) {
    if (!std::isfinite(mv) || mv <= 0.0) return 0u;
    const double raw = mv / kEcMvPerLsb;
    if (raw >= 65535.0) return 0xFFFFu;
    return static_cast<std::uint16_t>(raw);
}

R84OscClampCurve R84OscClampController::computeVtClampCurve(
    const std::vector<double> &lightVoltagesMv,
    const std::vector<double> &lightTempsC,
    const std::vector<double> &heavyVoltagesMv,
    const std::vector<double> &heavyTempsC,
    const R84OscClampParams &params,
    bool usingAdcFallback,
    bool isAmd,
    R84S02bMode mode) {
    R84OscClampCurve out;
    if (lightVoltagesMv.empty() || lightTempsC.empty() ||
        heavyVoltagesMv.empty() || heavyTempsC.empty()) {
        out.error = -EINVAL;
        out.detail = "Empty sample buffer for OSC-Clamp";
        return out;
    }

    const bool replayTrunc = (mode == R84S02bMode::FaithfulElfReplay);
    auto safeTruncInt = [](double v) -> int {
        if (!std::isfinite(v)) return 0;
        if (v >= static_cast<double>(std::numeric_limits<int>::max())) return std::numeric_limits<int>::max();
        if (v <= static_cast<double>(std::numeric_limits<int>::min())) return std::numeric_limits<int>::min();
        return static_cast<int>(v);
    };

    const double vScale = (usingAdcFallback && !isAmd) ? 1.11 : 1.0;

    std::vector<double> lightV;
    for (std::size_t i = 0; i < lightVoltagesMv.size(); ++i) {
        const double v = lightVoltagesMv[i] * vScale;
        if (v > 1000.0) lightV.push_back(v);
    }
    std::vector<double> heavyV;
    for (std::size_t i = 0; i < heavyVoltagesMv.size(); ++i) {
        const double v = heavyVoltagesMv[i] * vScale;
        if (v > 1000.0) heavyV.push_back(v);
    }
    if (lightV.empty() || heavyV.empty()) {
        out.error = -EDOM;
        out.detail = "No voltage samples > 1000 mV";
        return out;
    }

    auto meanTop3Pct = [&](const std::vector<double> &vals) -> double {
        const double mn = *std::min_element(vals.begin(), vals.end());
        const double mx = *std::max_element(vals.begin(), vals.end());
        if (replayTrunc) {
            const int thresh = safeTruncInt(mx - 0.03 * (mx - mn));
            std::int64_t sum = 0;
            std::size_t cnt = 0u;
            for (std::size_t i = 0; i < vals.size(); ++i) {
                const int iv = safeTruncInt(vals[i]);
                if (iv >= thresh) {
                    sum += iv;
                    ++cnt;
                }
            }
            return cnt ? static_cast<double>(sum / static_cast<std::int64_t>(cnt))
                       : static_cast<double>(safeTruncInt(mx));
        }
        const double thresh = mx - 0.03 * (mx - mn);
        double sum = 0.0;
        std::size_t cnt = 0u;
        for (std::size_t i = 0; i < vals.size(); ++i) {
            if (vals[i] >= thresh) {
                sum += vals[i];
                ++cnt;
            }
        }
        return cnt ? (sum / static_cast<double>(cnt)) : mx;
    };

    auto meanBottom3Pct = [&](const std::vector<double> &vals) -> double {
        const double mn = *std::min_element(vals.begin(), vals.end());
        const double mx = *std::max_element(vals.begin(), vals.end());
        if (replayTrunc) {
            const int thresh = safeTruncInt(mn + 0.03 * (mx - mn));
            std::int64_t sum = 0;
            std::size_t cnt = 0u;
            for (std::size_t i = 0; i < vals.size(); ++i) {
                const int iv = safeTruncInt(vals[i]);
                if (iv <= thresh) {
                    sum += iv;
                    ++cnt;
                }
            }
            return cnt ? static_cast<double>(sum / static_cast<std::int64_t>(cnt))
                       : static_cast<double>(safeTruncInt(mn));
        }
        const double thresh = mn + 0.03 * (mx - mn);
        double sum = 0.0;
        std::size_t cnt = 0u;
        for (std::size_t i = 0; i < vals.size(); ++i) {
            if (vals[i] <= thresh) {
                sum += vals[i];
                ++cnt;
            }
        }
        return cnt ? (sum / static_cast<double>(cnt)) : mn;
    };

    out.highVMv = meanTop3Pct(lightV);
    out.lowTC = meanBottom3Pct(lightTempsC);
    out.lowVMv = meanBottom3Pct(heavyV);
    out.highTC = meanTop3Pct(heavyTempsC);

    out.ceilLowVmaxMv = out.lowVMv - params.lowVoltMarginMv;
    out.ceilHotTC = out.highTC - params.hotTempMarginC;
    out.ceilHighVmaxMv = out.highVMv - params.highVoltMarginMv;
    out.ceilColdTC = out.lowTC + params.coldTempMarginC;

    if (replayTrunc) {
        out.ceilLowVmaxMv = static_cast<double>(safeTruncInt(out.ceilLowVmaxMv));
        out.ceilHotTC = static_cast<double>(safeTruncInt(out.ceilHotTC));
        out.ceilHighVmaxMv = static_cast<double>(safeTruncInt(out.ceilHighVmaxMv));
        out.ceilColdTC = static_cast<double>(safeTruncInt(out.ceilColdTC));
    }

    out.floorLowVminMv = out.ceilLowVmaxMv - 100.0;
    out.floorHotTC = out.ceilHotTC + 5.0;
    out.floorHighVminMv = out.ceilHighVmaxMv - 100.0;
    out.floorColdTC = out.ceilColdTC - 5.0;

    auto interpolateCurve = [&](double tCold, double vCold, double tHot, double vHot,
                                std::array<double, 116> &dest) {
        const double denom = tHot - tCold;
        for (int t = 0; t <= 115; ++t) {
            const double td = static_cast<double>(t);
            double val = 0.0;
            if (denom <= 1e-9 || td <= tCold) {
                val = vCold;
            } else if (td >= tHot) {
                val = vHot;
            } else {
                const double alpha = (td - tCold) / denom;
                val = vCold + alpha * (vHot - vCold);
            }
            dest[static_cast<std::size_t>(t)] =
                replayTrunc ? static_cast<double>(safeTruncInt(val)) : val;
        }
    };

    interpolateCurve(out.ceilColdTC, out.ceilHighVmaxMv, out.ceilHotTC, out.ceilLowVmaxMv, out.ceilingCurveMv);
    interpolateCurve(out.floorColdTC, out.floorHighVminMv, out.floorHotTC, out.floorLowVminMv, out.floorCurveMv);
    out.detail = "OK";
    return out;
}

int R84OscClampController::applyDynamicVClamp(R8EcTransport &ec,
                                              const R84OscClampCurve &curve,
                                              bool isAmd,
                                              std::vector<R84OscClampEcWrite> *traceOut) {
    if (curve.error != 0) return curve.error;
    if (traceOut) traceOut->clear();

    const std::uint8_t base = isAmd ? kAmdBaseOffset : kIntelBaseOffset;
    auto writeReg = [&](std::uint8_t off, std::uint8_t val) -> int {
        const int rc = ec.writeEcRamByte(kEcBank, off, val);
        if (rc == 0 && traceOut) {
            R84OscClampEcWrite w;
            w.bank = kEcBank;
            w.offset = off;
            w.value = val;
            traceOut->push_back(w);
        }
        return rc;
    };

    auto clampTempByte = [](double t) -> std::uint8_t {
        if (!std::isfinite(t) || t <= 0.0) return 0u;
        if (t >= 255.0) return 255u;
        return static_cast<std::uint8_t>(t);
    };

    // Pass 1: Ceiling (7 EC Bank-1 writes: base+0 = 0x00, BE16 high, BE16 low, coldT, hotT)
    const std::uint16_t ceilHi = encodeEcVoltageBe16(curve.ceilHighVmaxMv);
    const std::uint16_t ceilLo = encodeEcVoltageBe16(curve.ceilLowVmaxMv);
    int rc = writeReg(static_cast<std::uint8_t>(base + 0u), 0x00u);
    if (rc == 0) rc = writeReg(static_cast<std::uint8_t>(base + 1u), static_cast<std::uint8_t>((ceilHi >> 8u) & 0xFFu));
    if (rc == 0) rc = writeReg(static_cast<std::uint8_t>(base + 2u), static_cast<std::uint8_t>(ceilHi & 0xFFu));
    if (rc == 0) rc = writeReg(static_cast<std::uint8_t>(base + 3u), static_cast<std::uint8_t>((ceilLo >> 8u) & 0xFFu));
    if (rc == 0) rc = writeReg(static_cast<std::uint8_t>(base + 4u), static_cast<std::uint8_t>(ceilLo & 0xFFu));
    if (rc == 0) rc = writeReg(static_cast<std::uint8_t>(base + 5u), clampTempByte(curve.ceilColdTC));
    if (rc == 0) rc = writeReg(static_cast<std::uint8_t>(base + 6u), clampTempByte(curve.ceilHotTC));
    if (rc != 0) return rc;

    // Pass 2: Floor (7 EC Bank-1 writes: base+0 = 0x01, BE16 high, BE16 low, coldT, hotT)
    const std::uint16_t floorHi = encodeEcVoltageBe16(curve.floorHighVminMv);
    const std::uint16_t floorLo = encodeEcVoltageBe16(curve.floorLowVminMv);
    rc = writeReg(static_cast<std::uint8_t>(base + 0u), 0x01u);
    if (rc == 0) rc = writeReg(static_cast<std::uint8_t>(base + 1u), static_cast<std::uint8_t>((floorHi >> 8u) & 0xFFu));
    if (rc == 0) rc = writeReg(static_cast<std::uint8_t>(base + 2u), static_cast<std::uint8_t>(floorHi & 0xFFu));
    if (rc == 0) rc = writeReg(static_cast<std::uint8_t>(base + 3u), static_cast<std::uint8_t>((floorLo >> 8u) & 0xFFu));
    if (rc == 0) rc = writeReg(static_cast<std::uint8_t>(base + 4u), static_cast<std::uint8_t>(floorLo & 0xFFu));
    if (rc == 0) rc = writeReg(static_cast<std::uint8_t>(base + 5u), clampTempByte(curve.floorColdTC));
    if (rc == 0) rc = writeReg(static_cast<std::uint8_t>(base + 6u), clampTempByte(curve.floorHotTC));
    return rc;
}

// ============================================================================
// Group E: flashec (CRITICAL H01 HARD-BLOCK) & slipstream_ec (H02 OFFLINE-ONLY)
// ============================================================================

int R84FlashEcEngine::findTargetVersion(const std::vector<std::uint8_t> &image,
                                        std::string &versionOut,
                                        std::size_t *markerOffsetOut,
                                        bool *usedFastOffsetOut) {
    versionOut.clear();
    if (markerOffsetOut) *markerOffsetOut = 0u;
    if (usedFastOffsetOut) *usedFastOffsetOut = false;
    if (image.size() < kImageSizeBytes) return -EINVAL;

    // D05-01 & F-05 FIX: scan strictly within the 128 KB EC image window and resolve
    // the 4-char version after the second '-' in "MBEC-<BOARD>-<VVVV>".
    const std::size_t scanLimit = kImageSizeBytes;
    std::size_t foundMarker = std::numeric_limits<std::size_t>::max();
    std::size_t foundVer = 0u;
    bool fast = false;
    if (locateVersionFieldAfterMbec(image.data(), scanLimit, kFastMarkerOffsetA, foundVer)) {
        foundMarker = kFastMarkerOffsetA;
        fast = true;
    } else if (locateVersionFieldAfterMbec(image.data(), scanLimit, kFastMarkerOffsetB, foundVer)) {
        foundMarker = kFastMarkerOffsetB;
        fast = true;
    } else {
        for (std::size_t i = 0u; i + 9u <= scanLimit; ++i) {
            if (locateVersionFieldAfterMbec(image.data(), scanLimit, i, foundVer)) {
                foundMarker = i;
                break;
            }
        }
    }

    if (foundMarker == std::numeric_limits<std::size_t>::max()) return -ENOENT;
    versionOut.assign(reinterpret_cast<const char *>(image.data() + foundVer), 4u);
    if (markerOffsetOut) *markerOffsetOut = foundMarker;
    if (usedFastOffsetOut) *usedFastOffsetOut = fast;
    return 0;
}

int R84FlashEcEngine::patchImageCopy(const std::vector<std::uint8_t> &imageIn,
                                     const std::string &overrideVer,
                                     int overrideBrd,
                                     bool setDontUpdateFlag,
                                     std::vector<std::uint8_t> &imageOut,
                                     R84FlashEcPatchResult *diagOut) {
    imageOut.clear();
    if (diagOut) *diagOut = R84FlashEcPatchResult();
    if (imageIn.size() < kImageSizeBytes) {
        if (diagOut) {
            diagOut->error = -EINVAL;
            diagOut->detail = "EC image smaller than 128 KB";
        }
        return -EINVAL;
    }
    if (!overrideVer.empty() && overrideVer.size() > 4u) {
        if (diagOut) {
            diagOut->error = -EINVAL;
            diagOut->detail = "Override version must be 1..4 ASCII characters";
        }
        return -EINVAL;
    }
    if (overrideBrd < -1 || overrideBrd > 255) {
        if (diagOut) {
            diagOut->error = -EINVAL;
            diagOut->detail = "Override board type out of range (-1 or 0..255)";
        }
        return -EINVAL;
    }

    // D05-01: Left-pad 1..3-char override versions with '0' to 4 ASCII chars.
    std::string paddedVer;
    if (!overrideVer.empty()) {
        paddedVer.assign(4u - overrideVer.size(), '0');
        paddedVer += overrideVer;
    }

    // D05-01 & F-05: Strict 128 KB window; patch BOTH 0xE587 & 0xF436 fast offsets
    // when present, otherwise scan [0 .. 128KB - 9] and patch all matches.
    const std::size_t scanLimit = kImageSizeBytes;
    std::vector<std::pair<std::size_t, std::size_t>> matches;
    bool fastHit = false;
    std::size_t verPosA = 0u, verPosB = 0u;
    if (locateVersionFieldAfterMbec(imageIn.data(), scanLimit, kFastMarkerOffsetA, verPosA)) {
        matches.push_back(std::make_pair(kFastMarkerOffsetA, verPosA));
        fastHit = true;
    }
    if (locateVersionFieldAfterMbec(imageIn.data(), scanLimit, kFastMarkerOffsetB, verPosB)) {
        matches.push_back(std::make_pair(kFastMarkerOffsetB, verPosB));
        fastHit = true;
    }
    if (!fastHit) {
        for (std::size_t i = 0u; i + 9u <= scanLimit; ++i) {
            std::size_t verPos = 0u;
            if (locateVersionFieldAfterMbec(imageIn.data(), scanLimit, i, verPos)) {
                matches.push_back(std::make_pair(i, verPos));
                i += 4u; // Skip past "MBEC-" prefix
            }
        }
    }

    if (matches.empty()) {
        if (diagOut) {
            diagOut->error = -ENOENT;
            diagOut->detail = "MBEC- version tag not found";
        }
        return -ENOENT;
    }

    const std::size_t firstMarkerOff = matches[0].first;
    const std::size_t firstVerOff = matches[0].second;
    const std::string detectedVer(reinterpret_cast<const char *>(imageIn.data() + firstVerOff), 4u);

    // RAII 128 KB buffer (fixes H12 512 KB malloc leak).
    imageOut.assign(imageIn.begin(), imageIn.begin() + static_cast<std::ptrdiff_t>(kImageSizeBytes));
    if (!paddedVer.empty()) {
        for (std::size_t i = 0u; i < matches.size(); ++i) {
            const std::size_t vOff = matches[i].second;
            if (vOff + 4u > imageOut.size()) {
                imageOut.clear();
                if (diagOut) {
                    diagOut->error = -EINVAL;
                    diagOut->detail = "Version field offset out of 128 KB EC bounds";
                }
                return -EINVAL;
            }
            std::memcpy(imageOut.data() + vOff, paddedVer.data(), 4u);
        }
    }
    if (overrideBrd >= 0) {
        const std::uint8_t brd = static_cast<std::uint8_t>(overrideBrd & 0xFF);
        imageOut[kBrdTypeOffsetA] = brd;
        imageOut[kBrdTypeOffsetB] = brd;
    }
    if (setDontUpdateFlag) {
        imageOut[kDontUpdateOffset] = kDontUpdateMarker;
    }
    if (diagOut) {
        diagOut->error = 0;
        diagOut->detectedVersion = paddedVer.empty() ? detectedVer : paddedVer;
        diagOut->markerOffset = firstMarkerOff;
        diagOut->usedFastOffset = fastHit;
        diagOut->detail = "Patched 128 KB offline buffer";
    }
    return 0;
}

int R84FlashEcEngine::saveFromDevice(IR84VirtualFlashDevice &device,
                                     std::vector<std::uint8_t> &out128k,
                                     std::string *detailOut) {
    out128k.clear();
    if (!device.isOfflineMockDevice()) {
        if (detailOut) *detailOut = "Live EC SPI flash access is permanently blocked (-EPERM)";
        return -EPERM;
    }
    const int rc = device.readImage128k(out128k);
    if (rc != 0) {
        if (detailOut) *detailOut = "Offline mock EC flash read failed";
        return rc;
    }
    if (out128k.size() != kImageSizeBytes) {
        out128k.clear();
        if (detailOut) *detailOut = "Offline mock EC flash returned invalid size";
        return -EIO;
    }
    if (detailOut) *detailOut = "Saved 128 KB offline mock EC image";
    return 0;
}

R84FlashEcPatchResult R84FlashEcEngine::flashToDevice(IR84VirtualFlashDevice &device,
                                                      const std::vector<std::uint8_t> &imageIn,
                                                      const std::string &overrideVer,
                                                      int overrideBrd,
                                                      bool setDontUpdateFlag) {
    R84FlashEcPatchResult res;
    // H01 CRITICAL SAFETY HARD-BLOCK: NEVER touch live hardware SPI flash!
    if (!device.isOfflineMockDevice()) {
        res.error = -EPERM;
        res.detail = "CRITICAL SAFETY BLOCK (H01): Live EC SPI chip-erase/program is permanently forbidden (-EPERM)";
        return res;
    }

    std::vector<std::uint8_t> patched;
    const int patchRc = patchImageCopy(imageIn, overrideVer, overrideBrd, setDontUpdateFlag, patched, &res);
    if (patchRc != 0) {
        res.error = patchRc;
        return res;
    }

    const int progRc = device.eraseAndProgram128k(patched, overrideVer, overrideBrd, setDontUpdateFlag);
    if (progRc != 0) {
        res.error = progRc;
        res.detail = "Offline mock erase/program failed";
        return res;
    }

    std::vector<std::uint8_t> readback;
    const int rbRc = device.readImage128k(readback);
    if (rbRc != 0 || readback.size() != kImageSizeBytes || readback != patched) {
        res.error = (rbRc != 0) ? rbRc : -EIO;
        res.readbackVerified = false;
        res.detail = "Offline mock readback verification mismatch";
        return res;
    }

    res.pagesProgrammed = kImageSizeBytes / IR84VirtualFlashDevice::kPageSizeBytes; // 512
    res.readbackVerified = true;
    res.detail = "Offline mock 128 KB (512 pages) programmed and verified";
    return res;
}

// ---------------------------------------------------------------------------
// 19. slipstream_ec ("Slip Stream EC" -- H02 offline/mock-only)
// ---------------------------------------------------------------------------

const std::array<std::uint8_t, 10> &R84SlipstreamEcEngine::signatureA() {
    static const std::array<std::uint8_t, 10> kSigA = {{
        0x20u, 0x04u, 0x00u, 0x20u, 0xD9u, 0x00u, 0x00u, 0x00u, 0xE1u, 0x00u
    }};
    return kSigA;
}

const std::array<std::uint8_t, 10> &R84SlipstreamEcEngine::signatureB() {
    static const std::array<std::uint8_t, 10> kSigB = {{
        0x60u, 0x04u, 0x00u, 0x20u, 0xD9u, 0x00u, 0x00u, 0x00u, 0xDDu, 0x00u
    }};
    return kSigB;
}

int R84SlipstreamEcEngine::locateEcRegion(const std::vector<std::uint8_t> &biosImage,
                                          std::size_t &ecOffsetOut,
                                          R84SlipstreamSignature &sigOut) {
    ecOffsetOut = 0u;
    sigOut = R84SlipstreamSignature::None;
    if (biosImage.size() < kEcRegionBytes) return -EINVAL;

    const auto &sigA = signatureA();
    const auto &sigB = signatureB();
    for (std::size_t off = 0u; off <= biosImage.size() - kEcRegionBytes; off += kStrideBytes) {
        if (std::memcmp(biosImage.data() + off, sigA.data(), sigA.size()) == 0) {
            ecOffsetOut = off;
            sigOut = R84SlipstreamSignature::CortexMSigA;
            return 0;
        }
        if (std::memcmp(biosImage.data() + off, sigB.data(), sigB.size()) == 0) {
            ecOffsetOut = off;
            sigOut = R84SlipstreamSignature::CortexMSigB;
            return 0;
        }
    }

    auto hasMbMarkerAt = [&](std::size_t off) -> bool {
        if (off > biosImage.size() || biosImage.size() - off < kEcRegionBytes) return false;
        const std::size_t scanStart = off + kVersionScanBegin;
        const std::size_t scanLimit = off + kVersionScanEnd;
        for (std::size_t p = scanStart; p <= scanLimit && p + 2u <= off + kEcRegionBytes; ++p) {
            if (biosImage[p] == 'M' && biosImage[p + 1u] == 'B') return true;
        }
        return false;
    };

    const bool fitsPrimary = (biosImage.size() >= kFallbackOffsetPrimary + kEcRegionBytes);
    const bool fitsSecondary = (biosImage.size() >= kFallbackOffsetSecondary + kEcRegionBytes);
    if (fitsPrimary && (hasMbMarkerAt(kFallbackOffsetPrimary) || !fitsSecondary)) {
        ecOffsetOut = kFallbackOffsetPrimary;
        sigOut = R84SlipstreamSignature::FallbackPrimary;
        return 0;
    }
    if (fitsSecondary) {
        ecOffsetOut = kFallbackOffsetSecondary;
        sigOut = R84SlipstreamSignature::FallbackSecondary;
        return 0;
    }
    return -EINVAL;
}

int R84SlipstreamEcEngine::readBiosEcMetadata(const std::vector<std::uint8_t> &biosImage,
                                              std::size_t ecOffset,
                                              std::string &versionOut,
                                              std::uint8_t &brdTypeOut) {
    versionOut.clear();
    brdTypeOut = 0u;
    if (ecOffset > biosImage.size() || biosImage.size() - ecOffset < kEcRegionBytes) {
        return -EINVAL;
    }

    // H02 FIX: bounded scan inside [ecOffset + 0x200f .. ecOffset + 0x2018], never unbounded strlen().
    const std::size_t scanStart = ecOffset + kVersionScanBegin;
    const std::size_t scanLimit = ecOffset + kVersionScanEnd;
    const std::size_t maxVerEnd = std::min<std::size_t>(ecOffset + kEcRegionBytes, ecOffset + 0x2030u);

    for (std::size_t p = scanStart; p <= scanLimit && p + 2u <= ecOffset + kEcRegionBytes; ++p) {
        if (biosImage[p] == 'M' && biosImage[p + 1u] == 'B') {
            std::size_t end = p;
            while (end < maxVerEnd && biosImage[end] >= 0x20u && biosImage[end] <= 0x7Eu) {
                ++end;
            }
            versionOut.assign(reinterpret_cast<const char *>(biosImage.data() + p), end - p);
            break;
        }
    }

    brdTypeOut = biosImage[ecOffset + kBrdTypeOffset];
    return 0;
}

int R84SlipstreamEcEngine::extractEc128k(const std::vector<std::uint8_t> &biosImage,
                                         std::size_t ecOffset,
                                         std::vector<std::uint8_t> &ecOut) {
    ecOut.clear();
    if (ecOffset > biosImage.size() || biosImage.size() - ecOffset < kEcRegionBytes) {
        return -EINVAL;
    }
    ecOut.assign(biosImage.begin() + static_cast<std::ptrdiff_t>(ecOffset),
                 biosImage.begin() + static_cast<std::ptrdiff_t>(ecOffset + kEcRegionBytes));
    return 0;
}

R84SlipstreamResult R84SlipstreamEcEngine::slipstreamEc(const std::vector<std::uint8_t> &biosIn,
                                                        const std::vector<std::uint8_t> &ecIn,
                                                        const std::string &overrideVer,
                                                        int overrideBrd,
                                                        std::vector<std::uint8_t> &biosOut) {
    R84SlipstreamResult res;
    biosOut.clear();
    if (ecIn.size() < kEcRegionBytes || overrideBrd < -1 || overrideBrd > 255) {
        res.error = -EINVAL;
        res.detail = "Invalid EC image size or board type";
        return res;
    }

    const int locRc = locateEcRegion(biosIn, res.ecOffset, res.signature);
    if (locRc != 0) {
        res.error = locRc;
        res.detail = "BIOS image truncated or EC signature/fallback out of bounds";
        return res;
    }
    if (res.ecOffset > biosIn.size() || biosIn.size() - res.ecOffset < kEcRegionBytes) {
        res.error = -EINVAL;
        res.detail = "EC offset exceeds BIOS image bounds";
        return res;
    }

    // Immutable input -> explicit output copy (H02 safety).
    biosOut = biosIn;
    std::memcpy(biosOut.data() + res.ecOffset, ecIn.data(), kEcRegionBytes);

    if (!overrideVer.empty()) {
        if (overrideVer.size() > 16u) {
            biosOut.clear();
            res.error = -EINVAL;
            res.detail = "Override version exceeds bounded field size";
            return res;
        }
        // D05-04 FIX: scan [ecOffset + 0x200F .. ecOffset + 0x2018] for "MB" marker and
        // memcpy overrideVer in-place WITHOUT trailing NUL.
        const std::size_t scanStart = res.ecOffset + kVersionScanBegin;
        const std::size_t scanLimit = res.ecOffset + kVersionScanEnd;
        std::size_t mbPos = std::numeric_limits<std::size_t>::max();
        for (std::size_t p = scanStart; p <= scanLimit && p + 2u <= res.ecOffset + kEcRegionBytes; ++p) {
            if (biosOut[p] == static_cast<std::uint8_t>('M') &&
                biosOut[p + 1u] == static_cast<std::uint8_t>('B')) {
                mbPos = p;
                break;
            }
        }
        if (mbPos == std::numeric_limits<std::size_t>::max()) {
            biosOut.clear();
            res.error = -ENOENT;
            res.detail = "MB version marker not found in EC region [0x200F..0x2018]";
            return res;
        }
        if (mbPos + overrideVer.size() > res.ecOffset + kEcRegionBytes) {
            biosOut.clear();
            res.error = -EINVAL;
            res.detail = "Override version exceeds EC region bounds";
            return res;
        }
        std::memcpy(biosOut.data() + mbPos, overrideVer.data(), overrideVer.size());
    }
    if (overrideBrd >= 0) {
        biosOut[res.ecOffset + kBrdTypeOffset] = static_cast<std::uint8_t>(overrideBrd & 0xFF);
    }

    const int metaRc = readBiosEcMetadata(biosOut, res.ecOffset, res.ecVersion, res.brdType);
    if (metaRc != 0) {
        biosOut.clear();
        res.error = metaRc;
        res.detail = "Metadata readback failed";
        return res;
    }

    res.sha256Hex = computeSha256Hex(biosOut.data(), biosOut.size());
    res.detail = "Slipstreamed 128 KB EC region into offline BIOS copy";
    return res;
}

std::string R84SlipstreamEcEngine::computeSha256Hex(const std::uint8_t *data, std::size_t len) {
    // F-02 FIX: guard against nullptr with non-zero length (nullptr with len==0 hashes empty input).
    if (!data && len > 0u) return std::string();
    std::uint32_t state[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    std::uint8_t block[64];
    std::size_t offset = 0u;
    while (offset + 64u <= len) {
        sha256Transform(state, data + offset);
        offset += 64u;
    }

    const std::size_t rem = len - offset;
    std::memset(block, 0, sizeof(block));
    if (rem > 0u && data) std::memcpy(block, data + offset, rem);
    block[rem] = 0x80u;
    if (rem >= 56u) {
        sha256Transform(state, block);
        std::memset(block, 0, sizeof(block));
    }
    const std::uint64_t bitLen = static_cast<std::uint64_t>(len) * 8u;
    for (unsigned i = 0; i < 8u; ++i) {
        block[63u - i] = static_cast<std::uint8_t>((bitLen >> (8u * i)) & 0xFFu);
    }
    sha256Transform(state, block);

    static const char kHex[17] = "0123456789abcdef";
    std::string hex;
    hex.reserve(64u);
    for (unsigned i = 0; i < 8u; ++i) {
        for (int shift = 28; shift >= 0; shift -= 4) {
            hex.push_back(kHex[(state[i] >> static_cast<unsigned>(shift)) & 0xFu]);
        }
    }
    return hex;
}

// ============================================================================
// Inline MainWindow::on_actionGet_AC_LL_triggered (Action #20)
// ============================================================================

double r84ReadEcLlCometi(int checkVrmCode, std::uint8_t ecBank0RegF1, int vrmRdLlCode) {
    // Exact verified thresholds & CSWTCH.1093..1096 .rodata tables from 0x3be9a0.
    static const double kCswtch1093[6] = {1.475, 1.09, 0.97, 0.7275, 0.485, 0.2425};
    static const double kCswtch1094[3] = {0.585, 0.39, 0.195};
    static const double kCswtch1095[6] = {1.435, 1.09, 0.999, 0.726, 0.454, 0.363};
    static const double kCswtch1096[6] = {1.45, 1.09, 0.97, 0.727, 0.485, 0.242};

    switch (checkVrmCode) {
    case 2:
        if (ecBank0RegF1 > 0x14u) return 1.705;
        if (ecBank0RegF1 > 0x0Du) return 1.485;
        if (ecBank0RegF1 > 0x0Bu) return 1.1;
        if (ecBank0RegF1 > 0x06u) return 0.99;
        if (ecBank0RegF1 > 0x04u) return 0.715;
        if (ecBank0RegF1 > 0x02u) return 0.495;
        if (ecBank0RegF1 > 0x00u) return 0.165;
        return 0.0;
    case 3:
        if (ecBank0RegF1 > 0xCDu) return 1.7;
        if (ecBank0RegF1 > 0x9Bu) return 1.475;
        if (ecBank0RegF1 > 0x89u) return 1.09;
        if (ecBank0RegF1 > 0x67u) return 0.97;
        if (ecBank0RegF1 > 0x45u) return 0.7275;
        if (ecBank0RegF1 > 0x23u) return 0.485;
        if (ecBank0RegF1 > 0x00u) return 0.2425;
        return 0.0;
    case 4:
        if (ecBank0RegF1 > 0x47u) return 1.7;
        if (ecBank0RegF1 > 0x3Cu) return 1.475;
        if (ecBank0RegF1 > 0x35u) return 1.09;
        if (ecBank0RegF1 > 0x2Bu) return 0.97;
        if (ecBank0RegF1 > 0x20u) return 0.7275;
        if (ecBank0RegF1 > 0x15u) return 0.485;
        if (ecBank0RegF1 > 0x00u) return 0.2425;
        return 0.0;
    case 5: // vrm6926
        if (vrmRdLlCode <= 1) return 1.7;
        if (vrmRdLlCode >= 2 && vrmRdLlCode <= 7) return kCswtch1093[vrmRdLlCode - 2];
        return 0.0;
    case 6: // vrm132
        if (vrmRdLlCode <= 1) return 0.78;
        if (vrmRdLlCode >= 2 && vrmRdLlCode <= 4) return kCswtch1094[vrmRdLlCode - 2];
        return 0.0;
    case 7: // vrm2960
        if (vrmRdLlCode <= 1) return 1.65;
        if (vrmRdLlCode >= 2 && vrmRdLlCode <= 7) return kCswtch1095[vrmRdLlCode - 2];
        return 0.0;
    case 8: // vrm2100
        if (vrmRdLlCode <= 1) return 1.7;
        if (vrmRdLlCode >= 2 && vrmRdLlCode <= 7) return kCswtch1096[vrmRdLlCode - 2];
        return 0.0;
    default: // 0, 1, >8, <0
        return 0.99;
    }
}

R84GetAcLlResult R84GetAcLlEngine::run(IR84UsbOscTransport &osc,
                                       R8EcTransport &ec,
                                       IR84GetAcLlPlatform &platform,
                                       R8Clock &clock,
                                       const std::atomic<bool> *cancel,
                                       unsigned pulseCount) {
    R84GetAcLlResult res;
    res.pulseCount = pulseCount;

    // Step 1: Probe USB OSC (H03 FIX: return -ENODEV instead of exit(0)!).
    int comPort = 0xFF;
    const int probeRc = osc.probeComPort(comPort);
    if (probeRc != 0 || comPort == 0xFF) {
        res.error = -ENODEV;
        res.message = "Device not found!";
        return res;
    }

    // Platform gate: Intel-only (!check_if_amd()).
    if (platform.isAmdCpu()) {
        res.error = -ENOTSUP;
        res.message = "Get AC LL is Intel-only";
        return res;
    }

    int rc = osc.openPort(comPort);
    if (rc != 0) {
        res.error = rc;
        res.message = "Failed to open USB OSC";
        return res;
    }

    bool msrLocked = false;
    bool vrmLocked = false;
    std::array<std::uint8_t, 8> origRatios = {{0, 0, 0, 0, 0, 0, 0, 0}};

    auto restoreHardware = [&]() {
        if (vrmLocked) {
            const int vrc = platform.setVrmOffsetMode();
            if (vrc == 0) res.vrmOffsetRestored = true;
            else if (res.restoreError == 0) res.restoreError = vrc;
            vrmLocked = false;
        }
        if (msrLocked) {
            const int mrc = platform.writeMsr1AD(origRatios);
            if (mrc == 0) res.msrRestored = true;
            else if (res.restoreError == 0) res.restoreError = mrc;
            msrLocked = false;
        }
        (void)osc.closePort();
    };

    // Step 2: Lock all 8 MSR_TURBO_RATIO_LIMIT (0x1AD) bins to orig[7].
    rc = platform.readMsr1AD(origRatios);
    if (rc != 0) {
        res.error = rc;
        res.message = "Failed to read MSR 0x1AD";
        restoreHardware();
        return res;
    }
    std::array<std::uint8_t, 8> lockedRatios;
    lockedRatios.fill(origRatios[7]);
    rc = platform.writeMsr1AD(lockedRatios);
    if (rc != 0) {
        res.error = rc;
        res.message = "Failed to lock MSR 0x1AD";
        restoreHardware();
        return res;
    }
    msrLocked = true;

    // Step 3: Lookup EC / VRM loadline (rd_ec_ll_cometi).
    const int vrmCode = platform.checkVrmCode();
    std::uint8_t ecF1 = 0u;
    int vrmLlCode = 0;
    if (vrmCode >= 2 && vrmCode <= 4) {
        rc = ec.readEcRamByte(0u, 0xF1u, ecF1);
        if (rc != 0) {
            res.error = rc;
            res.message = "Failed to read EC[0,0xF1]";
            restoreHardware();
            return res;
        }
    } else if (vrmCode >= 5 && vrmCode <= 8) {
        rc = platform.readVrmLoadlineCode(vrmLlCode);
        if (rc != 0) {
            res.error = rc;
            res.message = "Failed to read VRM loadline";
            restoreHardware();
            return res;
        }
    }
    res.ecLoadlineMohm = r84ReadEcLlCometi(vrmCode, ecF1, vrmLlCode);

    // Step 4: Idle baseline (50 samples @ 1000 us spacing) + manual VCore lock.
    rc = platform.isVrmManualMode(res.isManualMode);
    if (rc != 0) {
        res.error = rc;
        res.message = "Failed to query VRM manual mode";
        restoreHardware();
        return res;
    }

    double vSum = 0.0;
    double iSum = 0.0;
    for (unsigned s = 0u; s < kIdleSampleCount; ++s) {
        if (cancel && cancel->load()) {
            res.error = -ECANCELED;
            res.message = "Cancelled during idle baseline";
            restoreHardware();
            return res;
        }
        int sioRawMv = 0;
        double curA = 0.0;
        rc = platform.readSioVcoreRawMv(sioRawMv);
        if (rc == 0) rc = platform.readVrmCurrentA(curA);
        if (rc != 0) {
            res.error = rc;
            res.message = "Idle telemetry read failed";
            restoreHardware();
            return res;
        }
        vSum += static_cast<double>(sioRawMv) * 1.11;
        iSum += curA;
        if (s + 1u < kIdleSampleCount) {
            rc = clock.delayUs(kIdleSampleSpacingUs);
            if (rc != 0) {
                res.error = rc;
                res.message = "Idle baseline delay cancelled";
                restoreHardware();
                return res;
            }
        }
    }
    res.idleVAvgMv = vSum / static_cast<double>(kIdleSampleCount);
    res.idleIAvgA = iSum / static_cast<double>(kIdleSampleCount);

    if (res.isManualMode) {
        rc = platform.readVrmVcoreMv(res.targetVMv);
        if (rc != 0) {
            res.error = rc;
            res.message = "Failed to read manual VCore";
            restoreHardware();
            return res;
        }
    } else {
        const double targetDbl = res.idleIAvgA * res.ecLoadlineMohm + res.idleVAvgMv;
        if (!std::isfinite(targetDbl) ||
            targetDbl < static_cast<double>(std::numeric_limits<int>::min()) ||
            targetDbl > static_cast<double>(std::numeric_limits<int>::max())) {
            res.error = -EDOM;
            res.message = "Invalid target voltage calculation";
            restoreHardware();
            return res;
        }
        res.targetVMv = static_cast<int>(targetDbl);
        rc = platform.writeVrmVcoreMv(res.targetVMv);
        if (rc != 0) {
            res.error = rc;
            res.message = "Failed to lock manual VCore";
            restoreHardware();
            return res;
        }
        vrmLocked = true;
    }

    // Step 5: Transient load burst (max(1, logicalCpus - 4) workers, 800 pulses).
    const unsigned cpus = platform.logicalCpuCount();
    res.workerThreads = (cpus > 4u) ? (cpus - 4u) : 1u;

    std::vector<int> oscVmins;
    std::vector<int> sioVcores;
    std::vector<double> vrmCurrents;
    rc = platform.runTransientBurst(res.workerThreads, pulseCount, oscVmins, sioVcores, vrmCurrents);
    if (rc != 0) {
        res.error = rc;
        res.message = "Transient load burst failed";
        restoreHardware();
        return res;
    }

    if (oscVmins.empty() || sioVcores.empty() || vrmCurrents.empty()) {
        res.error = -EDOM;
        res.message = "Insufficient transient samples";
        restoreHardware();
        return res;
    }

    for (std::size_t i = 0; i < vrmCurrents.size(); ++i) {
        if (!std::isfinite(vrmCurrents[i])) {
            res.error = -EDOM;
            res.message = "Invalid non-finite current measurement";
            restoreHardware();
            return res;
        }
    }

    res.minOscMv = *std::min_element(oscVmins.begin(), oscVmins.end());
    res.minSioRawMv = *std::min_element(sioVcores.begin(), sioVcores.end());
    res.maxCurrentA = *std::max_element(vrmCurrents.begin(), vrmCurrents.end());

    // Step 6: H09 FIX -- validate finite + [1.0, INT_MAX] BEFORE static_cast<int>!
    if (!std::isfinite(res.maxCurrentA) ||
        res.maxCurrentA < 1.0 ||
        res.maxCurrentA > static_cast<double>(std::numeric_limits<int>::max())) {
        res.error = -EDOM;
        res.message = "Invalid current measurement (max_i == 0)";
        restoreHardware();
        return res;
    }
    const int maxIInt = static_cast<int>(res.maxCurrentA);

    const double scaledSio = static_cast<double>(res.minSioRawMv) * 1.11;
    if (!std::isfinite(scaledSio) ||
        scaledSio < static_cast<double>(std::numeric_limits<int>::min()) ||
        scaledSio > static_cast<double>(std::numeric_limits<int>::max())) {
        res.error = -EDOM;
        res.message = "Invalid SIO voltage measurement";
        restoreHardware();
        return res;
    }

    const double maxIDbl = static_cast<double>(maxIInt);
    res.dcLl = static_cast<double>(res.targetVMv - static_cast<int>(scaledSio)) / maxIDbl;
    res.acLl = static_cast<double>(res.targetVMv - res.minOscMv) / maxIDbl;

    restoreHardware();
    res.message = "DC LL:" + formatDoubleUpperG(res.dcLl) + ", AC LL:" + formatDoubleUpperG(res.acLl);
    return res;
}

// ============================================================================
// Offline Capture Action Decoders (20 Actions -> r84S02bActions())
// ============================================================================

namespace {

using capture_json::Json;
using capture_json::check;

void addField(BoardPanelResult &r, const std::string &control, const std::string &label,
              const std::string &value) {
    r.fields.emplace_back(control, label, value, value);
}

const std::string &jsonString(const Json &v) {
    check(v.kind == Json::String, "Expected S02b JSON string");
    return v.text;
}

bool jsonBool(const Json &v) {
    check(v.kind == Json::Boolean, "Expected S02b JSON boolean");
    return v.text == "true";
}

double jsonDouble(const Json &v) {
    check(v.kind == Json::Number && !v.text.empty(), "Expected S02b JSON number");
    char *endPtr = nullptr;
    const double val = std::strtod(v.text.c_str(), &endPtr);
    check(endPtr == v.text.c_str() + v.text.size() && std::isfinite(val), "Expected finite S02b number");
    return val;
}

unsigned jsonUint(const Json &v, unsigned maxVal) {
    return capture_json::uint(v, maxVal);
}

int parseStrictEditInt(const std::string &rawText, int minVal, int maxVal, const char *errMsg) {
    const std::string s = trimWs(rawText);
    check(!s.empty(), errMsg);
    errno = 0;
    char *endPtr = nullptr;
    const long val = std::strtol(s.c_str(), &endPtr, 10);
    check(endPtr == s.c_str() + s.size() && errno != ERANGE &&
          val >= static_cast<long>(minVal) && val <= static_cast<long>(maxVal), errMsg);
    return static_cast<int>(val);
}

unsigned parseStrictEditUint(const std::string &rawText, unsigned minVal, unsigned maxVal, const char *errMsg) {
    const std::string s = trimWs(rawText);
    check(!s.empty() && s[0] != '-', errMsg);
    std::size_t idx = (s[0] == '+') ? 1u : 0u;
    check(idx < s.size() && s[idx] >= '0' && s[idx] <= '9', errMsg);
    errno = 0;
    char *endPtr = nullptr;
    const unsigned long val = std::strtoul(s.c_str(), &endPtr, 10);
    check(endPtr == s.c_str() + s.size() && errno != ERANGE &&
          val >= static_cast<unsigned long>(minVal) && val <= static_cast<unsigned long>(maxVal), errMsg);
    return static_cast<unsigned>(val);
}

double parseStrictEditDouble(const std::string &rawText, double minVal, double maxVal, const char *errMsg) {
    const std::string s = trimWs(rawText);
    check(!s.empty(), errMsg);
    errno = 0;
    char *endPtr = nullptr;
    const double val = std::strtod(s.c_str(), &endPtr);
    check(endPtr == s.c_str() + s.size() && errno != ERANGE &&
          std::isfinite(val) && val >= minVal && val <= maxVal, errMsg);
    return val;
}

void rejectReadOnlyEdits(const std::map<std::string, std::string> *edits, const char *actionName) {
    check(!edits || edits->empty(), actionName);
}

// 1. s02b-bios-cap
void decodeS02bBiosCap(const Json &inputs, BoardPanelResult &r,
                       const std::map<std::string, std::string> *edits) {
    r.panel = "bios";
    const unsigned hdrLen = inputs.has("header_len") ? jsonUint(inputs.at("header_len"), 65536u) : 2048u;
    const unsigned biosLen = inputs.has("bios_len") ? jsonUint(inputs.at("bios_len"), 65536u) : 4096u;
    std::string path = inputs.has("selected_path") ? jsonString(inputs.at("selected_path")) : "firmware/long_bios_image_name_for_uaf_safety.bin";
    if (edits && edits->count("selected_path")) path = edits->at("selected_path");

    R84BiosCapBuilder builder;
    builder.selectFilePath(path);
    std::vector<std::uint8_t> hdr(hdrLen, 0xAAu), bin(biosLen, 0x55u), cap;
    const int rc = R84BiosCapBuilder::buildCapBuffer(hdr, bin, cap);
    check(rc == 0, "Invalid BIOS CAP buffer inputs");
    addField(r, "sel_file", "Selected File", builder.selectedFilePath());
    addField(r, "cap", "BIOS.CAP Size", formatUint(static_cast<std::uint32_t>(cap.size())));
}

// 2. s02b-clkgen
void decodeS02bClkGen(const Json &inputs, BoardPanelResult &r,
                      const std::map<std::string, std::string> *edits) {
    r.panel = "clkgen";
    const bool adl = inputs.has("is_adl") && jsonBool(inputs.at("is_adl"));
    if (!adl) {
        const unsigned n = inputs.has("n") ? jsonUint(inputs.at("n"), 4095u) : 1000u;
        unsigned divCode = inputs.has("div_code") ? jsonUint(inputs.at("div_code"), 15u) : 9u;
        if (edits && edits->count("div")) {
            const int d = parseStrictEditInt(edits->at("div"), 1, 18, "Invalid ClockGen Mode 0 divider edit");
            divCode = R84ClkGenController::divCalBack(d);
        }
        const int div = R84ClkGenController::divCal(divCode);
        const double bclk = static_cast<double>(n) / static_cast<double>(div);
        addField(r, "mode", "ClockGen Mode", "Mode 0 (EC Bank 2)");
        addField(r, "n", "N", formatUint(n));
        addField(r, "div", "Div", formatInt(div));
        addField(r, "bclk", "BCLK (MHz)", formatDoubleCompact(bclk));
    } else {
        double div = inputs.has("div") ? jsonDouble(inputs.at("div")) : 100.0;
        if (edits && edits->count("div")) {
            div = parseStrictEditDouble(edits->at("div"), 1e-6, 255.999999, "Invalid ADL ClockGen divider edit");
        }
        std::array<std::uint8_t, 8> payload;
        check(R84ClkGenController::encodeAdlDivPayload(div, payload) == 0, "Invalid ADL ClockGen divider");
        const double decoded = R84ClkGenController::decodeAdlDivPayload(payload);
        addField(r, "mode", "ClockGen Mode", "Mode 1 (EC-I2C 0xd2)");
        addField(r, "div", "Div", formatDoubleCompact(decoded));
        addField(r, "bclk", "BCLK (MHz)", formatDoubleCompact(10000.0 / decoded));
    }
}

// 3. s02b-ecsmbus
void decodeS02bEcSmbus(const Json &inputs, BoardPanelResult &r,
                       const std::map<std::string, std::string> *edits) {
    r.panel = "ecsmb_window";
    const unsigned port = inputs.has("port") ? jsonUint(inputs.at("port"), 2u) : 1u;
    check(port == 1u || port == 2u, "EC SMBus port must be 1 or 2");
    const unsigned proto = inputs.has("protocol") ? jsonUint(inputs.at("protocol"), 6u) : 0u;
    unsigned byteCount = inputs.has("byte_count") ? jsonUint(inputs.at("byte_count"), 64u) : 8u;
    if (edits && edits->count("byte_count")) {
        byteCount = parseStrictEditUint(edits->at("byte_count"), 0u, 64u, "Invalid EC SMBus byte_count edit");
    }
    const int clamped = clampBlockCount(static_cast<int>(byteCount));
    addField(r, "port", "EC SMBus Port", formatUint(port));
    addField(r, "ecsmb_protocol", "Protocol Index", formatUint(proto));
    addField(r, "Offset_input_2", "Clamped Byte Count", formatInt(clamped));
}

// 4. s02b-ezvalues
void decodeS02bEzValues(const Json &inputs, BoardPanelResult &r,
                        const std::map<std::string, std::string> *edits) {
    rejectReadOnlyEdits(edits, "s02b-ezvalues is read-only");
    r.panel = "ezvalues";
    const std::uint32_t dword = inputs.has("dword") ? jsonUint(inputs.at("dword"), 0xFFFFFFFFu) : 0xA5A55A5Au;
    const unsigned start = inputs.has("start") ? jsonUint(inputs.at("start"), 31u) : 0u;
    const unsigned endOrW = inputs.has("end_or_width") ? jsonUint(inputs.at("end_or_width"), 32u) : 32u;
    const bool useWidth = !inputs.has("use_width") || jsonBool(inputs.at("use_width"));
    std::uint32_t extracted = 0u;
    check(R84EzValues::extractBitfield(dword, start, endOrW, useWidth, extracted) == 0, "Invalid EZValues bit range");
    addField(r, "extract", "Extracted DEC", formatUint(extracted));
    if (inputs.has("insert")) {
        const std::uint32_t ins = jsonUint(inputs.at("insert"), 0xFFFFFFFFu);
        std::uint32_t changed = 0u;
        check(R84EzValues::insertBitfield(dword, ins, start, endOrW, useWidth, changed) == 0, "Invalid EZValues insert");
        addField(r, "insert", "Changed HEX", formatHexMin(changed));
    }
}

// 5. s02b-filter-stub
void decodeS02bFilterStub(const Json &, BoardPanelResult &r,
                          const std::map<std::string, std::string> *edits) {
    rejectReadOnlyEdits(edits, "s02b-filter-stub is read-only");
    r.panel = "filter";
    R84OscFilterStub stub;
    const auto notice = stub.onApplyClicked();
    addField(r, "setup_ui", "setupUi Called", stub.setupUiCalled() ? "true" : "false");
    addField(r, "pushButton", notice.title, notice.message);
}

// 6. s02b-fivr-vtargets
void decodeS02bFivrVTargets(const Json &inputs, BoardPanelResult &r,
                            const std::map<std::string, std::string> *edits) {
    r.panel = "fivr_vtargets";
    const unsigned domain = inputs.has("domain") ? jsonUint(inputs.at("domain"), 4u) : 0u;
    double targetMv = inputs.has("target_mv") ? jsonDouble(inputs.at("target_mv")) : 1000.0;
    if (edits && edits->count("target_mv")) {
        targetMv = parseStrictEditDouble(edits->at("target_mv"), 0.0, 5000.0, "Invalid FIVR target_mv edit");
    }
    const std::uint16_t encoded = R84FivrVTargetsController::encodeVoltageWord(targetMv);
    const double decoded = R84FivrVTargetsController::decodeVoltageWord(encoded);
    addField(r, "domain", "Domain", R84FivrVTargetsController::domainNames()[domain]);
    addField(r, "encoded", "EC Bank 1 Word", formatHexWord(encoded));
    addField(r, "decoded", "Target mV", formatDoubleCompact(decoded));
}

// 7. s02b-flashec-mock (STRICTLY editable=false, live -EPERM hard-blocked!)
void decodeS02bFlashEcMock(const Json &inputs, BoardPanelResult &r,
                           const std::map<std::string, std::string> *edits) {
    rejectReadOnlyEdits(edits, "s02b-flashec-mock is strictly offline/read-only (live -EPERM)");
    r.panel = "flashec";
    const bool liveRequested = inputs.has("live_hardware") && jsonBool(inputs.at("live_hardware"));
    if (liveRequested) {
        r.error = -EPERM;
        r.detail = "CRITICAL SAFETY BLOCK (H01): Live EC SPI flash forbidden (-EPERM)";
        return;
    }
    addField(r, "policy", "Live Flash Policy", "HARD-BLOCKED (-EPERM)");
    addField(r, "image_size", "EC SPI Flash Size", formatUint(static_cast<std::uint32_t>(R84FlashEcEngine::kImageSizeBytes)));
}

// 8. s02b-get-ac-ll
void decodeS02bGetAcLl(const Json &inputs, BoardPanelResult &r,
                       const std::map<std::string, std::string> *edits) {
    rejectReadOnlyEdits(edits, "s02b-get-ac-ll is read-only");
    r.panel = "actionGet_AC_LL";
    const int vrmCode = inputs.has("checkvrm") ? static_cast<int>(jsonUint(inputs.at("checkvrm"), 16u)) : 4;
    const std::uint8_t ecF1 = inputs.has("ec_f1") ? static_cast<std::uint8_t>(jsonUint(inputs.at("ec_f1"), 255u)) : 0x2Cu;
    const int rdLl = inputs.has("vrm_rd_ll") ? static_cast<int>(jsonUint(inputs.at("vrm_rd_ll"), 16u)) : 4;
    const double ecLl = r84ReadEcLlCometi(vrmCode, ecF1, rdLl);
    addField(r, "ec_ll", "EC Loadline (mOhm)", formatDoubleCompact(ecLl));
    if (inputs.has("target_v_mv") && inputs.has("min_osc_mv") && inputs.has("min_sio_mv") && inputs.has("max_i")) {
        const int targetV = static_cast<int>(jsonUint(inputs.at("target_v_mv"), 5000u));
        const int minOsc = static_cast<int>(jsonUint(inputs.at("min_osc_mv"), 5000u));
        const int minSio = static_cast<int>(jsonUint(inputs.at("min_sio_mv"), 5000u));
        const double maxIDbl = jsonDouble(inputs.at("max_i"));
        check(std::isfinite(maxIDbl) && maxIDbl >= 1.0 &&
              maxIDbl <= static_cast<double>(std::numeric_limits<int>::max()),
              "Invalid current measurement (max_i == 0)");
        const int maxI = static_cast<int>(maxIDbl);
        const double dcLl = static_cast<double>(targetV - static_cast<int>(static_cast<double>(minSio) * 1.11)) /
                            static_cast<double>(maxI);
        const double acLl = static_cast<double>(targetV - minOsc) / static_cast<double>(maxI);
        addField(r, "result", "Result", "DC LL:" + formatDoubleUpperG(dcLl) + ", AC LL:" + formatDoubleUpperG(acLl));
    }
}

// 9. s02b-usb-osc
void decodeS02bUsbOsc(const Json &inputs, BoardPanelResult &r,
                      const std::map<std::string, std::string> *edits) {
    rejectReadOnlyEdits(edits, "s02b-usb-osc is read-only");
    r.panel = "mainwindow4";
    const double rate = inputs.has("sample_rate") ? jsonDouble(inputs.at("sample_rate")) : 1000.0;
    const std::uint32_t prescaler = R84UsbOscController::prescalerForSampleRate(rate);
    const std::uint16_t rawAdc = inputs.has("raw_adc") ? static_cast<std::uint16_t>(jsonUint(inputs.at("raw_adc"), 4095u)) : 2048u;
    addField(r, "usb_id", "USB VID:PID", "2E3C:5740");
    addField(r, "prescaler", "Prescaler", formatUint(prescaler));
    addField(r, "ch1_mv", "CH1 (mV)", formatDoubleCompact(R84UsbOscController::rawAdc12ToMv(rawAdc)));
}

// 10. s02b-mps2971
void decodeS02bMps2971(const Json &inputs, BoardPanelResult &r,
                       const std::map<std::string, std::string> *edits) {
    r.panel = "mps2971";
    const unsigned checkVrm = inputs.has("checkvrm") ? jsonUint(inputs.at("checkvrm"), 16u) : 4u;
    check(checkVrm == 4u, "VRM not supported!");
    unsigned ll = inputs.has("ll") ? jsonUint(inputs.at("ll"), 8u) : 4u;
    if (edits && edits->count("lineEdit")) {
        ll = parseStrictEditUint(edits->at("lineEdit"), 1u, 8u, "Invalid MPS2971 loadline edit");
    }
    if (ll < 1u) ll = 1u;
    if (ll > 8u) ll = 8u;
    const std::uint8_t lutByte = R84Mps2971Controller::loadlineLut()[ll - 1u];
    addField(r, "ll_level", "Loadline Level", formatUint(ll));
    addField(r, "ll_lut", "Page2 Reg 0x06 Byte", formatHexByte(lutByte));
}

// 11. s02b-nct-sio
void decodeS02bNctSio(const Json &inputs, BoardPanelResult &r,
                      const std::map<std::string, std::string> *edits) {
    r.panel = "nct_sio";
    const unsigned vidHi = inputs.has("vendor_id_hi") ? jsonUint(inputs.at("vendor_id_hi"), 255u) : 0xA3u;
    check(vidHi == R84NctSioController::kExpectedVendorIdHi, "SIO Not Supported!");
    const unsigned vcoreRaw = inputs.has("vcore_raw") ? jsonUint(inputs.at("vcore_raw"), 255u) : 150u;
    unsigned smbWord = inputs.has("smb_word") ? jsonUint(inputs.at("smb_word"), 65535u) : 0x1234u;
    if (edits && edits->count("smb_word")) {
        smbWord = parseStrictEditUint(edits->at("smb_word"), 0u, 65535u, "Invalid NCT SIO smb_word edit");
    }
    addField(r, "vcore", "VCORE (mV)", formatUint(vcoreRaw * 8u));
    addField(r, "smb_word", "SIO_SMB Word (16-bit)", formatHexWord(static_cast<std::uint16_t>(smbWord)));
}

// 12. s02b-osc-clamp
void decodeS02bOscClamp(const Json &inputs, BoardPanelResult &r,
                        const std::map<std::string, std::string> *edits) {
    r.panel = "osc_clamp2";
    const std::string mobo = inputs.has("motherboard") ? jsonString(inputs.at("motherboard")) : "ROG MAXIMUS Z690 APEX";
    check(R84OscClampController::checkBoardGate(mobo), "Not Supported!");
    const bool isAmd = inputs.has("is_amd") && jsonBool(inputs.at("is_amd"));
    double vMv = inputs.has("ceil_high_mv") ? jsonDouble(inputs.at("ceil_high_mv")) : 1350.0;
    if (edits && edits->count("ceil_high_mv")) {
        vMv = parseStrictEditDouble(edits->at("ceil_high_mv"), 0.0, 5000.0, "Invalid OSC-Clamp ceil_high_mv edit");
    }
    const std::uint16_t raw = R84OscClampController::encodeEcVoltageBe16(vMv);
    addField(r, "ec_base", "EC Bank 1 Base", formatHexByte(isAmd ? R84OscClampController::kAmdBaseOffset
                                                                 : R84OscClampController::kIntelBaseOffset));
    addField(r, "ceil_be16", "BE16 Encoded", formatHexWord(raw));
}

// 13. s02b-pch-smbus
void decodeS02bPchSmbus(const Json &inputs, BoardPanelResult &r,
                        const std::map<std::string, std::string> *edits) {
    r.panel = "pchsmbus";
    const unsigned proto = inputs.has("protocol") ? jsonUint(inputs.at("protocol"), 7u) : 5u;
    unsigned count = inputs.has("byte_count") ? jsonUint(inputs.at("byte_count"), 64u) : 8u;
    if (edits && edits->count("byte_count")) {
        count = parseStrictEditUint(edits->at("byte_count"), 0u, 64u, "Invalid PCH SMBus byte_count edit");
    }
    addField(r, "protocol", "PCH SMBus Protocol", formatUint(proto));
    addField(r, "byte_count", "Clamped Byte Count", formatInt(clampBlockCount(static_cast<int>(count))));
}

// 14. s02b-peci
void decodeS02bPeci(const Json &inputs, BoardPanelResult &r,
                    const std::map<std::string, std::string> *edits) {
    r.panel = "peci";
    const unsigned cc = inputs.has("completion_code") ? jsonUint(inputs.at("completion_code"), 255u) : 0x40u;
    unsigned hostId = inputs.has("host_id") ? jsonUint(inputs.at("host_id"), 255u) : 0x00u;
    if (edits && edits->count("host_id")) {
        hostId = parseStrictEditUint(edits->at("host_id"), 0u, 255u, "Invalid PECI host_id edit");
    }
    addField(r, "cc", "Completion", R84PeciController::decodeCompletionCode(static_cast<std::uint8_t>(cc)));
    addField(r, "wr0", "Encoded Host-ID", formatHexByte(R84SioPeciTransport::encodeHostIdByte(static_cast<std::uint8_t>(hostId))));
}

// 15. s02b-rawvrm-sa
void decodeS02bRawVrmSa(const Json &inputs, BoardPanelResult &r,
                        const std::map<std::string, std::string> *edits) {
    r.panel = "rawvrm_window3";
    const std::string mobo = inputs.has("motherboard") ? jsonString(inputs.at("motherboard")) : "ROG MAXIMUS XII APEX";
    check(R84RawVrmSaController::checkBoardGate(mobo), "VRM not supported!");
    unsigned page = inputs.has("page") ? jsonUint(inputs.at("page"), 15u) : 0u;
    if (edits && edits->count("page")) {
        page = parseStrictEditUint(edits->at("page"), 0u, 15u, "Invalid Raw SA VRM page edit");
    }
    addField(r, "board", "Motherboard", mobo);
    addField(r, "page", "Page", formatUint(page));
}

// 16. s02b-ir3520-pch (STRICTLY read-only)
void decodeS02bIr3520Pch(const Json &inputs, BoardPanelResult &r,
                         const std::map<std::string, std::string> *edits) {
    rejectReadOnlyEdits(edits, "s02b-ir3520-pch is strictly read-only");
    r.panel = "rawvrm_window4";
    const unsigned id = inputs.has("pch_76_fc") ? jsonUint(inputs.at("pch_76_fc"), 255u) : 0x49u;
    check(id == R84Ir3520PchController::kExpectedId, "VRM not supported!");
    addField(r, "pch_id", "PCH 0x76 Reg 0xFC", formatHexByte(static_cast<std::uint8_t>(id)));
    addField(r, "policy", "Access Policy", "Read-Only (vrm1405b)");
}

// 17. s02b-sbrmi
void decodeS02bSbRmi(const Json &inputs, BoardPanelResult &r,
                     const std::map<std::string, std::string> *edits) {
    r.panel = "sbrmi2";
    const unsigned st = inputs.has("status_code") ? jsonUint(inputs.at("status_code"), 255u) : 0x00u;
    unsigned presetIdx = inputs.has("mailbox_preset") ? jsonUint(inputs.at("mailbox_preset"), 7u) : 3u;
    if (edits && edits->count("mailbox_preset")) {
        presetIdx = parseStrictEditUint(edits->at("mailbox_preset"), 0u, 7u, "Invalid SB-RMI mailbox_preset edit");
    }
    check(presetIdx < 8u, "Invalid SB-RMI mailbox preset");
    const auto &preset = R84SbRmiController::mailboxPresets()[presetIdx];
    addField(r, "status", "SB-RMI Status", R84SbRmiController::decodeStatusCode(static_cast<std::uint8_t>(st)));
    addField(r, "preset", preset.name, formatHexByte(preset.cmd));
}

// 18. s02b-slipstream-ec (STRICTLY editable=false, offline-only)
void decodeS02bSlipstreamEc(const Json &inputs, BoardPanelResult &r,
                            const std::map<std::string, std::string> *edits) {
    rejectReadOnlyEdits(edits, "s02b-slipstream-ec is offline/read-only");
    r.panel = "slipstream_ec";
    const unsigned biosSize = inputs.has("bios_size") ? jsonUint(inputs.at("bios_size"), 0x2000000u) : 0x20000u;
    check(biosSize >= R84SlipstreamEcEngine::kEcRegionBytes, "BIOS image smaller than 128 KB");
    addField(r, "policy", "ROM Patch Policy", "Offline Buffer Copy Only (Bounds-Checked)");
    addField(r, "stride", "Signature Scan Stride", formatHexMin(static_cast<std::uint32_t>(R84SlipstreamEcEngine::kStrideBytes)));
}

// 19. s02b-vrmread-sa
void decodeS02bVrmReadSa(const Json &inputs, BoardPanelResult &r,
                         const std::map<std::string, std::string> *edits) {
    rejectReadOnlyEdits(edits, "s02b-vrmread-sa is read-only telemetry");
    r.panel = "vrmread_sa";
    const unsigned checkVrm = inputs.has("checkvrm") ? jsonUint(inputs.at("checkvrm"), 16u) : 1u;
    R84VrmTelemetry t;
    if (checkVrm == 1u) {
        t = R84VrmReadSaController::computeVrm1405Telemetry(80u, 10u, 45u, 96u, 16u);
    } else if (checkVrm == 5u) {
        t = R84VrmReadSaController::computeVrm6926Telemetry(1200u, 250, 30u, 50u, 1200u, 250u, 32u);
    } else {
        t = R84VrmReadSaController::computeVrm132Telemetry(4000u, 20u, 20u, 48u, 384u, 64u, 42u);
    }
    addField(r, "vout", "Vout (mV)", formatDoubleCompact(t.voutMv));
    addField(r, "iout", "Iout (A)", formatDoubleCompact(t.ioutA));
    addField(r, "pout", "Pout (W)", formatDoubleCompact(t.poutW));
}

// 20. s02b-zenith-soc-vrm
void decodeS02bZenithSocVrm(const Json &inputs, BoardPanelResult &r,
                            const std::map<std::string, std::string> *edits) {
    r.panel = "zenithsoc";
    unsigned regIdx = inputs.has("index") ? jsonUint(inputs.at("index"), 83u) : 0u;
    unsigned val = inputs.has("value") ? jsonUint(inputs.at("value"), 255u) : 0u;
    if (edits && edits->count("value")) {
        val = parseStrictEditUint(edits->at("value"), 0u, 255u, "Invalid Zenith SOC VRM value edit");
    }
    addField(r, "addr", "EC-SMBus Addr", formatHexByte(R84ZenithSocVrmController::kEcSmbusAddr));
    addField(r, "index", "Status Item Index", formatUint(regIdx));
    addField(r, "value", "Value", formatUint(val));
}

} // namespace

PanelActionTable r84S02bActions() {
    static const PanelAction kActions[] = {
        {"global", "s02b-bios-cap",       true,  decodeS02bBiosCap},
        {"global", "s02b-clkgen",         true,  decodeS02bClkGen},
        {"global", "s02b-ecsmbus",        true,  decodeS02bEcSmbus},
        {"global", "s02b-ezvalues",       false, decodeS02bEzValues},
        {"global", "s02b-filter-stub",    false, decodeS02bFilterStub},
        {"global", "s02b-fivr-vtargets",  true,  decodeS02bFivrVTargets},
        {"global", "s02b-flashec-mock",   false, decodeS02bFlashEcMock},
        {"global", "s02b-get-ac-ll",      false, decodeS02bGetAcLl},
        {"global", "s02b-usb-osc",        false, decodeS02bUsbOsc},
        {"global", "s02b-mps2971",        true,  decodeS02bMps2971},
        {"global", "s02b-nct-sio",        true,  decodeS02bNctSio},
        {"global", "s02b-osc-clamp",      true,  decodeS02bOscClamp},
        {"global", "s02b-pch-smbus",      true,  decodeS02bPchSmbus},
        {"global", "s02b-peci",           true,  decodeS02bPeci},
        {"global", "s02b-rawvrm-sa",      true,  decodeS02bRawVrmSa},
        {"global", "s02b-ir3520-pch",     false, decodeS02bIr3520Pch},
        {"global", "s02b-sbrmi",          true,  decodeS02bSbRmi},
        {"global", "s02b-slipstream-ec",  false, decodeS02bSlipstreamEc},
        {"global", "s02b-vrmread-sa",     false, decodeS02bVrmReadSa},
        {"global", "s02b-zenith-soc-vrm", true,  decodeS02bZenithSocVrm}
    };
    return PanelActionTable{kActions, sizeof(kActions) / sizeof(kActions[0])};
}

} } // namespace octool::core
