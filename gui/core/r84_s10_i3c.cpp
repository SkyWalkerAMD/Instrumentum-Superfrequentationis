// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s10_i3c.h"
#include "bounded_json.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <sstream>

namespace octool { namespace core {

// Out-of-line definitions for C++11 ODR-use safety.
const char *R8I3cUartTransport::kStm32VendorId = "0483";
const char *R8I3cUartTransport::kStm32ProductId = "5740";
const std::uint32_t R8I3cUartTransport::kBaudRate;
const std::uint32_t R8I3cUartTransport::kDefaultTimeoutMs;
const std::size_t R8I3cUartTransport::kFrameBytes;

const int R8I3cUartSession::kInvalidFd;
const std::size_t R8I3cFrameReassembler::kMaxOverflowBytes;
const std::size_t R8I3cFrameQueue::kDefaultCapacity;
const std::uint32_t R8I3cReceivePoller::kDefaultReconnectBackoffUs;
const std::uint32_t R8I3cReceivePoller::kDefaultConnectedIdleYieldUs;
const std::size_t R8I3cSelectionKit::kRawStructBytes;
const int R8I3cRegisterGrid::kAlignRightVCenter;
const int R8I3cRegisterGrid::kQtBlueColorId;
const std::size_t R8I3cRegisterGrid::kMaxBufferBytes;

const std::uint32_t R8I3cMasterController::kMonitorIntervalMs;
const unsigned R8I3cMasterController::kHjRoleIbiTickPeriod;
const std::uint64_t R8I3cMasterController::kDefaultMaxAckWaitUs;
const std::uint32_t R8I3cMasterController::kDefaultAckPollDelayUs;

namespace {

std::uint16_t readLe16(const std::uint8_t *p) {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) |
                                      (static_cast<std::uint16_t>(p[1]) << 8u));
}

std::uint32_t readLe32(const std::uint8_t *p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8u) |
           (static_cast<std::uint32_t>(p[2]) << 16u) |
           (static_cast<std::uint32_t>(p[3]) << 24u);
}

std::uint64_t readLe64(const std::uint8_t *p) {
    return static_cast<std::uint64_t>(readLe32(p)) |
           (static_cast<std::uint64_t>(readLe32(p + 4)) << 32u);
}

void writeLe16(std::uint8_t *p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
}

void writeLe32(std::uint8_t *p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
    p[2] = static_cast<std::uint8_t>((v >> 16u) & 0xFFu);
    p[3] = static_cast<std::uint8_t>((v >> 24u) & 0xFFu);
}

void writeLe64(std::uint8_t *p, std::uint64_t v) {
    writeLe32(p, static_cast<std::uint32_t>(v & 0xFFFFFFFFu));
    writeLe32(p + 4, static_cast<std::uint32_t>((v >> 32u) & 0xFFFFFFFFu));
}

std::string trimAscii(const std::string &s) {
    std::size_t first = 0u;
    while (first < s.size() &&
           (s[first] == ' ' || s[first] == '\t' || s[first] == '\r' || s[first] == '\n')) {
        ++first;
    }
    std::size_t last = s.size();
    while (last > first &&
           (s[last - 1u] == ' ' || s[last - 1u] == '\t' ||
            s[last - 1u] == '\r' || s[last - 1u] == '\n')) {
        --last;
    }
    return s.substr(first, last - first);
}

int parseHexUint32Strict(const std::string &text, std::uint32_t &out, std::uint32_t maxVal) {
    out = 0u;
    std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return -EINVAL;
    if (trimmed.size() >= 2u && trimmed[0] == '0' && (trimmed[1] == 'x' || trimmed[1] == 'X')) {
        trimmed = trimmed.substr(2u);
        if (trimmed.empty()) return -EINVAL;
    }
    std::uint64_t acc = 0u;
    for (std::size_t i = 0u; i < trimmed.size(); ++i) {
        const char ch = trimmed[i];
        unsigned digit = 16u;
        if (ch >= '0' && ch <= '9') digit = static_cast<unsigned>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') digit = static_cast<unsigned>(ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F') digit = static_cast<unsigned>(ch - 'A' + 10);
        else return -EINVAL;
        acc = (acc << 4u) | static_cast<std::uint64_t>(digit);
        if (acc > static_cast<std::uint64_t>(maxVal)) return -ERANGE;
    }
    out = static_cast<std::uint32_t>(acc);
    return 0;
}

std::string hexUpperNoPrefix(std::uint32_t value) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%X", static_cast<unsigned>(value));
    return std::string(buf);
}

std::string hexLowerNoPrefix(std::uint32_t value) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%x", static_cast<unsigned>(value));
    return std::string(buf);
}

std::string hexByte0x(std::uint8_t value) {
    char buf[8];
    std::snprintf(buf, sizeof(buf), "0x%02X", static_cast<unsigned>(value));
    return std::string(buf);
}

void addPanelField(BoardPanelResult &r,
                   const std::string &control,
                   const std::string &label,
                   const std::string &value) {
    r.fields.emplace_back(control, label, value, value);
}

} // namespace

// ============================================================================
// 0. 42-Class Inventory
// ============================================================================

const std::vector<R84S10ClassInventoryEntry> &r84S10ClassInventory() {
    static const std::vector<R84S10ClassInventoryEntry> kInventory = {
        {"MY_UART", "Non-Qt", false, 0x118u, "0x3b6970", "STM32 VCP 0483:5740 B1152000 64-B UART transport (S10-B10 fix)"},
        {"I3C_MASTER", "Non-Qt", false, 0x480u, "0x3b3bf0", "Master protocol engine (opcodes 0x01..0x24, 0x31/0x32, CCCs)"},
        {"I3C_SLAVE", "Non-Qt", false, 0x300u, "0x3b40e0", "Slave protocol engine (opcodes 0x23, 0x26, 0x28..0x2b, 0x2d)"},
        {"SpreadSheetItem", "QTableWidgetItem", false, 0x30u, "0x9d95bd", "Hex cell item (align right+vcenter 0x82, Qt::blue 9, no formulas)"},
        {"SpreadSheet", "QMainWindow", true, 0x38u, "0x9d92c0", "Reusable uppercase-hex register grid (rows x cols, colW*fontH+5)"},
        {"SpreadSheetDelegate", "QStyledItemDelegate", true, 0x10u, "0x9d9810", "QLineEdit editor with column QCompleter skipping row 0"},
        {"i3c_select_wizard", "QWizard", true, 0x38u, "0x5a9560", "Full 6-page wizard (start ID 0: Master or Slave)"},
        {"i3c_select_wizard_master", "QWizard", true, 0x38u, "0x5a93b0", "Master-only wizard (start ID 1, forces kit[1]=1: 1->2->5)"},
        {"i3c_select_wizard_slave", "QWizard", true, 0x38u, "0x5a5a30", "Slave-only wizard (start ID 3, forces kit[1]=0: 3->4->5)"},
        {"i3c_select_wizard_slave_or_master_page", "QWizardPage", true, 0x50u, "0x5a12e0", "Page 0: Start as Master or Slave (Master->1, Slave->3)"},
        {"i3c_select_wizard_master_config_page", "QWizardPage", true, 0x138u, "0x5a5be0", "Page 1: Configure Master (policies, BCR/DCR, timing, limits), next=2"},
        {"i3c_select_wizard_master_init_page", "QWizardPage", true, 0x48u, "0x5a0810", "Page 2: kit[2] clean_bus_init, next=5"},
        {"i3c_select_wizard_slave_config_page", "QWizardPage", true, 0x1f8u, "0x5a1780", "Page 3: 28-B slave config (+0x50..+0x6b) + 48-bit PID (+0x88..+0x93), next=4"},
        {"i3c_select_wizard_slave_imitate_page", "QWizardPage", true, 0x50u, "0x59f680", "Page 4: kit[0x94] impersonate_en & kit[0x95] dyn_addr, next=5"},
        {"i3c_select_wizard_Conclusion_end_page", "QWizardPage", true, 0x40u, "0x5a0ac0", "Page 5: Final summary page, next=-1"},
        {"i3c_i2c_slave", "QWidget", true, 0x250u, "0x591a60", "Slave top-level UI (tabs, HotJoin, ReqMaster, role switch to Master)"},
        {"i3c_i2c_slave_Working_Thread", "QThread", true, 0x28u, "0x5913f0", "Slave 64-B UART receive thread (S10-B2 partial-read fix)"},
        {"i3c_i2c_slave_activity", "QWidget", true, 0x378u, "0x58dec0", "Slave 21 live status fields + 256-B TX/RX SpreadSheets"},
        {"true_i3c_master", "QWidget", true, 0x230u, "0xa06250", "Master top-level UI (20 modes, 57 CCCs, 33 DefBytes, 64-B grids, 500ms timer)"},
        {"ui_ibi_Working_Thread", "QThread", true, 0x28u, "0x9f8e20", "Master 64-B UART receive thread (S10-B1 inverted-connect fix)"},
        {"i3c_bus_characteristics", "QWidget", true, 0x180u, "0xa02fe0", "Tab 1 (Bus): live bus characteristics display & update"},
        {"i3c_slave_characteristics", "QWidget", true, 0x2d0u, "0x9f9190", "Tabs >=2 (Slave0x<addr>): decoded BCR/DCR/PID/MXDS/CAPS/XTIME fields"},
        {"true_i3c_master_I3C_CCC_NONE", "QWidget", true, 0x48u, "0x59efd0", "Mode 0: Address Hex (90), Wr Len (1), Rd Len (0)"},
        {"true_i3c_master_i3c_ccctype_reset", "QWidget", true, 0x40u, "0x59edd0", "Mode 1: CCC Reset DAA -> I3C_MASTER::ccc_reset()"},
        {"true_i3c_master_i3c_ccctype_setaasa", "QWidget", true, 0x40u, "0x59ebb0", "Mode 2: Use Static Address -> I3C_MASTER::SETASA()"},
        {"true_i3c_master_i3c_ccctype_fc", "QWidget", true, 0x50u, "0x59e4d0", "Mode 3: Broadcast CCC (Rsvd=FC, CCC=0, Wr=1, Rd=0)"},
        {"true_i3c_master_i3c_ccctype_fc_direct", "QWidget", true, 0x58u, "0x59dca0", "Mode 4: Direct CCC (Rsvd=FC, CCC=0, Addr=10, Wr=1, Rd=0)"},
        {"true_i3c_master_i3c_ccctype_bus_init", "QWidget", true, 0x40u, "0x59daa0", "Mode 5: Perform Bus Init -> 34-step I3C_MASTER init sequence"},
        {"true_i3c_master_i3c_ccctype_entdaa", "QWidget", true, 0x40u, "0x59d740", "Mode 6: Enter Dynamic Addr Arbitration -> businit2()"},
        {"true_i3c_master_i3c_ccctype_fc_direct_just_addr", "QWidget", true, 0x48u, "0x59d1d0", "Mode 7: Direct CCC addr-only (Rsvd=FC, CCC=0, Addr=10)"},
        {"true_i3c_master_i3c_ccctype_hdr_ddr", "QWidget", true, 0x58u, "0x59c9b0", "Mode 8: HDR-DDR (Rsvd=FC, Addr=10, Cmd=0, Wr=1, Rd=0; S10-B4 fix)"},
        {"true_i3c_master_i3c_ccctype_DefiningByte_Broadcast", "QWidget", true, 0x58u, "0x59c190", "Mode 9: DefByte Broadcast (Rsvd=FC, CCC=0, DefByte=0, Wr=1, Rd=0)"},
        {"true_i3c_master_i3c_ccctype_DefiningByte_Direct", "QWidget", true, 0x60u, "0x59b810", "Mode 10: DefByte Direct (Rsvd=FC, CCC=0, DefByte=0, Addr=10, Wr=1, Rd=0)"},
        {"true_i3c_master_i3c_Reset_num_static_slaves", "QWidget", true, 0x40u, "0x59b610", "Mode 11: Reset I3C Slave Static Addr -> reset_num_static_slavenum()"},
        {"true_i3c_master_i3c_Broadcast_Header", "QWidget", true, 0x50u, "0x59af40", "Mode 12: Broadcast Header (Rsvd=FC, Addr=10, Wr=1, Rd=0)"},
        {"true_i3c_master_i3c_Byte", "QWidget", true, 0x50u, "0x59a940", "Mode 13: I3C SMBus Byte (Addr=10, Cmd=0, Data, Read checkbox)"},
        {"true_i3c_master_i3c_Word", "QWidget", true, 0x50u, "0x59a340", "Mode 14: I3C SMBus Word (Addr=10, Cmd=0, Data, Read checkbox)"},
        {"true_i3c_master_i3c_Block", "QWidget", true, 0x50u, "0x599c80", "Mode 15: I3C SMBus Block (Addr=10, Cmd=0, Wr=4, Rd=0)"},
        {"true_i3c_master_i2c_Byte", "QWidget", true, 0x50u, "0x599680", "Mode 16: I2C SMBus Byte (Addr=10, Cmd=0, Data, Read checkbox)"},
        {"true_i3c_master_i2c_Word", "QWidget", true, 0x50u, "0x599080", "Mode 17: I2C SMBus Word (Addr=10, Cmd=0, Data, Read checkbox)"},
        {"true_i3c_master_i2c_Block", "QWidget", true, 0x58u, "0x5989c0", "Mode 18: I2C SMBus Block (Addr=10, Cmd=0, Wr=4, Rd=0)"},
        {"true_i3c_master_role_handover", "QWidget", true, 0x40u, "0x598690", "Mode 19: Role Handover (Target Address Hex=10, Role Request)"}
    };
    return kInventory;
}

// ============================================================================
// 1. MY_UART Session (Fixes S10-B10)
// ============================================================================

R8I3cUartSession::R8I3cUartSession(R8I3cUartTransport &transport, R84S10Mode mode)
    : transport_(transport),
      mode_(mode),
      fd_(kInvalidFd),
      connected_(false),
      vtime_(0),
      closeCallsSuppressed_(0),
      disconnectFaultObserved_(false),
      lastErrno_(0) {}

R8I3cUartSession::~R8I3cUartSession() {
    close();
}

std::uint8_t R8I3cUartSession::computeVtime(std::uint32_t timeoutMs) {
    // F-03 fix: saturate before +99u addition to prevent uint32 wraparound on >= 0xFFFFFF9Du.
    if (timeoutMs >= 25500u) return 255u;
    return static_cast<std::uint8_t>((timeoutMs + 99u) / 100u);
}

R8I3cUartOpenResult R8I3cUartSession::openMatchingStm32(const std::string &vendorId,
                                                        const std::string &productId,
                                                        std::uint32_t baudRate,
                                                        std::uint32_t timeoutMs) {
    R8I3cUartOpenResult res;
    res.configuredBaud = baudRate;
    res.configuredTimeoutMs = timeoutMs;
    res.vtimeDeciseconds = computeVtime(timeoutMs);
    res.vminBytes = 0u;

    close();
    disconnectFaultObserved_ = false;
    lastErrno_ = 0;

    const std::vector<R8UsbSerialDevice> devs = transport_.enumerateDevices();
    std::string matched;
    for (std::size_t i = 0u; i < devs.size(); ++i) {
        if (devs[i].vendorId == vendorId && devs[i].productId == productId) {
            matched = devs[i].devPath;
            break;
        }
    }

    if (matched.empty()) {
        res.error = -ENODEV;
        res.logLine = "No matching devices found\n";
        fd_ = kInvalidFd;
        connected_ = false;
        lastErrno_ = -ENODEV;
        // S10-B10: original MY_UART left fd uninitialized and closed it in dtor!
        if (mode_ == R84S10Mode::FaithfulElfReplay) {
            res.legacyUninitFdCloseRiskWitnessed = true;
        }
        return res;
    }

    const int rc = transport_.openPort(matched, baudRate, timeoutMs);
    if (rc < 0) {
        res.error = rc;
        res.matchedDevPath = matched;
        res.logLine = "open error";
        fd_ = kInvalidFd;
        connected_ = false;
        lastErrno_ = rc;
        return res;
    }

    fd_ = (rc > 0) ? rc : 3;
    connected_ = transport_.isConnected();
    devicePath_ = matched;
    vtime_ = res.vtimeDeciseconds;
    res.matchedDevPath = matched;
    res.error = connected_ ? 0 : -EIO;
    return res;
}

void R8I3cUartSession::close() {
    if (fd_ >= 0) {
        transport_.closePort();
        fd_ = kInvalidFd;
        connected_ = false;
        devicePath_.clear();
    } else {
        // S10-B10 fix: never call close() on an invalid/uninitialized descriptor!
        ++closeCallsSuppressed_;
        connected_ = false;
    }
}

void R8I3cUartSession::handleIoError(int rc) {
    lastErrno_ = rc;
    if (rc == -EIO || rc == -ENODEV) {
        disconnectFaultObserved_ = true;
        connected_ = false;
        close();
    }
}

int R8I3cUartSession::sendFrame(const R8I3cFrame64 &frame) {
    if (!isConnected()) {
        lastErrno_ = -ENODEV;
        return -ENODEV;
    }
    const int rc = transport_.send64(frame.data());
    if (rc < 0) {
        handleIoError(rc);
        return rc;
    }
    return rc;
}

int R8I3cUartSession::receiveChunk(std::uint8_t *out, std::size_t maxLen) {
    if (!out || maxLen == 0u) return -EINVAL;
    if (!isConnected()) {
        lastErrno_ = -ENODEV;
        return -ENODEV;
    }
    const std::size_t clamped = std::min<std::size_t>(maxLen, R8I3cUartTransport::kFrameBytes);
    std::uint8_t tmp[64];
    std::memset(tmp, 0, sizeof(tmp));
    const int rc = transport_.receive64(tmp, clamped);
    if (rc < 0) {
        handleIoError(rc);
        return rc;
    }
    const std::size_t got = std::min<std::size_t>(static_cast<std::size_t>(rc), clamped);
    if (got > 0u) {
        std::memcpy(out, tmp, got);
    }
    return static_cast<int>(got);
}

// ============================================================================
// 2. 64-Byte Codec, Reassembler, Bounded Queue & Poller (S10-B1/B2/B6/B9)
// ============================================================================

R8I3cFrame64 encodeArbiFrame(const R8I3cHostFrameFields &fields) {
    R8I3cFrame64 frame;
    frame.fill(0u);
    frame[0] = static_cast<std::uint8_t>('a');
    frame[1] = static_cast<std::uint8_t>('r');
    frame[2] = static_cast<std::uint8_t>('b');
    frame[3] = static_cast<std::uint8_t>('i');
    frame[4] = fields.opcode;
    frame[5] = fields.wrLen;
    frame[6] = fields.rdLen;
    frame[7] = fields.addrOrOffset;
    frame[8] = fields.ccc;
    frame[9] = fields.hasDefByte;
    frame[10] = fields.defByte;
    const std::size_t copyLen = std::min<std::size_t>(fields.payload.size(), 53u);
    if (copyLen > 0u) {
        std::memcpy(&frame[11], fields.payload.data(), copyLen);
    }
    return frame;
}

R8I3cRxFrameKind classifyRxFrame(const R8I3cFrame64 &frame) {
    if (frame[0] == static_cast<std::uint8_t>('a') &&
        frame[1] == static_cast<std::uint8_t>('r') &&
        frame[2] == static_cast<std::uint8_t>('b')) {
        return R8I3cRxFrameKind::ArbBinary;
    }
    if (frame[0] == static_cast<std::uint8_t>('m') &&
        frame[1] == static_cast<std::uint8_t>('e') &&
        frame[2] == static_cast<std::uint8_t>('s')) {
        return R8I3cRxFrameKind::MesAscii;
    }
    return R8I3cRxFrameKind::Unknown;
}

R8I3cDecodedRxFrame decodeRxFrame(const R8I3cFrame64 &frame) {
    R8I3cDecodedRxFrame out;
    out.kind = classifyRxFrame(frame);
    if (out.kind == R8I3cRxFrameKind::ArbBinary) {
        out.opcode = frame[4];
        out.wrLen = frame[5];
        out.rdLen = frame[6];
        out.addrOrCmd = frame[7];
        const std::size_t payloadLen = std::min<std::size_t>(
            32u, static_cast<std::size_t>(out.wrLen) + static_cast<std::size_t>(out.rdLen));
        out.payload.assign(frame.begin() + 11, frame.begin() + 11 + static_cast<std::ptrdiff_t>(payloadLen));
    } else if (out.kind == R8I3cRxFrameKind::MesAscii) {
        // S10-B6 fix: scan strictly within [4..63] (max 60 bytes); never execute p[64] = 0!
        std::size_t msgLen = 0u;
        while (msgLen < 60u && frame[4u + msgLen] != 0u) {
            ++msgLen;
        }
        out.asciiMessage.assign(reinterpret_cast<const char *>(&frame[4]), msgLen);
        // Every "mes" packet in the original ELF wrote p[64] = 0 past malloc(64).
        out.legacyMesgOverflowRiskWitnessed = true;
    }
    return out;
}

R8I3cFrameReassembler::R8I3cFrameReassembler(R84S10Mode mode)
    : mode_(mode),
      accumLen_(0u),
      overflowDroppedBytes_(0u),
      legacyOverwriteWitnessed_(false) {
    accum_.fill(0u);
}

void R8I3cFrameReassembler::reset() {
    accum_.fill(0u);
    accumLen_ = 0u;
    overflow_.clear();
    overflowDroppedBytes_ = 0u;
    legacyOverwriteWitnessed_ = false;
}

bool R8I3cFrameReassembler::feedChunk(const std::uint8_t *data,
                                      std::size_t len,
                                      R8I3cFrame64 &frameOut) {
    if (!data || len == 0u) {
        // Check if overflow queue already holds enough bytes.
        while (accumLen_ < 64u && !overflow_.empty()) {
            accum_[accumLen_++] = overflow_.front();
            overflow_.pop_front();
        }
        if (accumLen_ == 64u) {
            frameOut = accum_;
            accum_.fill(0u);
            accumLen_ = 0u;
            while (accumLen_ < 64u && !overflow_.empty()) {
                accum_[accumLen_++] = overflow_.front();
                overflow_.pop_front();
            }
            return true;
        }
        return false;
    }

    if (mode_ == R84S10Mode::FaithfulElfReplay) {
        // S10-B2 witness: original i3c_i2c_slave_Working_Thread passed &buf[0]
        // on every partial read while still adding len to buf_len!
        if (accumLen_ > 0u) {
            legacyOverwriteWitnessed_ = true;
        }
        const std::size_t bounded = std::min<std::size_t>(len, 64u);
        std::memcpy(accum_.data(), data, bounded);
        accumLen_ = std::min<std::size_t>(64u, accumLen_ + bounded);
        if (accumLen_ >= 64u) {
            frameOut = accum_;
            accum_.fill(0u);
            accumLen_ = 0u;
            return true;
        }
        return false;
    }

    // SafeHardwareWrite: append strictly at &accum_[accumLen_] with bounded overflow_.
    for (std::size_t i = 0u; i < len; ++i) {
        if (accumLen_ < 64u) {
            accum_[accumLen_++] = data[i];
        } else if (overflow_.size() < kMaxOverflowBytes) {
            overflow_.push_back(data[i]);
        } else {
            ++overflowDroppedBytes_;
        }
    }
    if (accumLen_ == 64u) {
        frameOut = accum_;
        accum_.fill(0u);
        accumLen_ = 0u;
        while (accumLen_ < 64u && !overflow_.empty()) {
            accum_[accumLen_++] = overflow_.front();
            overflow_.pop_front();
        }
        return true;
    }
    return false;
}

int R8I3cFrameReassembler::pollOnce(R8I3cUartSession &session, R8I3cFrame64 &frameOut) {
    // F-04 fix: drain queued frames in accum_/overflow_ first and refill accum_
    // from overflow_ so fresh UART reads never overtake queued overflow bytes.
    if (accumLen_ == 64u || !overflow_.empty()) {
        if (feedChunk(nullptr, 0u, frameOut)) {
            return 1;
        }
    }
    const std::size_t need = (mode_ == R84S10Mode::SafeHardwareWrite)
                                 ? (64u - accumLen_)
                                 : 64u;
    std::uint8_t chunk[64];
    std::memset(chunk, 0, sizeof(chunk));
    const int rc = session.receiveChunk(chunk, need);
    if (rc < 0) return rc;
    if (rc == 0) return 0;
    return feedChunk(chunk, static_cast<std::size_t>(rc), frameOut) ? 1 : 0;
}

R8I3cFrameQueue::R8I3cFrameQueue(std::size_t maxCapacity)
    : maxCapacity_(maxCapacity == 0u ? 1u : maxCapacity),
      totalPushed_(0u),
      droppedOldest_(0u) {}

void R8I3cFrameQueue::push(const R8I3cFrame64 &frame) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (items_.size() >= maxCapacity_) {
        items_.pop_front();
        ++droppedOldest_;
    }
    items_.push_back(frame);
    ++totalPushed_;
}

bool R8I3cFrameQueue::pop(R8I3cFrame64 &out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (items_.empty()) return false;
    out = items_.front();
    items_.pop_front();
    return true;
}

void R8I3cFrameQueue::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    items_.clear();
}

std::size_t R8I3cFrameQueue::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return items_.size();
}

std::uint64_t R8I3cFrameQueue::totalPushed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return totalPushed_;
}

std::uint64_t R8I3cFrameQueue::droppedOldestCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return droppedOldest_;
}

R8I3cReceivePoller::R8I3cReceivePoller(R84S10Mode mode,
                                       std::uint32_t reconnectBackoffUs,
                                       std::uint32_t connectedIdleYieldUs)
    : mode_(mode),
      reconnectBackoffUs_(reconnectBackoffUs),
      connectedIdleYieldUs_(connectedIdleYieldUs),
      reassembler_(mode) {}

R8I3cPollStepResult R8I3cReceivePoller::pollStep(R8I3cUartSession &session,
                                                 R8I3cFrameQueue &queue) {
    R8I3cPollStepResult res;
    if (mode_ == R84S10Mode::FaithfulElfReplay) {
        // S10-B1 witness: ui_ibi_Working_Thread inverted `connected` branch!
        if (session.isConnected()) {
            res.legacyInvertedConnectSpinWitnessed = true;
            res.readAttempted = false;
            res.backedOff = false;
            return res;
        }
        // When disconnected, original ELF called receive_packet()!
        res.readAttempted = true;
        R8I3cFrame64 frame;
        const int rc = reassembler_.pollOnce(session, frame);
        if (rc < 0) res.error = rc;
        else if (rc > 0) {
            queue.push(frame);
            res.frameProduced = true;
        }
        return res;
    }

    // SafeHardwareWrite: read ONLY when connected; bounded backoff when disconnected.
    if (!session.isConnected()) {
        res.backedOff = true;
        res.error = session.transport().clock().delayUs(reconnectBackoffUs_);
        return res;
    }

    res.readAttempted = true;
    R8I3cFrame64 frame;
    const int rc = reassembler_.pollOnce(session, frame);
    if (rc < 0) {
        res.error = rc;
        return res;
    }
    if (rc > 0) {
        queue.push(frame);
        res.frameProduced = true;
    } else if (connectedIdleYieldUs_ > 0u) {
        // D13-G-12: ELF ui_ibi_Working_Thread (0x9f8f05) & i3c_i2c_slave_Working_Thread
        // (0x5914c1) call QThread::usleep(100) so non-blocking idle polls never spin at 100% CPU.
        res.backedOff = true;
        res.error = session.transport().clock().delayUs(connectedIdleYieldUs_);
    }
    return res;
}

// ============================================================================
// 3. Error Decoder & ENTDAA Descriptor Decoder (Fixes S10-B7 / D13-G-06)
// ============================================================================

const std::vector<R8I3cErrorEntry> &r84S10ErrorTable() {
    static const std::vector<R8I3cErrorEntry> kErrors = {
        // Exact evaluation order & strings verified from Cloud Ghidra 12.1.4
        // true_i3c_master::ibied (0x9fd4c0), clear_pending (0x9ff770), i3c_i2c_slave::clear_pending (0x597990).
        // Note (D13-G-06): Ghidra proved all 24 runtime error strings are NUL-terminated via
        // immediate tail stores after GCC 16-byte SIMD .rodata loads; legacyElfBleed retains
        // the historical static-chunk metadata for compatibility witnesses only.
        {0x000010u, true,  "Ill Format CCC",            "Ill Format CCC\r\n"},
        {0x020000u, false, "TIMEOUT",                   "TIMEOUT\r\n"},
        {0x100000u, false, "SIZE mismatch",             "SIZE mismatch\r\n"},
        {0x000011u, true,  "Data Corrupt",              "Data Corrupt\r\n"},
        {0x010000u, false, "DMA error",                 "DMA error\r\n"},
        {0x040000u, false, "DMA param error",           "DMA param error\r\n"},
        {0x000012u, true,  "Broadcast Nack",            "Broadcast Nack\r\n"},
        {0x000013u, true,  "New Controller Fail",       "New Controller Fail\r\n"},
        {0x000018u, true,  "Invalid Broadcast Address", "Invalid Broadcast Address\r\n"},
        {0x000019u, true,  "Invalid CCC",               "Invalid CCC\r\n"},
        {0x00001au, true,  "Par Error when Wr",         "Par Error when Wr\r\n"},
        {0x00001bu, true,  "Par Error When SetDASA",    "Par Error When SetDASA\r\n"},
        {0x00001cu, true,  "Missing Arb Header",        "Missing Arb Header\r\n"},
        {0x00001du, true,  "Ill Format CCC (TE5)",      "Ill Format CCC\r\n"},
        {0x00001eu, true,  "Data Corrupt (TE6)",        "Data Corrupt\r\n"},
        {0x000400u, false, "Error during handoff",      "Error during handoff\r\n"},
        {0x000200u, false, "Data Nack",                 "Data Nack\r\n"},
        {0x000100u, false, "Addr Nack",                 "Addr Nack\r\n"},
        {0x000080u, false, "FIFO ov/underun",           "FIFO ov/underun\r\n"},
        {0x000040u, false, "RxTx FIFO ov/underun",      "RxTx FIFO ov/underun\r\n"},
        {0x000020u, false, "SCL Stall Error",           "SCL Stall Error\r\n"},
        {0x080000u, false, "Invalid Param",             "Invalid Param\r\n"},
        {0x200000u, false, "I3C Not Allowed",           "I3C Not Allowed\r\n"},
        {0x400000u, false, "DAA Error",                 "DAA Error\r\n"}
    };
    return kErrors;
}

R8I3cErrorDecodeResult decodeI3cErrorMask(std::uint32_t errorMask, R84S10Mode mode) {
    R8I3cErrorDecodeResult res;
    res.rawMask = errorMask;
    const std::vector<R8I3cErrorEntry> &table = r84S10ErrorTable();

    if (mode == R84S10Mode::FaithfulElfReplay) {
        unsigned low5Hits = 0u;
        for (std::size_t i = 0u; i < table.size(); ++i) {
            if ((errorMask & table[i].codeOrMask) != 0u) {
                if (table[i].isLow5BitProtocolCode) ++low5Hits;
                if (res.messages.empty()) {
                    res.combinedLog = "I3C Error ";
                }
                // Ghidra 12.1.4 verified all 24 runtime strings are NUL-terminated (no Target Address Hex bleed).
                // Preserve legacyNonNulBleedWitnessed flag on SIMD-loaded 16-B chunk entries for compat witnesses.
                if (table[i].codeOrMask == 0x200000u || table[i].codeOrMask == 0x000010u) {
                    res.legacyNonNulBleedWitnessed = true;
                }
                res.messages.push_back(table[i].cleanMessage);
                res.combinedLog += table[i].legacyElfBleed;
            }
        }
        if (low5Hits > 1u) {
            res.legacyMultiBitFanoutWitnessed = true;
        }
        return res;
    }

    // SafeHardwareWrite: exact 5-bit protocol error match on bits [4:0],
    // independent single-bit flags for bits [31:5], clean NUL-terminated strings,
    // and ELF "I3C Error " log prefix when at least one error matches (D13-G-06).
    const std::uint32_t low5 = errorMask & 0x1Fu;
    for (std::size_t i = 0u; i < table.size(); ++i) {
        const bool matched = table[i].isLow5BitProtocolCode
                                 ? (low5 == table[i].codeOrMask)
                                 : ((errorMask & table[i].codeOrMask) != 0u);
        if (matched) {
            if (res.messages.empty()) {
                res.combinedLog = "I3C Error ";
            }
            res.messages.push_back(table[i].cleanMessage);
            res.combinedLog += table[i].cleanMessage;
            res.combinedLog += "\n";
        }
    }
    return res;
}

R8I3cEntdaaDescriptor decodeEntdaaDescriptor(const R8I3cFrame64 &frame, R84S10Mode mode) {
    R8I3cEntdaaDescriptor desc;
    // Exact byte layout verified from true_i3c_master::ibied (0x9fdb60..0x9fde20):
    desc.maxDataSpeedLimit = frame[11];
    desc.ibiReqCapable = frame[12];
    desc.ibiPayload = frame[13];
    desc.offlineCapable = frame[14];
    desc.virtualTargetSupport = frame[15];
    desc.advancedCapabilities = frame[16];
    desc.deviceRole = frame[17];
    desc.dcr = readLe32(&frame[19]);
    desc.mipiMid = readLe16(&frame[23]);
    desc.idtsel = frame[25];
    desc.partId = readLe16(&frame[26]);
    desc.mipiId = frame[28];

    char buf[384];
    if (mode == R84S10Mode::FaithfulElfReplay) {
        // D13-G-06: real ELF uStack_448 overwrite bug in true_i3c_master::ibied & clear_pending:
        // __sprintf_chk(&uStack_448, "DCR 0x%lx\n") overwrites BCR, then "PID \0" at offset 0
        // overwrites DCR, leaving ONLY the PID line in the emitted log!
        desc.legacyEntdaaBcrDcrClobberedWitnessed = true;
        desc.legacyVClamp2BleedWitnessed = true; // Compat alias
        std::snprintf(
            buf,
            sizeof(buf),
            "PID MIPIMID 0x%x,IDTSEL 0x%x,PartID 0x%x,MIPIID 0x%x,",
            static_cast<unsigned>(desc.mipiMid),
            static_cast<unsigned>(desc.idtsel),
            static_cast<unsigned>(desc.partId),
            static_cast<unsigned>(desc.mipiId));
        desc.formattedLog = buf;
        return desc;
    }

    std::snprintf(
        buf,
        sizeof(buf),
        "ENTDAA Slave BCR MaxDataSpeedLimit %u,IBIReqCapable %u,IBIPayload %u,"
        "OfflineCapable %u,VirtualTargetSupport %u,AdvancedCapabilities %u,DeviceRole %u\r\n"
        "DCR 0x%x\n"
        "PID MIPIMID 0x%x,IDTSEL 0x%x,PartID 0x%x,MIPIID 0x%x,",
        static_cast<unsigned>(desc.maxDataSpeedLimit),
        static_cast<unsigned>(desc.ibiReqCapable),
        static_cast<unsigned>(desc.ibiPayload),
        static_cast<unsigned>(desc.offlineCapable),
        static_cast<unsigned>(desc.virtualTargetSupport),
        static_cast<unsigned>(desc.advancedCapabilities),
        static_cast<unsigned>(desc.deviceRole),
        static_cast<unsigned>(desc.dcr),
        static_cast<unsigned>(desc.mipiMid),
        static_cast<unsigned>(desc.idtsel),
        static_cast<unsigned>(desc.partId),
        static_cast<unsigned>(desc.mipiId));
    desc.formattedLog = buf;
    return desc;
}

// ============================================================================
// 4. 9-Class Wizard FSM & 0x98-Byte i3c_selection_kit
// ============================================================================

const std::vector<std::string> &r84S10DcrCatalog() {
    static const std::vector<std::string> kDcrs = {
        "DCR_Reserved",
        "DCR_Temp_Sensor",
        "DCR_Accelerometer",
        "DCR_Gyroscope",
        "DCR_Magnetometer",
        "DCR_Ambient_Light_Sensor",
        "DCR_Proximity_Sensor",
        "DCR_Pressure_Sensor",
        "DCR_Humidity_Sensor",
        "DCR_Motion_Sensor_Fusion",
        "DCR_Gas_Sensor",
        "DCR_TimeofFlight_Sensor",
        "DCR_Generic_Sensor",
        "DCR_EEPROM_NVmemory",
        "DCR_Power_Management_PMIC",
        "DCR_Battery_Monitor",
        "DCR_I3C_I2C_Bridge",
        "DCR_I3C_SPI_Bridge",
        "DCR_Debug_Access_Component",
        "DCR_System_Controller",
        "DCR_Reserved_for_MIPI_use",
        "DCR_Vendor_defined_types"
    };
    return kDcrs;
}

const std::vector<std::string> &r84S10OdrCatalog() {
    static const std::vector<std::string> kOdrs = {
        "0.5Hz", "1Hz", "2Hz", "5Hz", "10Hz", "20Hz", "50Hz",
        "100Hz", "200Hz", "400Hz", "800Hz", "1600Hz", "3200Hz"
    };
    return kOdrs;
}

const std::vector<std::string> &r84S10SyncTimeUnits() {
    static const std::vector<std::string> kUnits = {"usec", "msec", "nsec", "sec"};
    return kUnits;
}

const std::vector<std::string> &r84S10HotJoinPolicies() {
    static const std::vector<std::string> kPolicies = {
        "passive_nack", "ack_and_disable_hj", "ack_and_entdaa"
    };
    return kPolicies;
}

const std::vector<std::string> &r84S10ReqMasterPolicies() {
    static const std::vector<std::string> kPolicies = {
        "passive_nack", "ack_if_bcr_set", "ack"
    };
    return kPolicies;
}

const std::vector<std::string> &r84S10IbiPolicies() {
    static const std::vector<std::string> kPolicies = {
        "ack_and_read_till_end",
        "ack_and_stop",
        "passive_nack",
        "ack_and_broadcast_disable_ibi",
        "ack_and_read_if_bcr_set",
        "ack_and_direct_disable_ibi"
    };
    return kPolicies;
}

R8I3cSelectionKit::R8I3cSelectionKit()
    : spikeFilter(0u),
      isMaster(1u),
      cleanBusInit(1u),
      staticAddrStartShl1(0u),
      staticAddrEndShl1(0u),
      policyBits(0u),
      masterBcr(0u),
      masterDcrIndex(0x13u),
      masterStaticAddr(0xfcu),
      versionByte(0u),
      maxWrLen(0x0040u),
      maxRdLen(0x0040u),
      ibiLen(0x40u),
      syncTimeUnitPlus1(2u),
      syncTimeDelay(1u),
      repPeriod(1u),
      xsyncOdrPlus1(0x0du),
      allowFlags(0u),
      featureEnables({{1u, 1u, 1u}}),
      slaveDefaultCapsQword(0x0040004080400000ULL),
      slaveDefaultStaticAddr(0x76u),
      slaveTimingWord(0x0238u),
      slaveTimingDword(0x0au),
      pidMfgId(0u),
      pidRandom(false),
      pidPartId(0u),
      pidInstanceId(0u),
      pidDescriptor(0u),
      impersonateEn(0u),
      impersonateDynAddr(0x10u) {
    slaveConfigBlock.fill(0u);
}

R8I3cSelectionKit R8I3cSelectionKit::makeMainWindowDefaults() {
    return R8I3cSelectionKit();
}

void R8I3cSelectionKit::setHotJoinPolicy(std::uint8_t p) {
    policyBits = static_cast<std::uint8_t>((policyBits & ~0x03u) | (p & 0x03u));
}

void R8I3cSelectionKit::setReqMasterPolicy(std::uint8_t p) {
    policyBits = static_cast<std::uint8_t>((policyBits & ~0x0Cu) | ((p & 0x03u) << 2u));
}

void R8I3cSelectionKit::setIbiPolicy(std::uint8_t p) {
    policyBits = static_cast<std::uint8_t>((policyBits & ~0x70u) | ((p & 0x07u) << 4u));
}

void R8I3cSelectionKit::setStaticAddrRange(std::uint8_t start7, std::uint8_t end7) {
    staticAddrStartShl1 = static_cast<std::uint8_t>((staticAddrStartShl1 & 1u) | ((start7 & 0x7Fu) << 1u));
    staticAddrEndShl1 = static_cast<std::uint8_t>((staticAddrEndShl1 & 1u) | ((end7 & 0x7Fu) << 1u));
}

void R8I3cSelectionKit::setVersion(bool editorialRevGe11, std::uint8_t minorVer) {
    const std::uint8_t edBit = editorialRevGe11 ? 0x20u : 0x00u;
    const std::uint8_t minNib = static_cast<std::uint8_t>((minorVer + 1u) & 0x0Fu);
    versionByte = static_cast<std::uint8_t>(edBit | minNib);
}

void R8I3cSelectionKit::setSlaveIntOscMhz(double mhz) {
    // D13-G-11 / F-06: guard NaN/non-finite/non-positive -> 0; round-to-nearest is
    // retained as intentional IEEE-754 precision hardening over ELF cvttsd2si truncation.
    if (!std::isfinite(mhz) || mhz <= 0.0) {
        slaveConfigBlock[0x10u] = 0u;
        return;
    }
    const double scaled = std::floor(mhz * 2.0 + 0.5);
    const double clamped = std::max(0.0, std::min(255.0, scaled));
    slaveConfigBlock[0x10u] = static_cast<std::uint8_t>(clamped);
}

void R8I3cSelectionKit::setSlaveInaccuracyPct(double pct) {
    if (!std::isfinite(pct) || pct <= 0.0) {
        slaveConfigBlock[0x11u] = 0u;
        return;
    }
    const double scaled = std::floor(pct / 0.1 + 0.5);
    const double clamped = std::max(0.0, std::min(255.0, scaled));
    slaveConfigBlock[0x11u] = static_cast<std::uint8_t>(clamped);
}

void R8I3cSelectionKit::setSlaveMaxWrLen(std::uint16_t len) {
    writeLe16(&slaveConfigBlock[0x12u], len);
}

void R8I3cSelectionKit::setSlaveMaxRdLen(std::uint16_t len) {
    writeLe16(&slaveConfigBlock[0x14u], len);
}

void R8I3cSelectionKit::setSlaveMaxTurnaroundUs(std::uint32_t us) {
    slaveConfigBlock[0x18u] = static_cast<std::uint8_t>(us & 0xFFu);
    slaveConfigBlock[0x19u] = static_cast<std::uint8_t>((us >> 8u) & 0xFFu);
    slaveConfigBlock[0x1au] = static_cast<std::uint8_t>((us >> 16u) & 0xFFu);
}

std::array<std::uint8_t, R8I3cSelectionKit::kRawStructBytes>
R8I3cSelectionKit::serializeTo0x98() const {
    std::array<std::uint8_t, kRawStructBytes> raw;
    raw.fill(0u);
    raw[0x00u] = spikeFilter;
    raw[0x01u] = isMaster;
    raw[0x02u] = cleanBusInit;
    raw[0x08u] = staticAddrStartShl1;
    raw[0x09u] = staticAddrEndShl1;
    raw[0x0au] = policyBits;
    raw[0x0bu] = masterBcr;
    raw[0x30u] = masterBcr;
    writeLe32(&raw[0x34u], masterDcrIndex);
    raw[0x38u] = masterStaticAddr;
    raw[0x39u] = versionByte;
    writeLe16(&raw[0x3au], maxWrLen);
    writeLe16(&raw[0x3cu], maxRdLen);
    raw[0x3eu] = ibiLen;
    writeLe32(&raw[0x40u], syncTimeUnitPlus1);
    raw[0x44u] = syncTimeDelay;
    writeLe16(&raw[0x46u], repPeriod);
    writeLe32(&raw[0x48u], xsyncOdrPlus1);
    raw[0x4cu] = allowFlags;
    raw[0x4du] = featureEnables[0];
    raw[0x4eu] = featureEnables[1];
    raw[0x4fu] = featureEnables[2];

    std::memcpy(&raw[0x50u], slaveConfigBlock.data(), slaveConfigBlock.size());
    writeLe64(&raw[0x6cu], slaveDefaultCapsQword);
    raw[0x74u] = slaveDefaultStaticAddr;
    writeLe16(&raw[0x7bu], slaveTimingWord);
    // ELF MainWindow::on_actionI3C_Master_Slave_triggered (0x90801a): mov dword ptr [rax + 0x80], 0xa
    writeLe32(&raw[0x80u], slaveTimingDword);

    const std::uint16_t mfgEncoded = static_cast<std::uint16_t>(
        ((pidMfgId & 0x7FFFu) << 1u) | (pidRandom ? 1u : 0u));
    writeLe16(&raw[0x8cu], mfgEncoded);
    writeLe16(&raw[0x90u], pidPartId);
    const std::uint16_t instDesc = static_cast<std::uint16_t>(
        (pidInstanceId & 0x0Fu) | ((pidDescriptor & 0x0FFFu) << 4u));
    writeLe16(&raw[0x92u], instDesc);

    // ELF i3c_select_wizard_slave_config_page::validatePage (0x5a05d2..0x5a05e7):
    // mirror [+0x90..+0x93] -> [+0x88..+0x8b] and kit[0x00] (spikeFilter) -> kit[0x8e], kit[0x6b].
    std::memcpy(&raw[0x88u], &raw[0x90u], 4u);
    raw[0x8eu] = spikeFilter;
    raw[0x6bu] = spikeFilter;

    raw[0x94u] = impersonateEn;
    raw[0x95u] = impersonateDynAddr;
    return raw;
}

R8I3cSelectionKit R8I3cSelectionKit::deserializeFrom0x98(
    const std::array<std::uint8_t, kRawStructBytes> &raw) {
    R8I3cSelectionKit k;
    k.spikeFilter = raw[0x00u];
    k.isMaster = raw[0x01u];
    k.cleanBusInit = raw[0x02u];
    k.staticAddrStartShl1 = raw[0x08u];
    k.staticAddrEndShl1 = raw[0x09u];
    k.policyBits = raw[0x0au];
    k.masterBcr = raw[0x30u] != 0u ? raw[0x30u] : raw[0x0bu];
    k.masterDcrIndex = readLe32(&raw[0x34u]);
    k.masterStaticAddr = raw[0x38u];
    k.versionByte = raw[0x39u];
    k.maxWrLen = readLe16(&raw[0x3au]);
    k.maxRdLen = readLe16(&raw[0x3cu]);
    k.ibiLen = raw[0x3eu];
    k.syncTimeUnitPlus1 = readLe32(&raw[0x40u]);
    k.syncTimeDelay = raw[0x44u];
    k.repPeriod = readLe16(&raw[0x46u]);
    k.xsyncOdrPlus1 = readLe32(&raw[0x48u]);
    k.allowFlags = raw[0x4cu];
    k.featureEnables[0] = raw[0x4du];
    k.featureEnables[1] = raw[0x4eu];
    k.featureEnables[2] = raw[0x4fu];

    std::memcpy(k.slaveConfigBlock.data(), &raw[0x50u], k.slaveConfigBlock.size());
    k.slaveDefaultCapsQword = readLe64(&raw[0x6cu]);
    k.slaveDefaultStaticAddr = raw[0x74u];
    k.slaveTimingWord = readLe16(&raw[0x7bu]);
    k.slaveTimingDword = readLe32(&raw[0x80u]);

    const std::uint16_t mfgEncoded = readLe16(&raw[0x8cu]);
    k.pidRandom = (mfgEncoded & 1u) != 0u;
    k.pidMfgId = static_cast<std::uint16_t>(mfgEncoded >> 1u);
    k.pidPartId = readLe16(&raw[0x90u]);
    const std::uint16_t instDesc = readLe16(&raw[0x92u]);
    k.pidInstanceId = static_cast<std::uint8_t>(instDesc & 0x0Fu);
    k.pidDescriptor = static_cast<std::uint16_t>((instDesc >> 4u) & 0x0FFFu);

    k.impersonateEn = raw[0x94u];
    k.impersonateDynAddr = raw[0x95u];
    return k;
}

R8I3cLaunchTarget resolveI3cSelDone(int wizardResult, const R8I3cSelectionKit &kit) {
    // Matches MainWindow::i3c_sel_done(int res) (0x9080c0):
    if (wizardResult != 1) return R8I3cLaunchTarget::None;
    return (kit.isMaster == 0u) ? R8I3cLaunchTarget::LaunchSlave
                                : R8I3cLaunchTarget::LaunchMaster;
}

R8I3cWizardSession::R8I3cWizardSession(R8I3cWizardKind kind,
                                       const R8I3cSelectionKit &initialKit)
    : kind_(kind),
      kit_(initialKit),
      currentPage_(R8I3cWizardPageId::SlaveOrMaster),
      shown_(false),
      finished_(false),
      finishCode_(0),
      launchTarget_(R8I3cLaunchTarget::None) {
    if (kind_ == R8I3cWizardKind::MasterOnly) {
        kit_.isMaster = 1u;
        currentPage_ = R8I3cWizardPageId::MasterConfig;
    } else if (kind_ == R8I3cWizardKind::SlaveOnly) {
        kit_.isMaster = 0u;
        currentPage_ = R8I3cWizardPageId::SlaveConfig;
    } else {
        currentPage_ = R8I3cWizardPageId::SlaveOrMaster;
    }
    visitedPages_.push_back(currentPage_);
}

void R8I3cWizardSession::show() {
    shown_ = true;
}

void R8I3cWizardSession::setFinishedCallback(
    std::function<void(int, const R8I3cSelectionKit &)> cb) {
    onFinished_ = cb;
}

void R8I3cWizardSession::chooseRole(bool asMaster) {
    if (kind_ == R8I3cWizardKind::Full) {
        kit_.isMaster = asMaster ? 1u : 0u;
    }
}

R8I3cWizardPageId R8I3cWizardSession::nextPageId() const {
    switch (currentPage_) {
    case R8I3cWizardPageId::SlaveOrMaster:
        return kit_.isMaster != 0u ? R8I3cWizardPageId::MasterConfig
                                   : R8I3cWizardPageId::SlaveConfig;
    case R8I3cWizardPageId::MasterConfig:
        return R8I3cWizardPageId::MasterInit;
    case R8I3cWizardPageId::MasterInit:
        return R8I3cWizardPageId::ConclusionEnd;
    case R8I3cWizardPageId::SlaveConfig:
        return R8I3cWizardPageId::SlaveImitate;
    case R8I3cWizardPageId::SlaveImitate:
        return R8I3cWizardPageId::ConclusionEnd;
    case R8I3cWizardPageId::ConclusionEnd:
    case R8I3cWizardPageId::Finished:
        return R8I3cWizardPageId::Finished;
    }
    return R8I3cWizardPageId::Finished;
}

R8I3cWizardPageId R8I3cWizardSession::advance() {
    if (finished_) return R8I3cWizardPageId::Finished;
    const R8I3cWizardPageId nxt = nextPageId();
    currentPage_ = nxt;
    if (nxt == R8I3cWizardPageId::Finished) {
        finished_ = true;
        finishCode_ = 1;
        launchTarget_ = resolveI3cSelDone(finishCode_, kit_);
        if (onFinished_) {
            onFinished_(finishCode_, kit_);
        }
        return nxt;
    }
    visitedPages_.push_back(nxt);
    return nxt;
}

void R8I3cWizardSession::cancel() {
    if (finished_) return;
    finished_ = true;
    finishCode_ = 0;
    currentPage_ = R8I3cWizardPageId::Finished;
    launchTarget_ = resolveI3cSelDone(finishCode_, kit_);
    if (onFinished_) {
        onFinished_(finishCode_, kit_);
    }
}

// ============================================================================
// 5. SpreadSheet / SpreadSheetItem / SpreadSheetDelegate Core
// ============================================================================

R8I3cRegisterGrid::R8I3cRegisterGrid(std::size_t bufferBytes,
                                     R8I3cGridViewMode viewMode,
                                     const std::string &title)
    : title_(title),
      bufferBytes_(bufferBytes == 0u ? 64u : bufferBytes),
      viewMode_(viewMode),
      rows_(0u),
      cols_(0u),
      colW_(2u) {
    // F-10 fix: cap before rounding up to multiple of 16 to prevent SIZE_MAX wraparound.
    if (bufferBytes_ > kMaxBufferBytes) {
        bufferBytes_ = kMaxBufferBytes;
    }
    if ((bufferBytes_ % 16u) != 0u) {
        bufferBytes_ = ((bufferBytes_ + 15u) / 16u) * 16u;
    }
    raw_.assign(bufferBytes_, 0u);
    reconfigureDimensions();
    unpackBufferToCells();
}

void R8I3cRegisterGrid::reconfigureDimensions() {
    rows_ = bufferBytes_ / 16u;
    switch (viewMode_) {
    case R8I3cGridViewMode::Byte:
        cols_ = 16u;
        colW_ = 2u;
        break;
    case R8I3cGridViewMode::Word:
        cols_ = 8u;
        colW_ = 4u;
        break;
    case R8I3cGridViewMode::Dword:
        cols_ = 4u;
        colW_ = 8u;
        break;
    }
    cells_.assign(rows_ * cols_, "0");
}

std::string R8I3cRegisterGrid::formatCellHex(std::uint32_t value) {
    return hexUpperNoPrefix(value);
}

void R8I3cRegisterGrid::unpackBufferToCells() {
    const std::size_t elemBytes =
        (viewMode_ == R8I3cGridViewMode::Byte)
            ? 1u
            : ((viewMode_ == R8I3cGridViewMode::Word) ? 2u : 4u);
    for (std::size_t r = 0u; r < rows_; ++r) {
        for (std::size_t c = 0u; c < cols_; ++c) {
            const std::size_t byteOff = (r * cols_ + c) * elemBytes;
            std::uint32_t val = 0u;
            if (elemBytes == 1u) {
                val = raw_[byteOff];
            } else if (elemBytes == 2u) {
                val = readLe16(&raw_[byteOff]);
            } else {
                val = readLe32(&raw_[byteOff]);
            }
            cells_[r * cols_ + c] = formatCellHex(val);
        }
    }
}

int R8I3cRegisterGrid::packCellToBuffer(std::size_t row, std::size_t col, std::uint32_t value) {
    if (row >= rows_ || col >= cols_) return -ERANGE;
    const std::size_t elemBytes =
        (viewMode_ == R8I3cGridViewMode::Byte)
            ? 1u
            : ((viewMode_ == R8I3cGridViewMode::Word) ? 2u : 4u);
    const std::size_t byteOff = (row * cols_ + col) * elemBytes;
    if (elemBytes == 1u) {
        raw_[byteOff] = static_cast<std::uint8_t>(value & 0xFFu);
    } else if (elemBytes == 2u) {
        writeLe16(&raw_[byteOff], static_cast<std::uint16_t>(value & 0xFFFFu));
    } else {
        writeLe32(&raw_[byteOff], value);
    }
    return 0;
}

std::vector<std::string> R8I3cRegisterGrid::rowHeaders() const {
    std::vector<std::string> out;
    out.reserve(rows_);
    for (std::size_t r = 0u; r < rows_; ++r) {
        out.push_back(hexUpperNoPrefix(static_cast<std::uint32_t>(r)));
    }
    return out;
}

std::vector<std::string> R8I3cRegisterGrid::colHeaders() const {
    std::vector<std::string> out;
    out.reserve(cols_);
    for (std::size_t c = 0u; c < cols_; ++c) {
        out.push_back(hexUpperNoPrefix(static_cast<std::uint32_t>(c)));
    }
    return out;
}

int R8I3cRegisterGrid::setViewMode(R8I3cGridViewMode newMode) {
    viewMode_ = newMode;
    reconfigureDimensions();
    unpackBufferToCells();
    return 0;
}

std::string R8I3cRegisterGrid::cellText(std::size_t row, std::size_t col) const {
    if (row >= rows_ || col >= cols_) return std::string();
    return cells_[row * cols_ + col];
}

int R8I3cRegisterGrid::setCellText(std::size_t row, std::size_t col, const std::string &hexText) {
    if (row >= rows_ || col >= cols_) return -ERANGE;
    std::uint32_t maxVal = 0xFFu;
    if (viewMode_ == R8I3cGridViewMode::Word) maxVal = 0xFFFFu;
    else if (viewMode_ == R8I3cGridViewMode::Dword) maxVal = 0xFFFFFFFFu;

    std::uint32_t parsed = 0u;
    const int rc = parseHexUint32Strict(hexText, parsed, maxVal);
    if (rc != 0) return rc;

    cells_[row * cols_ + col] = formatCellHex(parsed);
    return packCellToBuffer(row, col, parsed);
}

R8I3cSpreadSheetItemData R8I3cRegisterGrid::itemData(std::size_t row,
                                                     std::size_t col,
                                                     int role) const {
    R8I3cSpreadSheetItemData data;
    if (row >= rows_ || col >= cols_) return data;
    // Exact SpreadSheetItem::data(int role) jump table (0x1688664):
    switch (role) {
    case 0: // DisplayRole
    case 2: // EditRole
    case 4: // StatusTipRole
        data.valid = true;
        data.text = cells_[row * cols_ + col];
        break;
    case 7: // TextAlignmentRole
        data.valid = true;
        data.alignmentFlags = kAlignRightVCenter;
        break;
    case 9: // ForegroundRole
        data.valid = true;
        data.foregroundColorId = kQtBlueColorId;
        break;
    default:
        data.valid = false;
        break;
    }
    return data;
}

std::vector<std::string> R8I3cRegisterGrid::delegateColumnCompletions(std::size_t col) const {
    std::vector<std::string> out;
    if (col >= cols_) return out;
    // Matches SpreadSheetDelegate::createEditor (0x9d9810): skips row 0!
    for (std::size_t r = 1u; r < rows_; ++r) {
        const std::string &val = cells_[r * cols_ + col];
        if (std::find(out.begin(), out.end(), val) == out.end()) {
            out.push_back(val);
        }
    }
    return out;
}

int R8I3cRegisterGrid::loadBytes(const std::uint8_t *data, std::size_t len) {
    if (!data && len > 0u) return -EINVAL;
    if (len > bufferBytes_) return -ERANGE;
    raw_.assign(bufferBytes_, 0u);
    if (len > 0u) {
        std::memcpy(raw_.data(), data, len);
    }
    unpackBufferToCells();
    return 0;
}

std::vector<std::uint8_t> R8I3cRegisterGrid::dumpBytes() const {
    return raw_;
}

// ============================================================================
// 6. I3C_MASTER Catalogs & Protocol Engine
// ============================================================================

const std::vector<std::string> &r84S10MasterModeNames() {
    static const std::vector<std::string> kModes = {
        "I3C_CCC_NONE",
        "I3C_CCC_Reset",
        "I3C_CCC_SetAASA",
        "I3C_CCC_Broadcast",
        "I3C_CCC_Direct",
        "I3C_Reset_&_Init",
        "I3C_CCC_ENTDAA",
        "I3C_CCC_Direct_Just_Addr",
        "I3C_CCC_HDR_DDR",
        "I3C_CCC_DefiningByte_Broadcast",
        "I3C_CCC_DefiningByte_Direct",
        "I3C_Reset_num_static_slaves",
        "I3C_Broadcast_Header",
        "I3C Byte",
        "I3C Word",
        "I3C Block",
        "I2C Byte",
        "I2C Word",
        "I2C Block",
        "Role Handover"
    };
    return kModes;
}

const std::vector<R8I3cCccDescriptor> &r84S10CccCatalog() {
    // All 57 CCCs verbatim from true_i3c_master ctor (0xa06ae0..0xa07053) +
    // exact auto (wr, rd) lengths from ccc_container_activated (0x9f80a0 / 0x16894f0).
    static const std::vector<R8I3cCccDescriptor> kCccs = {
        {"ENEC_CCC 0x00",            0x00u, false, 1u, 0u},
        {"DISEC_CCC 0x01",           0x01u, false, 1u, 0u},
        {"ENTAS0_CCC 0x02",          0x02u, false, 0u, 0u},
        {"ENTAS1_CCC 0x03",          0x03u, false, 0u, 0u},
        {"ENTAS2_CCC 0x04",          0x04u, false, 0u, 0u},
        {"ENTAS3_CCC 0x05",          0x05u, false, 0u, 0u},
        {"RSTDAA_CCC 0x06",          0x06u, false, 0u, 0u},
        {"ENTDAA_CCC 0x07",          0x07u, false, 0u, 0u},
        {"DEFSLVS_CCC 0x08",         0x08u, false, 0u, 0u},
        {"SETMWL_CCC 0x09",          0x09u, false, 2u, 0u},
        {"SETMRL_CCC 0x0A",          0x0Au, false, 2u, 0u},
        {"ENTTM_CCC 0x0B",           0x0Bu, false, 1u, 0u},
        {"SETBUSCON_CCC 0x0C",       0x0Cu, false, 1u, 0u},
        {"ENDXFER_CCC 0x12",         0x12u, false, 1u, 0u},
        {"ENTHDR0_CCC 0x20",         0x20u, false, 0u, 0u},
        {"ENTHDR1_CCC 0x21",         0x21u, false, 0u, 0u},
        {"ENTHDR2_CCC 0x22",         0x22u, false, 0u, 0u},
        {"ENTHDR3_CCC 0x23",         0x23u, false, 0u, 0u},
        {"ENTHDR4_CCC 0x24",         0x24u, false, 0u, 0u},
        {"ENTHDR5_CCC 0x25",         0x25u, false, 0u, 0u},
        {"ENTHDR6_CCC 0x26",         0x26u, false, 0u, 0u},
        {"ENTHDR7_CCC 0x27",         0x27u, false, 1u, 0u},
        {"SETXTIME_CCC 0x28",        0x28u, false, 0u, 0u},
        {"SETASA_CCC 0x29",          0x29u, false, 0u, 0u},
        {"RSTACT_CCC 0x2A",          0x2Au, false, 1u, 0u},
        {"DEFGRPA_CCC 0x2B",         0x2Bu, false, 4u, 0u},
        {"RSTGRPA_CCC 0x2C",         0x2Cu, false, 0u, 0u},
        {"MLANE_CCC 0x2D",           0x2Du, false, 1u, 0u},
        {"ENEC_DIRECT_CCC 0x80",     0x80u, true,  1u, 0u},
        {"DISEC_DIRECT_CCC 0x81",    0x81u, true,  1u, 0u},
        {"ENTAS0_DIRECT_CCC 0x82",   0x82u, true,  0u, 0u},
        {"ENTAS1_DIRECT_CCC 0x83",   0x83u, true,  0u, 0u},
        {"ENTAS2_DIRECT_CCC 0x84",   0x84u, true,  0u, 0u},
        {"ENTAS3_DIRECT_CCC 0x85",   0x85u, true,  0u, 0u},
        {"RSTDAA_DIRECT_CCC 0x86",   0x86u, true,  0u, 0u},
        {"SETDASA_DIRECT_CCC 0x87",  0x87u, true,  1u, 0u},
        {"SETNEWDA_DIRECT_CCC 0x88", 0x88u, true,  1u, 0u},
        {"SETMWL_DIRECT_CCC 0x89",   0x89u, true,  1u, 0u},
        {"SETMRL_DIRECT_CCC 0x8A",   0x8Au, true,  1u, 0u},
        {"GETMWL_DIRECT_CCC 0x8B",   0x8Bu, true,  0u, 2u},
        {"GETMRL_DIRECT_CCC 0x8C",   0x8Cu, true,  0u, 3u},
        {"GETPID_DIRECT_CCC 0x8D",   0x8Du, true,  0u, 6u},
        {"GETBCR_DIRECT_CCC 0x8E",   0x8Eu, true,  0u, 1u},
        {"GETDCR_DIRECT_CCC 0x8F",   0x8Fu, true,  0u, 1u},
        {"GETSTATUS_DIRECT_CCC 0x90",0x90u, true,  0u, 2u},
        {"GETACCMST_DIRECT_CCC 0x91",0x91u, true,  0u, 1u},
        {"ENDXFER_DIRECT_CCC 0x92",  0x92u, true,  0u, 1u},
        {"SETBRGTGT_DIRECT_CCC 0x93",0x93u, true,  4u, 0u},
        {"GETMXDS_DIRECT_CCC 0x94",  0x94u, true,  0u, 2u},
        {"GETHDRCAP_DIRECT_CCC 0x95",0x95u, true,  0u, 4u},
        {"SETROUTE_DIRECT_CCC 0x96", 0x96u, true,  4u, 0u},
        {"SETXTIME_DIRECT_CCC 0x98", 0x98u, true,  1u, 0u},
        {"GETXTIME_DIRECT_CCC 0x99", 0x99u, true,  0u, 4u},
        {"RSTACT_DIRECT_CCC 0x9A",   0x9Au, true,  0u, 1u},
        {"SETGRPA_DIRECT_CCC 0x9B",  0x9Bu, true,  1u, 0u},
        {"RSTGRPA_DIRECT_CCC 0x9C",  0x9Cu, true,  0u, 0u},
        {"MLANE_DIRECT_CCC 0x9D",    0x9Du, true,  1u, 0u}
    };
    return kCccs;
}

const std::vector<R8I3cDefiningByteDescriptor> &r84S10DefBytes() {
    // All 33 Defining Bytes verbatim from true_i3c_master ctor (0xa062ac..0xa06625).
    static const std::vector<R8I3cDefiningByteDescriptor> kDefs = {
        {"XTIME_SYNC_TICK 0x7f", 0x7Fu},
        {"XTIME_DELAY_TIME 0xBf", 0xBFu},
        {"XTIME_ENTER_SYNC_MODE0 0xdf", 0xDFu},
        {"XTIME_ENTER_SYNC_MODE1 0xef", 0xEFu},
        {"XTIME_ENTER_SYNC_MODE2 0xf7", 0xF7u},
        {"XTIME_ENTER_SYNC_MODE3 0xfb", 0xFBu},
        {"XTIME_ASYNC_TRIGGER 0xfd", 0xFDu},
        {"XTIME_REPITION_PERIOD 0x3f", 0x3Fu},
        {"XTIME_TIME_UNIT 0x9f", 0x9Fu},
        {"XTIME_OUTPUT_DATA_RATE 0x8f", 0x8Fu},
        {"TGTSTAT 0x00", 0x00u},
        {"PRECR 0x91", 0x91u},
        {"TGTCAPS 0x00", 0x00u},
        {"TESTPAT 0x5A", 0x5Au},
        {"CRCAPS 0x91", 0x91u},
        {"VTCAPS 0x93", 0x93u},
        {"DBGCAPS 0xD7", 0xD7u},
        {"WRRDTURN 0", 0x00u},
        {"CRHDLY 0x91", 0x91u},
        {"HDR_TSL_subcmd 0x7f", 0x7Fu},
        {"HDR_TSP_subcmd 0x55", 0x55u},
        {"HDR_DDR_SET_GET_Data_Transfer_Early_Term_Param 0xf7", 0xF7u},
        {"HDR_DDR_Confirm_Setup_Initiate_Data_Transfer 0xAA", 0xAAu},
        {"Monitoring_Device_Early_Termination_Capability 0xFC", 0xFCu},
        {"No_Reset_on_Target_Reset_Pattern 0x00", 0x00u},
        {"Reset_the_I3C_Peripheral_Only_Default 0x01", 0x01u},
        {"Reset_the_Whole_Target 0x02", 0x02u},
        {"Debug_Network_Adaptor_Reset 0x03", 0x03u},
        {"Virtual_Target_Detect 0x04", 0x04u},
        {"Return_Time_to_Reset_Peripheral 0x81", 0x81u},
        {"Return_Time_to_Reset_Whole_Target 0x82", 0x82u},
        {"Return_Time_for_Debug_Network_Adaptor_Reset 0x83", 0x83u},
        {"Return_Virtual_Target_Indication 0x84", 0x84u}
    };
    return kDefs;
}

const std::vector<std::string> &r84S10BusInitStepNames() {
    // Exact 34 calls verified from true_i3c_master_i3c_ccctype_bus_init::init_clicked (0x59d940).
    static const std::vector<std::string> kSteps = {
        "reset_num_static_slavenum",
        "ccc_reset",
        "static_address_update",
        "businit0",
        "businit1",
        "businit2",
        "get_bcrs",
        "get_dcrs",
        "update_status",
        "define_slaves",
        "set_max_wl",
        "set_max_rl",
        "ENEC",
        "DISEC",
        "get_pid",
        "get_status",
        "GETMXDS",
        "get_capability",
        "get_capability_tgtcaps",
        "get_status_PRECR",
        "get_capability_crcaps",
        "get_enxfer_HDR_TSL",
        "get_enxfer_HDR_TSP",
        "get_enxfer_early_term",
        "get_enxfer_monitoring_cap",
        "GETXTIME_pre_sync",
        "set_time_unit",
        "set_time_delay",
        "set_repitition_period",
        "set_xtime_data_rate",
        "enter_sync_mode",
        "synch_tick",
        "GETXTIME_post_sync",
        "set_buscon"
    };
    return kSteps;
}

R8I3cMasterController::R8I3cMasterController(R8I3cUartSession &session,
                                             const R8I3cSelectionKit &kit,
                                             R84S10Mode mode)
    : session_(session),
      kit_(kit),
      mode_(mode),
      maxAckWaitUs_(kDefaultMaxAckWaitUs),
      ackPollDelayUs_(kDefaultAckPollDelayUs),
      poller_(mode),
      rxQueue_(R8I3cFrameQueue::kDefaultCapacity),
      wrGrid_(64u, R8I3cGridViewMode::Byte, "Wr Payload"),
      rdGrid_(64u, R8I3cGridViewMode::Byte, "Rd Payload"),
      hjAllowed_((kit.allowFlags & 0x08u) != 0u),
      reqMasterAllowed_((kit.allowFlags & 0x02u) != 0u),
      ibiAllowed_((kit.allowFlags & 0x01u) != 0u),
      monitorTickCount_(0u),
      hjRoleIbiUpdateCount_(0u) {
    busChar_.maxWrLen = kit_.maxWrLen;
    busChar_.maxRdLen = kit_.maxRdLen;
    busChar_.staticAddrStart = kit_.staticAddrStart7();
    busChar_.staticAddrEnd = kit_.staticAddrEnd7();
    busChar_.hjPolicy = kit_.hotJoinPolicy();
    busChar_.reqMasterPolicy = kit_.reqMasterPolicy();
    busChar_.ibiPolicy = kit_.ibiPolicy();
    busChar_.bcr = kit_.masterBcr;
    busChar_.dcr = kit_.masterDcrIndex;
}

void R8I3cMasterController::setAckWaitBudget(std::uint64_t maxWaitUs, std::uint32_t pollDelayUs) {
    maxAckWaitUs_ = maxWaitUs;
    ackPollDelayUs_ = pollDelayUs == 0u ? 1u : pollDelayUs;
}

void R8I3cMasterController::setEventFlags(bool hjAllowed, bool reqMasterAllowed, bool ibiAllowed) {
    hjAllowed_ = hjAllowed;
    reqMasterAllowed_ = reqMasterAllowed;
    ibiAllowed_ = ibiAllowed;
}

void R8I3cMasterController::setDynamicSlaveAddresses(const std::vector<std::uint8_t> &addrs) {
    status_.dynamicAddresses = addrs;
    status_.dynamicSlaveCount = static_cast<std::uint8_t>(std::min<std::size_t>(addrs.size(), 16u));
}

void R8I3cMasterController::setSlaveDescriptors(const std::vector<std::uint8_t> &bcrs,
                                                const std::vector<std::uint8_t> &dcrs) {
    slaveBcrs_ = bcrs;
    slaveDcrs_ = dcrs;
}

std::uint8_t R8I3cMasterController::encodeOddParityAddr7(std::uint8_t addr7) {
    const std::uint8_t a7 = static_cast<std::uint8_t>(addr7 & 0x7Fu);
    unsigned ones = 0u;
    for (unsigned b = 0u; b < 7u; ++b) {
        ones += ((a7 >> b) & 1u);
    }
    const std::uint8_t parity = static_cast<std::uint8_t>((ones & 1u) ^ 1u);
    return static_cast<std::uint8_t>((a7 << 1u) | parity);
}

int R8I3cMasterController::sendSimpleOpcode(std::uint8_t opcode) {
    R8I3cHostFrameFields f;
    f.opcode = opcode;
    const int rc = session_.sendFrame(encodeArbiFrame(f));
    return rc < 0 ? rc : 0;
}

int R8I3cMasterController::waitForAckOpcode(std::uint8_t expectedOpcode, R8I3cFrame64 &ackFrameOut) {
    // S10-B3 fix: finite R8Clock-bounded ACK wait (returns -ETIMEDOUT / -ENODEV / -ECANCELED).
    R8Clock &clk = session_.transport().clock();
    const std::uint64_t startUs = clk.nowUs();
    for (;;) {
        if (!session_.isConnected()) return -ENODEV;
        R8I3cFrame64 frame;
        const int pollRc = poller_.reassembler().pollOnce(session_, frame);
        if (pollRc < 0) return pollRc;
        if (pollRc > 0) {
            const R8I3cRxFrameKind kind = classifyRxFrame(frame);
            if (kind == R8I3cRxFrameKind::ArbBinary && frame[4] == expectedOpcode) {
                ackFrameOut = frame;
                return 0;
            }
            // Preserve async events / "mes" packets arriving during ACK wait.
            rxQueue_.push(frame);
            continue;
        }
        const std::uint64_t nowUs = clk.nowUs();
        const std::uint64_t elapsedUs = (nowUs >= startUs) ? (nowUs - startUs) : maxAckWaitUs_;
        if (elapsedUs >= maxAckWaitUs_) {
            return -ETIMEDOUT;
        }
        const int drc = clk.delayUs(ackPollDelayUs_);
        if (drc != 0) return drc;
    }
}

int R8I3cMasterController::configureComport() {
    return sendSimpleOpcode(kOpConfigureMaster);
}

int R8I3cMasterController::initialize() {
    return updateBus();
}

int R8I3cMasterController::updateBus() {
    // Matches I3C_MASTER::update_bus (0x3b3870) & initialize (0x3b3b0a) (D13-G-02):
    // opcode 0x1f, wr_len 0x0c (12 bytes):
    //   [2]=maxWrLen, [3]=maxRdLen, [4]=staticAddrStart<<1, [5]=staticAddrEnd<<1,
    //   [6]=policyBits, [7]=bcr, [8]=dcr, [9]=0x00.
    R8I3cHostFrameFields f;
    f.opcode = kOpUpdateBus;
    f.wrLen = 12u;
    f.payload.assign(12u, 0u);
    f.payload[2] = static_cast<std::uint8_t>(busChar_.maxWrLen & 0xFFu);
    f.payload[3] = static_cast<std::uint8_t>(busChar_.maxRdLen & 0xFFu);
    f.payload[4] = static_cast<std::uint8_t>((busChar_.staticAddrStart & 0x7Fu) << 1u);
    f.payload[5] = static_cast<std::uint8_t>((busChar_.staticAddrEnd & 0x7Fu) << 1u);
    const std::uint8_t policyPacked = static_cast<std::uint8_t>(
        (busChar_.hjPolicy & 0x03u) |
        ((busChar_.reqMasterPolicy & 0x03u) << 2u) |
        ((busChar_.ibiPolicy & 0x07u) << 4u));
    f.payload[6] = policyPacked;
    f.payload[7] = busChar_.bcr;
    f.payload[8] = static_cast<std::uint8_t>(busChar_.dcr & 0xFFu);
    // Unicorn-verified ELF I3C_MASTER::update_bus (0x3b3870): mov byte ptr [rdi + 9], 0
    f.payload[9] = 0x00u;
    const int rc = session_.sendFrame(encodeArbiFrame(f));
    return rc < 0 ? rc : 0;
}

int R8I3cMasterController::getBusChar(R8I3cMasterBusCharacteristics *out) {
    const int sendRc = sendSimpleOpcode(kOpGetBusChar);
    if (sendRc != 0) return sendRc;
    R8I3cFrame64 rx;
    const int waitRc = waitForAckOpcode(kOpGetBusChar, rx);
    if (waitRc != 0) return waitRc;

    // Exact bitfield unpack from I3C_MASTER::get_bus_char (0x3b1720) & update_ctl012 (0x3b3e00) (D13-G-02):
    // rx[13]=maxWrLen, rx[14]=maxRdLen, rx[15]=staticAddrStart<<1, rx[16]=staticAddrEnd<<1,
    // rx[17]=policyBits, rx[18]=bcr, rx[19]=dcr.
    busChar_.maxWrLen = rx[13];
    busChar_.maxRdLen = rx[14];
    busChar_.staticAddrStart = static_cast<std::uint8_t>(rx[15] >> 1u);
    busChar_.staticAddrEnd = static_cast<std::uint8_t>(rx[16] >> 1u);
    busChar_.hjPolicy = static_cast<std::uint8_t>(rx[17] & 0x03u);
    busChar_.reqMasterPolicy = static_cast<std::uint8_t>((rx[17] >> 2u) & 0x03u);
    busChar_.ibiPolicy = static_cast<std::uint8_t>((rx[17] >> 4u) & 0x07u);
    busChar_.bcr = rx[18];
    busChar_.dcr = rx[19];
    if (out) *out = busChar_;
    return 0;
}

int R8I3cMasterController::updateStatus(R8I3cMasterStatus *out) {
    const int sendRc = sendSimpleOpcode(kOpUpdateStatus);
    if (sendRc != 0) return sendRc;
    R8I3cFrame64 rx;
    const int waitRc = waitForAckOpcode(kOpUpdateStatus, rx);
    if (waitRc != 0) return waitRc;

    // Exact unpack from I3C_MASTER::update_status (0x3b1840) & i3c_bus_characteristics::refresh (D13-G-01):
    // rx[11]: bit0=ack (+0x3e4), bit1=slaveStopPrematurely (+0x3e7),
    //         bit2=parError (+0x3e6), bit3=crcError (+0x3e5).
    // rx[12..13]: readBytes (+0x3e8), rx[15]: interruptBytes (+0x3ea).
    const std::uint8_t b0 = rx[11];
    status_.ack = (b0 & 0x01u) != 0u;
    status_.slaveStopPrematurely = ((b0 >> 1u) & 0x01u) != 0u;
    status_.parError = ((b0 >> 2u) & 0x01u) != 0u;
    status_.crcError = ((b0 >> 3u) & 0x01u) != 0u;
    status_.readBytes = readLe16(&rx[12]);
    status_.interruptBytes = rx[15];
    status_.staticSlaveCount = static_cast<std::uint8_t>(std::min<std::uint8_t>(rx[16], 16u));
    status_.dynamicSlaveCount = static_cast<std::uint8_t>(std::min<std::uint8_t>(rx[17], 16u));
    status_.dynamicAddresses.clear();
    for (std::uint8_t i = 0u; i < status_.dynamicSlaveCount; ++i) {
        status_.dynamicAddresses.push_back(static_cast<std::uint8_t>(0x10u + 2u * i));
    }
    if (out) *out = status_;
    return 0;
}

int R8I3cMasterController::getAccmst(std::uint8_t addr8,
                                     bool &acceptedOut,
                                     std::uint8_t *rawRespOut) {
    // Matches I3C_MASTER::get_accmst (0x3b23f0) (D13-G-05):
    // Direct CCC 0x91 (GETACCMST, rdLen=1) + MIPI I3C 7-bit odd-parity validation on rx[11].
    acceptedOut = false;
    if (rawRespOut) *rawRespOut = 0u;
    const std::uint8_t addr7 = static_cast<std::uint8_t>((addr8 >> 1u) & 0x7Fu);
    const int sendRc = sendDirectCcc(addr7, 0x91u, 1u);
    if (sendRc != 0) return sendRc;
    R8I3cFrame64 rx;
    const int waitRc = waitForAckOpcode(kOpDirectCccRead, rx);
    if (waitRc != 0) return waitRc;
    const std::uint8_t resp = rx[11];
    if (rawRespOut) *rawRespOut = resp;
    acceptedOut = (resp == encodeOddParityAddr7(addr7));
    return 0;
}

int R8I3cMasterController::resetNumStaticSlaves() {
    const int sendRc = sendSimpleOpcode(kOpResetStaticCount);
    if (sendRc != 0) return sendRc;
    status_.staticSlaveCount = 0u;
    return updateStatus();
}

int R8I3cMasterController::busInit0() {
    return sendSimpleOpcode(kOpRstdaa);
}

int R8I3cMasterController::cccReset() {
    const int rc = busInit0();
    if (rc != 0) return rc;
    return updateStatus();
}

int R8I3cMasterController::setAasa() {
    // Matches I3C_MASTER::SETASA (0x3b2900): mode 3, addr 0x7e, ccc 0x29 -> opcode 0x08.
    return sendBroadcastCcc(0x29u);
}

int R8I3cMasterController::busInit1(std::vector<std::uint8_t> *foundOut) {
    const int sendRc = sendSimpleOpcode(kOpStaticScan);
    if (sendRc != 0) return sendRc;
    R8I3cFrame64 rx;
    const int waitRc = waitForAckOpcode(kOpStaticScan, rx);
    if (waitRc != 0) return waitRc;

    const std::size_t count = std::min<std::size_t>(rx[5], 16u);
    status_.dynamicSlaveCount = 0u;
    status_.staticSlaveCount = static_cast<std::uint8_t>(count);
    staticAddrs_.assign(rx.begin() + 11, rx.begin() + 11 + static_cast<std::ptrdiff_t>(count));
    if (foundOut) *foundOut = staticAddrs_;
    return 0;
}

int R8I3cMasterController::busInit2(std::uint8_t *dynCountOut) {
    const int sendRc = sendSimpleOpcode(kOpEntdaa);
    if (sendRc != 0) return sendRc;
    R8I3cFrame64 rx;
    const int waitRc = waitForAckOpcode(kOpEntdaa, rx);
    if (waitRc != 0) return waitRc;

    status_.dynamicSlaveCount = static_cast<std::uint8_t>(std::min<std::uint8_t>(rx[6], 16u));
    if (dynCountOut) *dynCountOut = status_.dynamicSlaveCount;
    return updateStatus();
}

int R8I3cMasterController::staticAddressUpdate(std::vector<std::uint8_t> *foundOut) {
    const int sendRc = sendSimpleOpcode(kOpStaticScan);
    if (sendRc != 0) return sendRc;
    R8I3cFrame64 rx;
    const int waitRc = waitForAckOpcode(kOpStaticScan, rx);
    if (waitRc != 0) return waitRc;

    const std::size_t count = std::min<std::size_t>(rx[5], 16u);
    staticAddrs_.assign(rx.begin() + 11, rx.begin() + 11 + static_cast<std::ptrdiff_t>(count));
    if (foundOut) *foundOut = staticAddrs_;
    return 0;
}

int R8I3cMasterController::i3cScan(std::vector<std::uint8_t> &foundOut) {
    foundOut.clear();
    const int sendRc = sendSimpleOpcode(kOpI3cScan);
    if (sendRc != 0) return sendRc;
    R8I3cFrame64 rx;
    const int waitRc = waitForAckOpcode(kOpI3cScan, rx);
    if (waitRc != 0) return waitRc;

    const std::size_t count = std::min<std::size_t>(rx[5], 53u);
    foundOut.assign(rx.begin() + 11, rx.begin() + 11 + static_cast<std::ptrdiff_t>(count));
    return 0;
}

int R8I3cMasterController::forceMode(bool enable) {
    // Matches I3C_MASTER::force_mode (0x3b3e30): opcode = 0x32 - enable.
    return sendSimpleOpcode(enable ? kOpForceEnable : kOpForceDisable);
}

int R8I3cMasterController::updateHjRoleIbi() {
    // Matches I3C_MASTER::update_hj_role_ibi (0x3b2640):
    if (status_.dynamicAddresses.empty()) return 0;

    // 1. HotJoin enable (0x13) or disable (0x14).
    int rc = sendSimpleOpcode(hjAllowed_ ? kOpHotJoinEnable : kOpHotJoinDisable);
    if (rc != 0) return rc;

    // 2. Per-slave IBI enable (0x11) or disable (0x12).
    const std::uint8_t ibiOp = ibiAllowed_ ? kOpIbiEnable : kOpIbiDisable;
    for (std::size_t i = 0u; i < status_.dynamicAddresses.size(); ++i) {
        R8I3cHostFrameFields f;
        f.opcode = ibiOp;
        f.addrOrOffset = status_.dynamicAddresses[i];
        rc = session_.sendFrame(encodeArbiFrame(f));
        if (rc < 0) return rc;
    }

    // 3. Per-slave Mastership Request enable (0x15) or disable (0x16).
    const std::uint8_t mrOp = reqMasterAllowed_ ? kOpReqMasterEnable : kOpReqMasterDisable;
    for (std::size_t i = 0u; i < status_.dynamicAddresses.size(); ++i) {
        R8I3cHostFrameFields f;
        f.opcode = mrOp;
        f.addrOrOffset = status_.dynamicAddresses[i];
        rc = session_.sendFrame(encodeArbiFrame(f));
        if (rc < 0) return rc;
    }
    ++hjRoleIbiUpdateCount_;
    return 0;
}

R8I3cTransactionResult R8I3cMasterController::startTransaction(const R8I3cTransactionRequest &req) {
    R8I3cTransactionResult res;
    const std::uint8_t clampedWr = static_cast<std::uint8_t>(std::min<std::uint8_t>(req.wrLen, 32u));
    const std::uint8_t addrByte = static_cast<std::uint8_t>(req.addr7 << 1u);

    if (req.startTxMode == 8u) {
        // S10-B4: original ELF jumped directly to epilogue (no-op)!
        if (mode_ == R84S10Mode::FaithfulElfReplay) {
            res.legacyHdrDdrNoOpWitnessed = true;
            res.frameSent = false;
            return res;
        }
        R8I3cHostFrameFields f;
        f.opcode = (req.rdLen >= 1u) ? kOpHdrDdrRead : kOpHdrDdrWrite;
        f.wrLen = clampedWr;
        f.rdLen = req.rdLen;
        f.addrOrOffset = addrByte;
        if (!req.wrPayload.empty()) {
            f.ccc = req.wrPayload[0];
            const std::size_t copyLen = std::min<std::size_t>(clampedWr, req.wrPayload.size());
            f.payload.assign(req.wrPayload.begin(),
                             req.wrPayload.begin() + static_cast<std::ptrdiff_t>(copyLen));
        }
        res.txFrame = encodeArbiFrame(f);
        res.sentOpcode = f.opcode;
        const int rc = session_.sendFrame(res.txFrame);
        res.error = rc < 0 ? rc : 0;
        res.frameSent = (res.error == 0);
        return res;
    }

    if (req.startTxMode == 1u || req.startTxMode == 4u) {
        res.error = cccReset();
        res.sentOpcode = kOpRstdaa;
        res.frameSent = (res.error == 0);
        return res;
    }
    if (req.startTxMode == 2u) {
        R8I3cHostFrameFields f;
        f.opcode = kOpSetAasa;
        f.addrOrOffset = addrByte;
        res.txFrame = encodeArbiFrame(f);
        res.sentOpcode = f.opcode;
        const int rc = session_.sendFrame(res.txFrame);
        res.error = rc < 0 ? rc : 0;
        res.frameSent = (res.error == 0);
        return res;
    }
    if (req.startTxMode == 5u) {
        res.error = busInit1();
        res.sentOpcode = kOpStaticScan;
        res.frameSent = (res.error == 0);
        return res;
    }
    if (req.startTxMode == 6u) {
        res.error = busInit2();
        res.sentOpcode = kOpEntdaa;
        res.frameSent = (res.error == 0);
        return res;
    }
    if (req.startTxMode == 10u) {
        R8I3cHostFrameFields f;
        f.opcode = kOpResetStaticCount;
        f.addrOrOffset = addrByte;
        res.txFrame = encodeArbiFrame(f);
        res.sentOpcode = f.opcode;
        const int rc = session_.sendFrame(res.txFrame);
        res.error = rc < 0 ? rc : 0;
        res.frameSent = (res.error == 0);
        return res;
    }

    R8I3cHostFrameFields f;
    f.addrOrOffset = addrByte;
    f.rdLen = req.rdLen;

    if (req.startTxMode == 9u) {
        // Defining Byte CCC (opcode 0x01 Rd / 0x02 Wr).
        f.opcode = (req.rdLen >= 1u) ? kOpDefByteRead : kOpDefByteWrite;
        f.hasDefByte = 1u;
        f.ccc = req.wrPayload.size() >= 1u ? req.wrPayload[0] : 0u;
        f.defByte = req.wrPayload.size() >= 2u ? req.wrPayload[1] : 0u;
        f.wrLen = (clampedWr >= 2u) ? static_cast<std::uint8_t>(clampedWr - 2u) : 0u;
        if (clampedWr > 2u && req.wrPayload.size() > 2u) {
            const std::size_t extra = std::min<std::size_t>(
                static_cast<std::size_t>(clampedWr - 2u), req.wrPayload.size() - 2u);
            f.payload.assign(req.wrPayload.begin() + 2,
                             req.wrPayload.begin() + 2 + static_cast<std::ptrdiff_t>(extra));
        }
    } else if (req.startTxMode == 3u) {
        // Direct or Broadcast CCC (opcode 0x03 Direct Rd, 0x08 Broadcast Wr, 0x04 Direct Wr).
        f.ccc = req.wrPayload.size() >= 1u ? req.wrPayload[0] : 0u;
        f.wrLen = (clampedWr >= 1u) ? static_cast<std::uint8_t>(clampedWr - 1u) : 0u;
        if (clampedWr > 1u && req.wrPayload.size() > 1u) {
            const std::size_t extra = std::min<std::size_t>(
                static_cast<std::size_t>(clampedWr - 1u), req.wrPayload.size() - 1u);
            f.payload.assign(req.wrPayload.begin() + 1,
                             req.wrPayload.begin() + 1 + static_cast<std::ptrdiff_t>(extra));
        }
        if (req.rdLen != 0u) f.opcode = kOpDirectCccRead;
        else if (req.addr7 == 0x7Eu) f.opcode = kOpBroadcastCccWrite;
        else f.opcode = kOpDirectCccWrite;
    } else if (req.startTxMode == 7u) {
        // Direct CCC addr-only (0x03 if rdLen >= 1 else 0x04).
        f.ccc = req.wrPayload.size() >= 1u ? req.wrPayload[0] : 0u;
        f.wrLen = 0u;
        f.opcode = (req.rdLen >= 1u) ? kOpDirectCccRead : kOpDirectCccWrite;
    } else if (req.startTxMode == 11u) {
        // SDR / Repeated-start: I3C 0x09/0x0a, I2C 0x0d/0x0e.
        f.wrLen = clampedWr;
        const std::size_t copyLen = std::min<std::size_t>(clampedWr, req.wrPayload.size());
        if (copyLen > 0u) {
            f.payload.assign(req.wrPayload.begin(),
                             req.wrPayload.begin() + static_cast<std::ptrdiff_t>(copyLen));
        }
        if (req.isI2c) {
            f.opcode = (req.rdLen >= 1u) ? kOpI2cRepStartRead : kOpI2cRepStartWrite;
        } else {
            f.opcode = (req.rdLen >= 1u) ? kOpI3cSdrRead : kOpI3cSdrWrite;
        }
    } else if (req.startTxMode == 0u) {
        // Private / Standard: I3C 0x0b/0x0c, I2C 0x0f/0x10.
        f.wrLen = clampedWr;
        const std::size_t copyLen = std::min<std::size_t>(clampedWr, req.wrPayload.size());
        if (copyLen > 0u) {
            f.payload.assign(req.wrPayload.begin(),
                             req.wrPayload.begin() + static_cast<std::ptrdiff_t>(copyLen));
        }
        if (req.isI2c) {
            f.opcode = (req.rdLen >= 1u) ? kOpI2cRead : kOpI2cWrite;
        } else {
            f.opcode = (req.rdLen >= 1u) ? kOpI3cPrivateRead : kOpI3cPrivateWrite;
        }
    } else {
        res.error = -EINVAL;
        return res;
    }

    res.txFrame = encodeArbiFrame(f);
    res.sentOpcode = f.opcode;
    const int rc = session_.sendFrame(res.txFrame);
    res.error = rc < 0 ? rc : 0;
    res.frameSent = (res.error == 0);
    return res;
}

R8I3cTransactionResult R8I3cMasterController::hdrDdrWrite(
    std::uint8_t addr8,
    std::uint8_t cmd,
    const std::vector<std::uint16_t> &words) {
    // Matches I3C_MASTER::hdr_ddr_write (0x3b3750): big-endian 16-bit word packing.
    if (words.size() > 15u) {
        R8I3cTransactionResult errRes;
        errRes.error = -ERANGE;
        return errRes;
    }
    R8I3cTransactionRequest req;
    req.startTxMode = 8u;
    req.isI2c = false;
    req.addr7 = static_cast<std::uint8_t>(addr8 >> 1u);
    req.wrLen = static_cast<std::uint8_t>(words.size() * 2u + 1u);
    req.rdLen = 0u;
    req.wrPayload.reserve(req.wrLen);
    req.wrPayload.push_back(cmd);
    for (std::size_t i = 0u; i < words.size(); ++i) {
        req.wrPayload.push_back(static_cast<std::uint8_t>((words[i] >> 8u) & 0xFFu));
        req.wrPayload.push_back(static_cast<std::uint8_t>(words[i] & 0xFFu));
    }
    return startTransaction(req);
}

R8I3cTransactionResult R8I3cMasterController::hdrDdrRead(
    std::uint8_t addr8,
    std::uint8_t cmd,
    std::size_t wordCount,
    std::vector<std::uint16_t> &wordsOut) {
    wordsOut.clear();
    if (wordCount > 16u) {
        R8I3cTransactionResult errRes;
        errRes.error = -ERANGE;
        return errRes;
    }
    R8I3cTransactionRequest req;
    req.startTxMode = 8u;
    req.isI2c = false;
    req.addr7 = static_cast<std::uint8_t>(addr8 >> 1u);
    req.wrLen = 1u;
    req.rdLen = static_cast<std::uint8_t>(wordCount * 2u);
    req.wrPayload.push_back(static_cast<std::uint8_t>(cmd | 0x80u));

    R8I3cTransactionResult res = startTransaction(req);
    if (res.error != 0) return res;

    if (mode_ == R84S10Mode::FaithfulElfReplay) {
        // S10-B4 witness: start_transaction(8) was a no-op AND hdr_ddr_read read
        // rx[11 + 1 + 2*i] (off-by-1) if a response frame existed in the queue.
        res.legacyHdrDdrOffByOneWitnessed = true;
        R8I3cFrame64 rx;
        if (rxQueue_.pop(rx)) {
            for (std::size_t i = 0u; i < wordCount; ++i) {
                const std::size_t off = 11u + 1u + 2u * i;
                if (off + 1u < rx.size()) {
                    const std::uint16_t w = static_cast<std::uint16_t>(
                        (static_cast<std::uint16_t>(rx[off]) << 8u) |
                        static_cast<std::uint16_t>(rx[off + 1u]));
                    wordsOut.push_back(w);
                }
            }
        }
        return res;
    }

    R8I3cFrame64 rx;
    const int waitRc = waitForAckOpcode(kOpHdrDdrRead, rx);
    if (waitRc != 0) {
        res.error = waitRc;
        return res;
    }
    // S10-B4 fix: aligned 0-based big-endian word unpack starting at rx[11].
    wordsOut.reserve(wordCount);
    for (std::size_t i = 0u; i < wordCount; ++i) {
        const std::size_t off = 11u + 2u * i;
        const std::uint16_t w = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(rx[off]) << 8u) |
            static_cast<std::uint16_t>(rx[off + 1u]));
        wordsOut.push_back(w);
    }
    return res;
}

int R8I3cMasterController::i2cSmbWriteByte(std::uint8_t addr8, std::uint8_t cmd, std::uint8_t val) {
    R8I3cTransactionRequest req;
    req.startTxMode = 0u;
    req.isI2c = true;
    req.addr7 = static_cast<std::uint8_t>(addr8 >> 1u);
    req.wrLen = 2u;
    req.rdLen = 0u;
    req.wrPayload = {cmd, val};
    return startTransaction(req).error;
}

int R8I3cMasterController::i2cSmbReadByte(std::uint8_t addr8, std::uint8_t cmd, std::uint8_t &out) {
    out = 0u;
    R8I3cTransactionRequest req;
    req.startTxMode = 0u;
    req.isI2c = true;
    req.addr7 = static_cast<std::uint8_t>(addr8 >> 1u);
    req.wrLen = 1u;
    req.rdLen = 1u;
    req.wrPayload = {cmd};
    const int rc = startTransaction(req).error;
    if (rc != 0) return rc;
    R8I3cFrame64 rx;
    const int wrc = waitForAckOpcode(kOpI2cRead, rx);
    if (wrc != 0) return wrc;
    out = rx[11];
    return 0;
}

int R8I3cMasterController::i2cSmbWriteWord(std::uint8_t addr8, std::uint8_t cmd, std::uint16_t val) {
    R8I3cTransactionRequest req;
    req.startTxMode = 0u;
    req.isI2c = true;
    req.addr7 = static_cast<std::uint8_t>(addr8 >> 1u);
    req.wrLen = 3u;
    req.rdLen = 0u;
    req.wrPayload = {cmd,
                     static_cast<std::uint8_t>(val & 0xFFu),
                     static_cast<std::uint8_t>((val >> 8u) & 0xFFu)};
    return startTransaction(req).error;
}

int R8I3cMasterController::i2cSmbReadWord(std::uint8_t addr8, std::uint8_t cmd, std::uint16_t &out) {
    out = 0u;
    R8I3cTransactionRequest req;
    req.startTxMode = 0u;
    req.isI2c = true;
    req.addr7 = static_cast<std::uint8_t>(addr8 >> 1u);
    req.wrLen = 1u;
    req.rdLen = 2u;
    req.wrPayload = {cmd};
    const int rc = startTransaction(req).error;
    if (rc != 0) return rc;
    R8I3cFrame64 rx;
    const int wrc = waitForAckOpcode(kOpI2cRead, rx);
    if (wrc != 0) return wrc;
    out = readLe16(&rx[11]);
    return 0;
}

int R8I3cMasterController::i2cSmbWriteBlock(std::uint8_t addr8,
                                            std::uint8_t cmd,
                                            const std::vector<std::uint8_t> &data) {
    // Matches I3C_MASTER::SMB_WR_BLOCK (0x3b32f0) (D13-G-03):
    // payload = {cmd, byteCount, data...}, wrLen = len + 2 (max 30 data bytes).
    if (data.size() > 30u) return -ERANGE;
    R8I3cTransactionRequest req;
    req.startTxMode = 0u;
    req.isI2c = true;
    req.addr7 = static_cast<std::uint8_t>(addr8 >> 1u);
    req.wrLen = static_cast<std::uint8_t>(data.size() + 2u);
    req.rdLen = 0u;
    req.wrPayload.reserve(req.wrLen);
    req.wrPayload.push_back(cmd);
    req.wrPayload.push_back(static_cast<std::uint8_t>(data.size()));
    req.wrPayload.insert(req.wrPayload.end(), data.begin(), data.end());
    return startTransaction(req).error;
}

int R8I3cMasterController::i2cSmbReadBlock(std::uint8_t addr8,
                                           std::uint8_t cmd,
                                           std::size_t len,
                                           std::vector<std::uint8_t> &out) {
    // Matches I3C_MASTER::SMB_RD_BLOCK (0x3b4810) (D13-G-03):
    // rdLen = len + 1 (max 31 data bytes); strips leading SMBus byte-count rx[11].
    out.clear();
    if (len > 31u) return -ERANGE;
    R8I3cTransactionRequest req;
    req.startTxMode = 0u;
    req.isI2c = true;
    req.addr7 = static_cast<std::uint8_t>(addr8 >> 1u);
    req.wrLen = 1u;
    req.rdLen = static_cast<std::uint8_t>(len + 1u);
    req.wrPayload = {cmd};
    const int rc = startTransaction(req).error;
    if (rc != 0) return rc;
    R8I3cFrame64 rx;
    const int wrc = waitForAckOpcode(kOpI2cRead, rx);
    if (wrc != 0) return wrc;
    const std::size_t avail = std::min<std::size_t>(
        std::min<std::size_t>(rx[11], len), 52u);
    out.assign(rx.begin() + 12, rx.begin() + 12 + static_cast<std::ptrdiff_t>(avail));
    return 0;
}

int R8I3cMasterController::i3cSmbWriteByte(std::uint8_t addr8, std::uint8_t cmd, std::uint8_t val) {
    R8I3cTransactionRequest req;
    req.startTxMode = 11u;
    req.isI2c = false;
    req.addr7 = static_cast<std::uint8_t>(addr8 >> 1u);
    req.wrLen = 2u;
    req.rdLen = 0u;
    req.wrPayload = {cmd, val};
    return startTransaction(req).error;
}

int R8I3cMasterController::i3cSmbReadByte(std::uint8_t addr8, std::uint8_t cmd, std::uint8_t &out) {
    out = 0u;
    R8I3cTransactionRequest req;
    req.startTxMode = 11u;
    req.isI2c = false;
    req.addr7 = static_cast<std::uint8_t>(addr8 >> 1u);
    req.wrLen = 1u;
    req.rdLen = 1u;
    req.wrPayload = {cmd};
    const int rc = startTransaction(req).error;
    if (rc != 0) return rc;
    R8I3cFrame64 rx;
    const int wrc = waitForAckOpcode(kOpI3cSdrRead, rx);
    if (wrc != 0) return wrc;
    out = rx[11];
    return 0;
}

int R8I3cMasterController::i3cSmbWriteWord(std::uint8_t addr8, std::uint8_t cmd, std::uint16_t val) {
    R8I3cTransactionRequest req;
    req.startTxMode = 11u;
    req.isI2c = false;
    req.addr7 = static_cast<std::uint8_t>(addr8 >> 1u);
    req.wrLen = 3u;
    req.rdLen = 0u;
    req.wrPayload = {cmd,
                     static_cast<std::uint8_t>(val & 0xFFu),
                     static_cast<std::uint8_t>((val >> 8u) & 0xFFu)};
    return startTransaction(req).error;
}

int R8I3cMasterController::i3cSmbReadWord(std::uint8_t addr8, std::uint8_t cmd, std::uint16_t &out) {
    out = 0u;
    R8I3cTransactionRequest req;
    req.startTxMode = 11u;
    req.isI2c = false;
    req.addr7 = static_cast<std::uint8_t>(addr8 >> 1u);
    req.wrLen = 1u;
    req.rdLen = 2u;
    req.wrPayload = {cmd};
    const int rc = startTransaction(req).error;
    if (rc != 0) return rc;
    R8I3cFrame64 rx;
    const int wrc = waitForAckOpcode(kOpI3cSdrRead, rx);
    if (wrc != 0) return wrc;
    out = readLe16(&rx[11]);
    return 0;
}

int R8I3cMasterController::i3cSmbWriteBlock(std::uint8_t addr8,
                                            std::uint8_t cmd,
                                            const std::vector<std::uint8_t> &data) {
    // Matches I3C_MASTER::i3c_SMB_WR_BLOCK (0x3b3520) (D13-G-03):
    // payload = {cmd, byteCount, data...}, wrLen = len + 2 (max 30 data bytes).
    if (data.size() > 30u) return -ERANGE;
    R8I3cTransactionRequest req;
    req.startTxMode = 11u;
    req.isI2c = false;
    req.addr7 = static_cast<std::uint8_t>(addr8 >> 1u);
    req.wrLen = static_cast<std::uint8_t>(data.size() + 2u);
    req.rdLen = 0u;
    req.wrPayload.reserve(req.wrLen);
    req.wrPayload.push_back(cmd);
    req.wrPayload.push_back(static_cast<std::uint8_t>(data.size()));
    req.wrPayload.insert(req.wrPayload.end(), data.begin(), data.end());
    return startTransaction(req).error;
}

int R8I3cMasterController::i3cSmbReadBlock(std::uint8_t addr8,
                                           std::uint8_t cmd,
                                           std::size_t len,
                                           std::vector<std::uint8_t> &out) {
    // Matches I3C_MASTER::i3c_SMB_RD_BLOCK (0x3b4950) (D13-G-03):
    // rdLen = len + 1 (max 31 data bytes); strips leading SMBus byte-count rx[11].
    out.clear();
    if (len > 31u) return -ERANGE;
    R8I3cTransactionRequest req;
    req.startTxMode = 11u;
    req.isI2c = false;
    req.addr7 = static_cast<std::uint8_t>(addr8 >> 1u);
    req.wrLen = 1u;
    req.rdLen = static_cast<std::uint8_t>(len + 1u);
    req.wrPayload = {cmd};
    const int rc = startTransaction(req).error;
    if (rc != 0) return rc;
    R8I3cFrame64 rx;
    const int wrc = waitForAckOpcode(kOpI3cSdrRead, rx);
    if (wrc != 0) return wrc;
    const std::size_t avail = std::min<std::size_t>(
        std::min<std::size_t>(rx[11], len), 52u);
    out.assign(rx.begin() + 12, rx.begin() + 12 + static_cast<std::ptrdiff_t>(avail));
    return 0;
}

int R8I3cMasterController::sendDirectCcc(std::uint8_t addr7,
                                         std::uint8_t ccc,
                                         std::uint8_t rdLen,
                                         const std::vector<std::uint8_t> &extraWr) {
    R8I3cTransactionRequest req;
    req.startTxMode = 3u;
    req.isI2c = false;
    req.addr7 = addr7;
    req.rdLen = rdLen;
    req.wrPayload.push_back(ccc);
    req.wrPayload.insert(req.wrPayload.end(), extraWr.begin(), extraWr.end());
    req.wrLen = static_cast<std::uint8_t>(req.wrPayload.size());
    return startTransaction(req).error;
}

int R8I3cMasterController::sendBroadcastCcc(std::uint8_t ccc,
                                            const std::vector<std::uint8_t> &extraWr) {
    R8I3cTransactionRequest req;
    req.startTxMode = 3u;
    req.isI2c = false;
    req.addr7 = 0x7Eu;
    req.rdLen = 0u;
    req.wrPayload.push_back(ccc);
    req.wrPayload.insert(req.wrPayload.end(), extraWr.begin(), extraWr.end());
    req.wrLen = static_cast<std::uint8_t>(req.wrPayload.size());
    return startTransaction(req).error;
}

int R8I3cMasterController::sendDefByteCcc(std::uint8_t addr7,
                                          std::uint8_t ccc,
                                          std::uint8_t defByte,
                                          std::uint8_t rdLen,
                                          const std::vector<std::uint8_t> &extraWr) {
    R8I3cTransactionRequest req;
    req.startTxMode = 9u;
    req.isI2c = false;
    req.addr7 = addr7;
    req.rdLen = rdLen;
    req.wrPayload.push_back(ccc);
    req.wrPayload.push_back(defByte);
    req.wrPayload.insert(req.wrPayload.end(), extraWr.begin(), extraWr.end());
    req.wrLen = static_cast<std::uint8_t>(req.wrPayload.size());
    return startTransaction(req).error;
}

R8I3cBusInitResult R8I3cMasterController::performBusInit34() {
    // Exact 34-step sequence from true_i3c_master_i3c_ccctype_bus_init::init_clicked (0x59d940).
    R8I3cBusInitResult res;
    const std::vector<std::string> &stepNames = r84S10BusInitStepNames();

    const auto recordStep = [&](std::size_t idx, int rc) -> bool {
        if (rc != 0) {
            res.error = rc;
            return false;
        }
        res.executedSteps.push_back(stepNames[idx]);
        res.stepsCompleted = static_cast<unsigned>(res.executedSteps.size());
        return true;
    };

    const auto forEachDynamic = [&](std::function<int(std::uint8_t)> fn) -> int {
        for (std::size_t i = 0u; i < status_.dynamicAddresses.size(); ++i) {
            const int rc = fn(static_cast<std::uint8_t>(status_.dynamicAddresses[i] >> 1u));
            if (rc != 0) return rc;
        }
        return 0;
    };

    if (!recordStep(0u, resetNumStaticSlaves())) return res;
    if (!recordStep(1u, cccReset())) return res;
    if (!recordStep(2u, staticAddressUpdate())) return res;
    if (!recordStep(3u, busInit0())) return res;
    if (!recordStep(4u, busInit1())) return res;
    if (!recordStep(5u, busInit2())) return res;
    if (!recordStep(6u, forEachDynamic([&](std::uint8_t a) { return sendDirectCcc(a, 0x8Eu, 1u); }))) return res;
    if (!recordStep(7u, forEachDynamic([&](std::uint8_t a) { return sendDirectCcc(a, 0x8Fu, 1u); }))) return res;
    if (!recordStep(8u, updateStatus())) return res;
    {
        // Step 9: define_slaves (0x3b2220) (D13-G-04):
        // Broadcast CCC 0x08 with {N, 0xFC, masterDcr, masterBcr, masterStaticAddr,
        // [dynAddr, slaveDcr, slaveBcr, slaveStaticAddr] * N} (N <= 6 fits 32-B startTransaction cap).
        const std::size_t n = std::min<std::size_t>(status_.dynamicAddresses.size(), 6u);
        std::vector<std::uint8_t> defslvs;
        defslvs.reserve(5u + 4u * n);
        defslvs.push_back(static_cast<std::uint8_t>(n));
        defslvs.push_back(0xFCu);
        defslvs.push_back(static_cast<std::uint8_t>(kit_.masterDcrIndex & 0xFFu));
        defslvs.push_back(kit_.masterBcr);
        defslvs.push_back(kit_.masterStaticAddr);
        for (std::size_t i = 0u; i < n; ++i) {
            defslvs.push_back(status_.dynamicAddresses[i]);
            defslvs.push_back(i < slaveDcrs_.size() ? slaveDcrs_[i] : 0u);
            defslvs.push_back(i < slaveBcrs_.size() ? slaveBcrs_[i] : 0u);
            defslvs.push_back(i < staticAddrs_.size() ? staticAddrs_[i] : 0u);
        }
        if (!recordStep(9u, sendBroadcastCcc(0x08u, defslvs))) return res;
    }
    if (!recordStep(10u, sendBroadcastCcc(0x09u, {static_cast<std::uint8_t>(kit_.maxWrLen >> 8u),
                                                  static_cast<std::uint8_t>(kit_.maxWrLen & 0xFFu)}))) return res;
    // Step 11: set_max_rl (0x3b25e0) (D13-G-04): include mandatory 3rd byte kit_.ibiLen.
    if (!recordStep(11u, sendBroadcastCcc(0x0Au, {static_cast<std::uint8_t>(kit_.maxRdLen >> 8u),
                                                  static_cast<std::uint8_t>(kit_.maxRdLen & 0xFFu),
                                                  kit_.ibiLen}))) return res;
    if (!recordStep(12u, sendBroadcastCcc(0x00u, {kit_.allowFlags}))) return res;
    if (!recordStep(13u, sendBroadcastCcc(0x01u, {static_cast<std::uint8_t>((~static_cast<unsigned>(kit_.allowFlags)) & 0x0Bu)}))) return res;
    if (!recordStep(14u, forEachDynamic([&](std::uint8_t a) { return sendDirectCcc(a, 0x8Du, 6u); }))) return res;
    if (!recordStep(15u, forEachDynamic([&](std::uint8_t a) { return sendDirectCcc(a, 0x90u, 2u); }))) return res;
    // Steps 16, 17, 20: exact ELF rdLen values (GETMXDS=5, get_capability=1, crcaps=2) (D13-G-04).
    if (!recordStep(16u, forEachDynamic([&](std::uint8_t a) { return sendDirectCcc(a, 0x94u, 5u); }))) return res;
    if (!recordStep(17u, forEachDynamic([&](std::uint8_t a) { return sendDirectCcc(a, 0x95u, 1u); }))) return res;
    if (!recordStep(18u, forEachDynamic([&](std::uint8_t a) { return sendDefByteCcc(a, 0x95u, 0x00u, 4u); }))) return res;
    if (!recordStep(19u, forEachDynamic([&](std::uint8_t a) { return sendDefByteCcc(a, 0x90u, 0x91u, 2u); }))) return res;
    if (!recordStep(20u, forEachDynamic([&](std::uint8_t a) { return sendDefByteCcc(a, 0x95u, 0x91u, 2u); }))) return res;
    if (!recordStep(21u, forEachDynamic([&](std::uint8_t a) { return sendDefByteCcc(a, 0x92u, 0x7Fu, 1u); }))) return res;
    if (!recordStep(22u, forEachDynamic([&](std::uint8_t a) { return sendDefByteCcc(a, 0x92u, 0x55u, 1u); }))) return res;
    if (!recordStep(23u, forEachDynamic([&](std::uint8_t a) { return sendDefByteCcc(a, 0x92u, 0xF7u, 1u); }))) return res;
    if (!recordStep(24u, forEachDynamic([&](std::uint8_t a) { return sendDefByteCcc(a, 0x92u, 0xFCu, 1u); }))) return res;
    if (!recordStep(25u, forEachDynamic([&](std::uint8_t a) { return sendDirectCcc(a, 0x99u, 4u); }))) return res;
    // Steps 26..31: SETXTIME (0x28) uses Mode 3 Broadcast CCC (opcode 0x08, hasDefByte=0), LE repPeriod (D13-G-04).
    if (!recordStep(26u, sendBroadcastCcc(0x28u, {0x9Fu, static_cast<std::uint8_t>(kit_.syncTimeUnitPlus1)}))) return res;
    if (!recordStep(27u, sendBroadcastCcc(0x28u, {0xBFu, kit_.syncTimeDelay}))) return res;
    if (!recordStep(28u, sendBroadcastCcc(0x28u, {0x3Fu,
                                                  static_cast<std::uint8_t>(kit_.repPeriod & 0xFFu),
                                                  static_cast<std::uint8_t>(kit_.repPeriod >> 8u)}))) return res;
    if (!recordStep(29u, sendBroadcastCcc(0x28u, {0x8Fu, static_cast<std::uint8_t>(kit_.xsyncOdrPlus1)}))) return res;
    if (!recordStep(30u, sendBroadcastCcc(0x28u, {0xDFu}))) return res;
    if (!recordStep(31u, sendBroadcastCcc(0x28u, {0x7Fu}))) return res;
    if (!recordStep(32u, forEachDynamic([&](std::uint8_t a) { return sendDirectCcc(a, 0x99u, 4u); }))) return res;
    // Step 33: set_buscon (0x0C) uses Mode 9 Defining-Byte Write (opcode 0x02, hasDefByte=1, defByte=versionByte) (D13-G-04).
    if (!recordStep(33u, sendDefByteCcc(0x7Eu, 0x0Cu, kit_.versionByte, 0u))) return res;

    return res;
}

void R8I3cMasterController::processSingleRxFrame(const R8I3cFrame64 &frame,
                                                 R8I3cMasterEventSummary &summary) {
    const R8I3cDecodedRxFrame decoded = decodeRxFrame(frame);
    if (decoded.kind == R8I3cRxFrameKind::MesAscii) {
        summary.logLines.push_back(decoded.asciiMessage);
        return;
    }
    if (decoded.kind != R8I3cRxFrameKind::ArbBinary) {
        return;
    }

    switch (decoded.opcode) {
    case kOpIbiEnable: { // 0x11: async IBI received
        summary.lastIbiAddr = decoded.addrOrCmd;
        summary.lastIbiPayload = decoded.payload;
        std::ostringstream oss;
        oss << "IBI bytes Received " << static_cast<unsigned>(decoded.rdLen)
            << " from 0x" << hexLowerNoPrefix(decoded.addrOrCmd) << "\n";
        summary.logLines.push_back(oss.str());
        break;
    }
    case kOpHotJoinEnable: // 0x13: HotJoin event
        summary.logLines.push_back("Hotjoin\n");
        break;
    case kOpEntdaa: { // 0x18: ENTDAA completed
        std::ostringstream oss;
        oss << "Num I3C Slaves after ENTDAA " << static_cast<unsigned>(decoded.rdLen) << "\n";
        summary.logLines.push_back(oss.str());
        summary.rebuildSlaveTabsRequested = true;
        break;
    }
    case kOpI3cScan:     // 0x1b: I3C Scan result
    case kOpStaticScan:  // 0x1c: Static Scan result (D13-G-08)
    {
        std::ostringstream oss;
        oss << "Num Devices " << static_cast<unsigned>(decoded.wrLen) << "\n";
        const std::size_t count = std::min<std::size_t>(decoded.wrLen, 53u);
        for (std::size_t i = 0u; i < count; ++i) {
            oss << "0x" << hexLowerNoPrefix(frame[11u + i]) << ",";
        }
        oss << "\n";
        summary.logLines.push_back(oss.str());
        break;
    }
    case kOpGetBusChar: { // 0x20: async bus characteristics update (D13-G-02 / D13-G-08)
        busChar_.maxWrLen = frame[13];
        busChar_.maxRdLen = frame[14];
        busChar_.staticAddrStart = static_cast<std::uint8_t>(frame[15] >> 1u);
        busChar_.staticAddrEnd = static_cast<std::uint8_t>(frame[16] >> 1u);
        busChar_.hjPolicy = static_cast<std::uint8_t>(frame[17] & 0x03u);
        busChar_.reqMasterPolicy = static_cast<std::uint8_t>((frame[17] >> 2u) & 0x03u);
        busChar_.ibiPolicy = static_cast<std::uint8_t>((frame[17] >> 4u) & 0x07u);
        busChar_.bcr = frame[18];
        busChar_.dcr = frame[19];
        summary.busCharUpdated = true;
        break;
    }
    case 0x01u: case 0x02u: case 0x03u: case 0x04u:
    case 0x05u: case 0x06u: case 0x07u: case 0x08u:
    case 0x09u: case 0x0Au: case 0x0Bu: case 0x0Cu:
    case 0x0Du: case 0x0Eu: case 0x0Fu: case 0x10u:
    case 0x12u:
    case 0x14u: case 0x15u: case 0x16u: case 0x17u:
    case 0x19u: case 0x1Au: {
        // D13-G-08: route async read-completion frames into Master RD grid + log.
        if (decoded.rdLen > 0u) {
            const std::size_t n = std::min<std::size_t>(decoded.rdLen, 53u);
            summary.lastRdBytes.assign(frame.begin() + 11,
                                       frame.begin() + 11 + static_cast<std::ptrdiff_t>(n));
            (void)rdGrid_.loadBytes(summary.lastRdBytes.data(), summary.lastRdBytes.size());
            std::ostringstream oss;
            oss << "Rd bytes Received " << static_cast<unsigned>(decoded.rdLen) << "\n";
            summary.logLines.push_back(oss.str());
        }
        break;
    }
    case kOpAsyncError: { // 0x1d: Error bitmask at frame[11..14]
        const std::uint32_t errMask = readLe32(&frame[11]);
        const R8I3cErrorDecodeResult err = decodeI3cErrorMask(errMask, mode_);
        summary.errors.push_back(err);
        if (!err.combinedLog.empty()) {
            summary.logLines.push_back(err.combinedLog);
        }
        break;
    }
    case kOpAsyncEntdaaDesc: { // 0x1e: ENTDAA slave descriptor
        const R8I3cEntdaaDescriptor desc = decodeEntdaaDescriptor(frame, mode_);
        summary.entdaaSlaves.push_back(desc);
        summary.logLines.push_back(desc.formattedLog);
        break;
    }
    case kOpRoleHandover: { // 0x23: Master relinquishes to Slave
        summary.roleSwitchToSlaveRequested = true;
        summary.handoverTargetAddr = decoded.addrOrCmd;
        std::ostringstream oss;
        oss << "Handover to 0x" << hexLowerNoPrefix(decoded.addrOrCmd) << "\nSwitch to Slave";
        summary.logLines.push_back(oss.str());
        break;
    }
    default:
        break;
    }
}

R8I3cMasterEventSummary R8I3cMasterController::clearPending() {
    R8I3cMasterEventSummary summary;
    R8I3cFrame64 frame;
    while (rxQueue_.pop(frame)) {
        processSingleRxFrame(frame, summary);
    }
    return summary;
}

R8I3cMasterEventSummary R8I3cMasterController::monitorTick() {
    // Matches true_i3c_master::monitor (0xa013b0): 500 ms timer, every 7th tick updates HJ/Role/IBI.
    (void)poller_.pollStep(session_, rxQueue_);
    R8I3cMasterEventSummary summary = clearPending();
    ++monitorTickCount_;
    if ((monitorTickCount_ % kHjRoleIbiTickPeriod) == 0u) {
        (void)updateHjRoleIbi();
    }
    return summary;
}

R8I3cWizardSession *R8I3cMasterController::requestRoleRelinquish(
    std::function<void(const R8I3cSelectionKit &)> onSwitchToSlave) {
    // S10-B8 fix: RAII-owned SlaveOnly wizard, properly connected to completion and shown!
    R8I3cSelectionKit slaveKit = kit_;
    slaveKit.isMaster = 0u;
    relinquishWizard_.reset(new R8I3cWizardSession(R8I3cWizardKind::SlaveOnly, slaveKit));
    relinquishWizard_->setFinishedCallback(
        [onSwitchToSlave](int res, const R8I3cSelectionKit &finishedKit) {
            if (resolveI3cSelDone(res, finishedKit) == R8I3cLaunchTarget::LaunchSlave &&
                onSwitchToSlave) {
                onSwitchToSlave(finishedKit);
            }
        });
    relinquishWizard_->show();
    return relinquishWizard_.get();
}

// ============================================================================
// 7. I3C_SLAVE Protocol Engine
// ============================================================================

R8I3cSlaveController::R8I3cSlaveController(R8I3cUartSession &session,
                                           const R8I3cSelectionKit &kit,
                                           R84S10Mode mode)
    : session_(session),
      kit_(kit),
      mode_(mode),
      maxAckWaitUs_(R8I3cMasterController::kDefaultMaxAckWaitUs),
      ackPollDelayUs_(R8I3cMasterController::kDefaultAckPollDelayUs),
      poller_(mode),
      rxQueue_(R8I3cFrameQueue::kDefaultCapacity),
      txGrid_(256u, R8I3cGridViewMode::Byte, "TX Buffer"),
      rxGrid_(256u, R8I3cGridViewMode::Byte, "RX Buffer") {
    configBlock_.fill(0u);
    shadowTx_.fill(0u);
    shadowRx_.fill(0u);
    std::memcpy(configBlock_.data(), kit_.slaveConfigBlock.data(), kit_.slaveConfigBlock.size());
    // D13-G-07: pack i3c_i2c_slave::refresh (0x590570) impersonate bits into configBlock_[2]
    // and I3C_SLAVE::initialize (0x3b3f00) PID tail into configBlock_[28..31] (default 0x1234/0x5671).
    configBlock_[2] = static_cast<std::uint8_t>(
        (kit_.impersonateEn & 0x01u) | ((kit_.impersonateDynAddr & 0x7Fu) << 1u));
    configBlock_[0x1Bu] = (kit_.spikeFilter != 0u || kit_.slaveConfigBlock[0x1Bu] != 0u) ? 1u : 0u;
    const bool useDefaultPid =
        (kit_.pidPartId == 0u && kit_.pidInstanceId == 0u && kit_.pidDescriptor == 0u);
    const std::uint16_t partId = useDefaultPid ? 0x1234u : kit_.pidPartId;
    const std::uint16_t instDesc = useDefaultPid
                                       ? 0x5671u
                                       : static_cast<std::uint16_t>(
                                             (kit_.pidInstanceId & 0x0Fu) |
                                             ((kit_.pidDescriptor & 0x0FFFu) << 4u));
    writeLe16(&configBlock_[0x1Cu], partId);
    writeLe16(&configBlock_[0x1Eu], instDesc);
}

void R8I3cSlaveController::setAckWaitBudget(std::uint64_t maxWaitUs, std::uint32_t pollDelayUs) {
    maxAckWaitUs_ = maxWaitUs;
    ackPollDelayUs_ = pollDelayUs == 0u ? 1u : pollDelayUs;
}

int R8I3cSlaveController::waitForAckOpcode(std::uint8_t expectedOpcode, R8I3cFrame64 &ackFrameOut) {
    // S10-B3 fix: finite R8Clock-bounded wait.
    R8Clock &clk = session_.transport().clock();
    const std::uint64_t startUs = clk.nowUs();
    for (;;) {
        if (!session_.isConnected()) return -ENODEV;
        R8I3cFrame64 frame;
        const int pollRc = poller_.reassembler().pollOnce(session_, frame);
        if (pollRc < 0) return pollRc;
        if (pollRc > 0) {
            if (classifyRxFrame(frame) == R8I3cRxFrameKind::ArbBinary &&
                frame[4] == expectedOpcode) {
                ackFrameOut = frame;
                return 0;
            }
            rxQueue_.push(frame);
            continue;
        }
        const std::uint64_t nowUs = clk.nowUs();
        const std::uint64_t elapsedUs = (nowUs >= startUs) ? (nowUs - startUs) : maxAckWaitUs_;
        if (elapsedUs >= maxAckWaitUs_) return -ETIMEDOUT;
        const int drc = clk.delayUs(ackPollDelayUs_);
        if (drc != 0) return drc;
    }
}

int R8I3cSlaveController::configureComport() {
    R8I3cHostFrameFields f;
    f.opcode = kOpConfigureSlave;
    const int rc = session_.sendFrame(encodeArbiFrame(f));
    return rc < 0 ? rc : 0;
}

int R8I3cSlaveController::initialize() {
    return updateConfig(configBlock_);
}

int R8I3cSlaveController::updateConfig(const std::array<std::uint8_t, 32> &cfg) {
    configBlock_ = cfg;
    R8I3cHostFrameFields f;
    f.opcode = kOpWriteConfig;
    f.wrLen = 32u;
    f.payload.assign(cfg.begin(), cfg.end());
    const int rc = session_.sendFrame(encodeArbiFrame(f));
    return rc < 0 ? rc : 0;
}

R8I3cSlaveStatus R8I3cSlaveController::unpackStatusPayload(const std::uint8_t payload16[16],
                                                           std::uint8_t initialOffset) {
    // Exact 21-field bit/byte unpack verified from I3C_SLAVE::update_slave_status (0x3b436d..0x3b4463).
    R8I3cSlaveStatus s;
    const std::uint32_t w0 = readLe32(&payload16[0]);
    const std::uint32_t w1 = readLe32(&payload16[4]);
    const std::uint32_t w2 = readLe32(&payload16[8]);
    const std::uint32_t w3 = readLe32(&payload16[12]);

    const std::uint8_t b0 = static_cast<std::uint8_t>(w0 & 0xFFu);
    const std::uint8_t b1 = static_cast<std::uint8_t>((w0 >> 8u) & 0xFFu);

    s.slaveInWrite = (b0 & 0x01u) != 0u;
    s.slaveInRead = ((b0 >> 1u) & 0x01u) != 0u;
    s.slaveReadDone = ((b0 >> 2u) & 0x01u) != 0u;
    s.slaveWriteReady = ((b0 >> 3u) & 0x01u) != 0u;
    s.roleChanged = ((b0 >> 4u) & 0x01u) != 0u;
    s.i3cMode = ((b0 >> 6u) & 0x01u) != 0u;
    s.addressAssigned = ((b0 >> 7u) & 0x01u) != 0u;

    s.slaveTBitError = (b1 & 0x01u) != 0u;
    s.parError = ((b1 >> 1u) & 0x01u) != 0u;
    s.ddrParError = ((b1 >> 2u) & 0x01u) != 0u;
    s.ddrFatalError = ((b1 >> 3u) & 0x01u) != 0u;
    s.ddrCrcError = ((b1 >> 4u) & 0x01u) != 0u;

    s.currentOffset = static_cast<std::uint8_t>((w0 >> 16u) & 0xFFu);
    s.newAssignedAddress = static_cast<std::uint8_t>((w0 >> 24u) & 0xFFu);

    s.bytesSent = static_cast<std::uint16_t>(w1 & 0xFFFFu);
    s.bytesWrittenTo = static_cast<std::uint16_t>((w1 >> 16u) & 0xFFFFu);

    s.totalSlaves = static_cast<std::uint8_t>(w2 & 0xFFu);
    s.currentOutputDataRate = static_cast<std::uint8_t>((w2 >> 8u) & 0xFFu);
    s.maxWrLenOut = static_cast<std::uint16_t>((w2 >> 16u) & 0xFFFFu);

    s.maxRdLenOut = static_cast<std::uint16_t>(w3 & 0xFFFFu);
    s.ibiLenOut = static_cast<std::uint8_t>((w3 >> 16u) & 0xFFu);
    s.initialOffset = initialOffset;
    return s;
}

int R8I3cSlaveController::updateSlaveStatus(R8I3cSlaveStatus *out) {
    R8I3cHostFrameFields f;
    f.opcode = kOpUpdateStatus;
    const int sendRc = session_.sendFrame(encodeArbiFrame(f));
    if (sendRc < 0) return sendRc;

    R8I3cFrame64 rx;
    const int waitRc = waitForAckOpcode(kOpUpdateStatus, rx);
    if (waitRc != 0) return waitRc;

    status_ = unpackStatusPayload(&rx[11], status_.initialOffset);
    if (out) *out = status_;
    return 0;
}

R8I3cSlaveTxResult R8I3cSlaveController::setTxBuffer(std::uint8_t offset,
                                                     const std::uint8_t *data,
                                                     std::size_t len) {
    R8I3cSlaveTxResult res;
    if (!data && len > 0u) {
        res.error = -EINVAL;
        return res;
    }
    if (len > 32u || static_cast<std::size_t>(offset) + len > shadowTx_.size()) {
        res.error = -ERANGE;
        return res;
    }

    if (len > 0u) {
        std::memcpy(&shadowTx_[offset], data, len);
    }

    R8I3cHostFrameFields f;
    f.opcode = kOpSetTxBuffer;
    f.wrLen = static_cast<std::uint8_t>(len);
    f.addrOrOffset = offset;

    if (mode_ == R84S10Mode::FaithfulElfReplay) {
        // S10-B5 witness: original ELF copied data into `this+0xab` instead of
        // stack frame `rsp+0xb` (frame[11..]). Keep frame[11..] safely zeroed!
        res.legacyTxPayloadMisdirectedWitnessed = true;
    } else if (len > 0u) {
        // S10-B5 fix: copy caller payload directly into frame[11..11+len-1].
        f.payload.assign(data, data + len);
    }

    res.txFrame = encodeArbiFrame(f);
    const int rc = session_.sendFrame(res.txFrame);
    res.error = rc < 0 ? rc : 0;
    return res;
}

int R8I3cSlaveController::writeFullTxBuffer256(const std::array<std::uint8_t, 256> &buf) {
    for (std::size_t off = 0u; off < 256u; off += 32u) {
        const R8I3cSlaveTxResult r = setTxBuffer(static_cast<std::uint8_t>(off), &buf[off], 32u);
        if (r.error != 0) return r.error;
    }
    return txGrid_.loadBytes(buf.data(), buf.size());
}

int R8I3cSlaveController::getRxBuffer(std::uint8_t offset, std::size_t len, std::uint8_t *out) {
    if (!out && len > 0u) return -EINVAL;
    if (len > 32u || static_cast<std::size_t>(offset) + len > shadowRx_.size()) return -ERANGE;

    R8I3cHostFrameFields f;
    f.opcode = kOpGetRxBuffer;
    f.rdLen = static_cast<std::uint8_t>(len);
    f.addrOrOffset = offset;
    const int sendRc = session_.sendFrame(encodeArbiFrame(f));
    if (sendRc < 0) return sendRc;

    R8I3cFrame64 rx;
    const int waitRc = waitForAckOpcode(kOpGetRxBuffer, rx);
    if (waitRc != 0) return waitRc;

    if (len > 0u) {
        std::memcpy(out, &rx[11], len);
        std::memcpy(&shadowRx_[offset], &rx[11], len);
    }
    return 0;
}

int R8I3cSlaveController::readFullRxBuffer256(std::array<std::uint8_t, 256> &out) {
    out.fill(0u);
    for (std::size_t off = 0u; off < 256u; off += 32u) {
        const int rc = getRxBuffer(static_cast<std::uint8_t>(off), 32u, &out[off]);
        if (rc != 0) return rc;
    }
    return rxGrid_.loadBytes(out.data(), out.size());
}

int R8I3cSlaveController::doHotJoin(bool enable) {
    // Matches I3C_SLAVE::do_hotjoin (0x3b46f0): updates configBlock_[0] bit 1 and sends 0x2b.
    configBlock_[0] = static_cast<std::uint8_t>((configBlock_[0] & ~0x02u) | (enable ? 0x02u : 0x00u));
    R8I3cHostFrameFields f;
    f.opcode = kOpHotJoin;
    const int rc = session_.sendFrame(encodeArbiFrame(f));
    return rc < 0 ? rc : 0;
}

int R8I3cSlaveController::requestMastership() {
    R8I3cHostFrameFields f;
    f.opcode = kOpRequestMastership;
    const int rc = session_.sendFrame(encodeArbiFrame(f));
    return rc < 0 ? rc : 0;
}

R8I3cPollStepResult R8I3cSlaveController::pollReceiveStep() {
    return poller_.pollStep(session_, rxQueue_);
}

void R8I3cSlaveController::dispatchSingleFrame(const R8I3cFrame64 &frame,
                                               R8I3cSlaveEventSummary &summary) {
    const R8I3cDecodedRxFrame decoded = decodeRxFrame(frame);
    if (decoded.kind == R8I3cRxFrameKind::MesAscii) {
        summary.logLines.push_back(decoded.asciiMessage);
        return;
    }
    if (decoded.kind != R8I3cRxFrameKind::ArbBinary) {
        return;
    }

    switch (decoded.opcode) {
    case kOpAsyncError: { // 0x1d
        const std::uint32_t errMask = readLe32(&frame[11]);
        const R8I3cErrorDecodeResult err = decodeI3cErrorMask(errMask, mode_);
        summary.errors.push_back(err);
        if (!err.combinedLog.empty()) summary.logLines.push_back(err.combinedLog);
        break;
    }
    case kOpHotJoin: { // 0x2b
        summary.hotJoinAcked = true;
        summary.dynamicAddress = decoded.addrOrCmd;
        status_.newAssignedAddress = decoded.addrOrCmd;
        status_.addressAssigned = true;
        std::ostringstream oss;
        oss << "Hot Join Acked\nDynamic Address 0x" << hexLowerNoPrefix(decoded.addrOrCmd);
        summary.logLines.push_back(oss.str());
        break;
    }
    case kOpRequestMastership: // 0x2d
        summary.switchToMasterRequested = true;
        summary.logLines.push_back("Switch to Master");
        break;
    case kOpEventCommand: { // 0x2e
        summary.lastCommand = decoded.addrOrCmd;
        std::ostringstream oss;
        oss << "Current Command 0x" << hexLowerNoPrefix(decoded.addrOrCmd) << "\n";
        summary.logLines.push_back(oss.str());
        break;
    }
    case kOpEventReceived: { // 0x2f
        // D13-G-11: deterministic 0x2f-triggered RX refresh (intentional hardening over ELF mod-3 counter).
        summary.lastReceivedBytes = decoded.rdLen;
        summary.refreshRxRequested = true;
        std::ostringstream oss;
        oss << "Received " << static_cast<unsigned>(decoded.rdLen) << "bytes of data\n";
        summary.logLines.push_back(oss.str());
        break;
    }
    case kOpEventTransmitted: { // 0x30
        summary.lastTransmittedBytes = decoded.wrLen;
        std::ostringstream oss;
        oss << "Transmitted " << static_cast<unsigned>(decoded.wrLen) << "bytes of data\n";
        summary.logLines.push_back(oss.str());
        break;
    }
    default:
        break;
    }
}

R8I3cSlaveEventSummary R8I3cSlaveController::processPendingEvents() {
    R8I3cSlaveEventSummary summary;
    R8I3cFrame64 frame;
    while (rxQueue_.pop(frame)) {
        dispatchSingleFrame(frame, summary);
    }
    return summary;
}

R8I3cWizardSession *R8I3cSlaveController::beginSwitchToMasterWizard(
    std::function<void(const R8I3cSelectionKit &)> onSwitchToMaster) {
    R8I3cSelectionKit masterKit = kit_;
    masterKit.isMaster = 1u;
    masterWizard_.reset(new R8I3cWizardSession(R8I3cWizardKind::MasterOnly, masterKit));
    masterWizard_->setFinishedCallback(
        [onSwitchToMaster](int res, const R8I3cSelectionKit &finishedKit) {
            if (resolveI3cSelDone(res, finishedKit) == R8I3cLaunchTarget::LaunchMaster &&
                onSwitchToMaster) {
                onSwitchToMaster(finishedKit);
            }
        });
    masterWizard_->show();
    return masterWizard_.get();
}

// ============================================================================
// 8. Modular PanelActionTable r84S10Actions() (4 Global Actions)
// ============================================================================

namespace {

using capture_json::Json;
using capture_json::check;

R84S10Mode parseModeFromJson(const Json &inputs) {
    if (!inputs.has("policy")) return R84S10Mode::SafeHardwareWrite;
    const Json &p = inputs.at("policy");
    check(p.kind == Json::String, "Expected string policy");
    if (p.text == "safe") return R84S10Mode::SafeHardwareWrite;
    if (p.text == "faithful") return R84S10Mode::FaithfulElfReplay;
    check(false, "Expected policy 'safe' or 'faithful'");
    return R84S10Mode::SafeHardwareWrite;
}

std::string formatPagePath(const std::vector<R8I3cWizardPageId> &pages) {
    std::ostringstream oss;
    for (std::size_t i = 0u; i < pages.size(); ++i) {
        if (i > 0u) oss << "->";
        oss << static_cast<int>(pages[i]);
    }
    return oss.str();
}

const char *launchTargetName(R8I3cLaunchTarget t) {
    switch (t) {
    case R8I3cLaunchTarget::None: return "none";
    case R8I3cLaunchTarget::LaunchMaster: return "true_i3c_master";
    case R8I3cLaunchTarget::LaunchSlave: return "i3c_i2c_slave";
    }
    return "none";
}

// Offline transport double strictly for capture action decode (zero OS/HW I/O).
class OfflineActionClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        return 0;
    }
private:
    std::uint64_t now_ = 0u;
};

class OfflineActionUart final : public R8I3cUartTransport {
public:
    std::vector<R8UsbSerialDevice> enumerateDevices() override {
        return {R8UsbSerialDevice("/dev/ttyACM0", kStm32VendorId, kStm32ProductId)};
    }
    int openPort(const std::string &, std::uint32_t, std::uint32_t) override {
        connected_ = true;
        return 3;
    }
    void closePort() override { connected_ = false; }
    bool isConnected() const override { return connected_; }
    int send64(const std::uint8_t frame[64]) override {
        R8I3cFrame64 f;
        std::memcpy(f.data(), frame, 64u);
        sentFrames.push_back(f);
        return 64;
    }
    int receive64(std::uint8_t *, std::size_t) override { return 0; }
    R8Clock &clock() override { return clock_; }

    std::vector<R8I3cFrame64> sentFrames;

private:
    bool connected_ = false;
    OfflineActionClock clock_;
};

void decodeR84I3cWizard(const Json &inputs,
                        BoardPanelResult &result,
                        const std::map<std::string, std::string> *edits) {
    check(inputs.kind == Json::Object, "Expected object inputs for r84-i3c-wizard");
    result.panel = "i3c_select_wizard";

    std::string kindStr = "full";
    if (inputs.has("wizard_kind")) {
        check(inputs.at("wizard_kind").kind == Json::String, "Expected string wizard_kind");
        kindStr = inputs.at("wizard_kind").text;
    }
    R8I3cWizardKind kind = R8I3cWizardKind::Full;
    if (kindStr == "full") kind = R8I3cWizardKind::Full;
    else if (kindStr == "master") kind = R8I3cWizardKind::MasterOnly;
    else if (kindStr == "slave") kind = R8I3cWizardKind::SlaveOnly;
    else check(false, "Unsupported wizard_kind");

    R8I3cSelectionKit kit = R8I3cSelectionKit::makeMainWindowDefaults();
    bool asMaster = true;
    if (inputs.has("is_master")) {
        check(inputs.at("is_master").kind == Json::Boolean, "Expected bool is_master");
        asMaster = (inputs.at("is_master").text == "true");
    }
    if (edits && edits->count("is_master")) {
        const std::string &v = edits->at("is_master");
        check(v == "0" || v == "1" || v == "true" || v == "false", "Invalid is_master edit");
        asMaster = (v == "1" || v == "true");
    }

    if (inputs.has("static_start") && inputs.has("static_end")) {
        const std::uint8_t s7 = static_cast<std::uint8_t>(capture_json::uint(inputs.at("static_start"), 0x7Fu));
        const std::uint8_t e7 = static_cast<std::uint8_t>(capture_json::uint(inputs.at("static_end"), 0x7Fu));
        kit.setStaticAddrRange(s7, e7);
    }
    if (inputs.has("hj_policy")) {
        kit.setHotJoinPolicy(static_cast<std::uint8_t>(capture_json::uint(inputs.at("hj_policy"), 2u)));
    }
    if (inputs.has("req_master_policy")) {
        kit.setReqMasterPolicy(static_cast<std::uint8_t>(capture_json::uint(inputs.at("req_master_policy"), 2u)));
    }
    if (inputs.has("ibi_policy")) {
        kit.setIbiPolicy(static_cast<std::uint8_t>(capture_json::uint(inputs.at("ibi_policy"), 5u)));
    }
    if (inputs.has("dcr_index")) {
        kit.masterDcrIndex = capture_json::uint(inputs.at("dcr_index"), 21u);
    }
    if (inputs.has("impersonate_en")) {
        check(inputs.at("impersonate_en").kind == Json::Boolean, "Expected bool impersonate_en");
        kit.impersonateEn = (inputs.at("impersonate_en").text == "true") ? 1u : 0u;
    }
    if (inputs.has("impersonate_dyn_addr")) {
        kit.impersonateDynAddr = static_cast<std::uint8_t>(
            capture_json::uint(inputs.at("impersonate_dyn_addr"), 0xFFu));
    }

    bool cancelWizard = false;
    if (inputs.has("cancel")) {
        check(inputs.at("cancel").kind == Json::Boolean, "Expected bool cancel");
        cancelWizard = (inputs.at("cancel").text == "true");
    }

    R8I3cWizardSession wiz(kind, kit);
    wiz.show();
    wiz.chooseRole(asMaster);
    if (cancelWizard) {
        wiz.cancel();
    } else {
        for (unsigned guard = 0u; guard < 8u && !wiz.isFinished(); ++guard) {
            (void)wiz.advance();
        }
    }

    const std::array<std::uint8_t, R8I3cSelectionKit::kRawStructBytes> raw =
        wiz.kit().serializeTo0x98();
    const R8I3cSelectionKit roundTrip = R8I3cSelectionKit::deserializeFrom0x98(raw);

    addPanelField(result, "wizard_kind", "Wizard Kind", kindStr);
    addPanelField(result, "page_path", "Page Path", formatPagePath(wiz.visitedPages()));
    addPanelField(result, "launch_target", "Launch Target", launchTargetName(wiz.launchTarget()));
    addPanelField(result, "is_master", "kit[1] is_master", roundTrip.isMaster ? "1" : "0");
    addPanelField(result, "policy_bits", "kit[0x0a] policy", hexByte0x(roundTrip.policyBits));
    addPanelField(result, "dcr_name", "Master DCR",
                  r84S10DcrCatalog()[roundTrip.masterDcrIndex % r84S10DcrCatalog().size()]);
    addPanelField(result, "impersonate_dyn_addr", "kit[0x95] Impersonate Addr",
                  hexByte0x(roundTrip.impersonateDynAddr));
}

void decodeR84I3cMasterOps(const Json &inputs,
                           BoardPanelResult &result,
                           const std::map<std::string, std::string> *edits) {
    check(inputs.kind == Json::Object, "Expected object inputs for r84-i3c-master-ops");
    result.panel = "true_i3c_master";
    const R84S10Mode mode = parseModeFromJson(inputs);

    unsigned startTxMode = inputs.has("start_tx_mode")
                               ? capture_json::uint(inputs.at("start_tx_mode"), 11u)
                               : 3u;
    if (edits && edits->count("start_tx_mode")) {
        std::uint32_t v = 0u;
        check(parseHexUint32Strict(edits->at("start_tx_mode"), v, 11u) == 0,
              "Invalid start_tx_mode edit");
        startTxMode = v;
    }

    const bool isI2c = inputs.has("is_i2c") &&
                       inputs.at("is_i2c").kind == Json::Boolean &&
                       inputs.at("is_i2c").text == "true";
    const std::uint8_t addr7 = static_cast<std::uint8_t>(
        inputs.has("addr7") ? capture_json::uint(inputs.at("addr7"), 0x7Fu) : 0x10u);
    const std::uint8_t rdLen = static_cast<std::uint8_t>(
        inputs.has("rd_len") ? capture_json::uint(inputs.at("rd_len"), 32u) : 0u);

    std::vector<std::uint8_t> wrPayload;
    if (inputs.has("wr_payload")) {
        const Json &arr = inputs.at("wr_payload");
        check(arr.kind == Json::Array && arr.items.size() <= 32u, "Expected <=32-byte wr_payload");
        for (std::size_t i = 0u; i < arr.items.size(); ++i) {
            wrPayload.push_back(static_cast<std::uint8_t>(capture_json::uint(arr.items[i], 0xFFu)));
        }
    }
    const std::uint8_t wrLen = static_cast<std::uint8_t>(
        inputs.has("wr_len") ? capture_json::uint(inputs.at("wr_len"), 64u) : wrPayload.size());

    OfflineActionUart uart;
    R8I3cUartSession sess(uart, mode);
    check(sess.openMatchingStm32().error == 0, "Offline UART open failed");
    R8I3cMasterController master(sess, R8I3cSelectionKit::makeMainWindowDefaults(), mode);

    R8I3cTransactionRequest req;
    req.startTxMode = startTxMode;
    req.isI2c = isI2c;
    req.addr7 = addr7;
    req.wrLen = wrLen;
    req.rdLen = rdLen;
    req.wrPayload = wrPayload;
    const R8I3cTransactionResult txRes = master.startTransaction(req);

    addPanelField(result, "frame_sent", "Frame Sent", txRes.frameSent ? "true" : "false");
    addPanelField(result, "sent_opcode", "Sent Opcode", hexByte0x(txRes.sentOpcode));
    addPanelField(result, "hdr_ddr_noop_witness", "HDR-DDR No-Op Witness",
                  txRes.legacyHdrDdrNoOpWitnessed ? "true" : "false");

    if (inputs.has("ccc_index")) {
        const unsigned idx = capture_json::uint(
            inputs.at("ccc_index"), static_cast<unsigned>(r84S10CccCatalog().size() - 1u));
        const R8I3cCccDescriptor &desc = r84S10CccCatalog()[idx];
        addPanelField(result, "ccc_label", "CCC Label", desc.label);
        addPanelField(result, "ccc_auto_wr", "CCC Auto Wr", std::to_string(desc.autoWrLen));
        addPanelField(result, "ccc_auto_rd", "CCC Auto Rd", std::to_string(desc.autoRdLen));
    }
    if (inputs.has("def_byte_index")) {
        const unsigned idx = capture_json::uint(
            inputs.at("def_byte_index"), static_cast<unsigned>(r84S10DefBytes().size() - 1u));
        const R8I3cDefiningByteDescriptor &db = r84S10DefBytes()[idx];
        addPanelField(result, "def_byte_label", "Defining Byte Label", db.label);
        addPanelField(result, "def_byte_value", "Defining Byte Value", hexByte0x(db.value));
    }
    if (inputs.has("error_mask")) {
        const std::uint32_t mask = capture_json::uint(
            inputs.at("error_mask"), std::numeric_limits<std::uint32_t>::max());
        const R8I3cErrorDecodeResult err = decodeI3cErrorMask(mask, mode);
        addPanelField(result, "error_count", "Decoded Error Count",
                      std::to_string(err.messages.size()));
        addPanelField(result, "error_first", "First Error",
                      err.messages.empty() ? "none" : err.messages[0]);
    }
}

void decodeR84I3cSlaveOps(const Json &inputs,
                          BoardPanelResult &result,
                          const std::map<std::string, std::string> *edits) {
    check(inputs.kind == Json::Object, "Expected object inputs for r84-i3c-slave-ops");
    result.panel = "i3c_i2c_slave";
    const R84S10Mode mode = parseModeFromJson(inputs);

    if (inputs.has("status_payload")) {
        const Json &arr = inputs.at("status_payload");
        check(arr.kind == Json::Array && arr.items.size() == 16u,
              "Expected 16-byte status_payload");
        std::uint8_t bytes[16];
        for (std::size_t i = 0u; i < 16u; ++i) {
            bytes[i] = static_cast<std::uint8_t>(capture_json::uint(arr.items[i], 0xFFu));
        }
        const R8I3cSlaveStatus st = R8I3cSlaveController::unpackStatusPayload(bytes);
        addPanelField(result, "current_offset", "Current Offset", hexByte0x(st.currentOffset));
        addPanelField(result, "new_assigned_addr", "New Assigned Addr",
                      hexByte0x(st.newAssignedAddress));
        addPanelField(result, "address_assigned", "Address Assigned",
                      st.addressAssigned ? "1" : "0");
        addPanelField(result, "i3c_mode", "I3C Mode", st.i3cMode ? "1" : "0");
        addPanelField(result, "bytes_sent", "Bytes Sent", std::to_string(st.bytesSent));
        addPanelField(result, "bytes_written_to", "Bytes Written To",
                      std::to_string(st.bytesWrittenTo));
        addPanelField(result, "max_wr_len_out", "Max Wr Len Out",
                      std::to_string(st.maxWrLenOut));
        addPanelField(result, "max_rd_len_out", "Max Rd Len Out",
                      std::to_string(st.maxRdLenOut));
        addPanelField(result, "total_slaves", "Total Slaves", std::to_string(st.totalSlaves));
        addPanelField(result, "ibi_len_out", "IBI Len Out", std::to_string(st.ibiLenOut));
    }

    std::uint8_t txOffset = static_cast<std::uint8_t>(
        inputs.has("tx_offset") ? capture_json::uint(inputs.at("tx_offset"), 224u) : 0u);
    if (edits && edits->count("tx_offset")) {
        std::uint32_t v = 0u;
        check(parseHexUint32Strict(edits->at("tx_offset"), v, 224u) == 0,
              "Invalid tx_offset edit");
        txOffset = static_cast<std::uint8_t>(v);
    }

    std::vector<std::uint8_t> txData;
    if (inputs.has("tx_payload")) {
        const Json &arr = inputs.at("tx_payload");
        check(arr.kind == Json::Array && arr.items.size() <= 32u, "Expected <=32-byte tx_payload");
        for (std::size_t i = 0u; i < arr.items.size(); ++i) {
            txData.push_back(static_cast<std::uint8_t>(capture_json::uint(arr.items[i], 0xFFu)));
        }
    }

    OfflineActionUart uart;
    R8I3cUartSession sess(uart, mode);
    check(sess.openMatchingStm32().error == 0, "Offline UART open failed");
    R8I3cSlaveController slave(sess, R8I3cSelectionKit::makeMainWindowDefaults(), mode);
    const R8I3cSlaveTxResult txRes =
        slave.setTxBuffer(txOffset, txData.empty() ? nullptr : txData.data(), txData.size());
    check(txRes.error == 0, "Slave setTxBuffer failed");

    addPanelField(result, "tx_opcode", "TX Opcode", hexByte0x(txRes.txFrame[4]));
    addPanelField(result, "tx_offset", "TX Offset", hexByte0x(txRes.txFrame[7]));
    addPanelField(result, "tx_first_payload_byte", "TX frame[11]", hexByte0x(txRes.txFrame[11]));
    addPanelField(result, "tx_misdirected_witness", "S10-B5 Witness",
                  txRes.legacyTxPayloadMisdirectedWitnessed ? "true" : "false");

    if (inputs.has("event_opcode")) {
        const std::uint8_t evOp = static_cast<std::uint8_t>(
            capture_json::uint(inputs.at("event_opcode"), 0xFFu));
        const std::uint8_t evArg = static_cast<std::uint8_t>(
            inputs.has("event_arg") ? capture_json::uint(inputs.at("event_arg"), 0xFFu) : 0u);
        R8I3cFrame64 evFrame;
        evFrame.fill(0u);
        evFrame[0] = static_cast<std::uint8_t>('a');
        evFrame[1] = static_cast<std::uint8_t>('r');
        evFrame[2] = static_cast<std::uint8_t>('b');
        evFrame[4] = evOp;
        evFrame[5] = evArg;
        evFrame[6] = evArg;
        evFrame[7] = evArg;
        slave.rxQueue().push(evFrame);
        const R8I3cSlaveEventSummary evSum = slave.processPendingEvents();
        addPanelField(result, "event_hotjoin_acked", "Event HotJoin Acked",
                      evSum.hotJoinAcked ? "true" : "false");
        addPanelField(result, "event_switch_master", "Event Switch Master",
                      evSum.switchToMasterRequested ? "true" : "false");
        addPanelField(result, "event_refresh_rx", "Event Refresh RX",
                      evSum.refreshRxRequested ? "true" : "false");
    }
}

void decodeR84I3cSpreadSheet(const Json &inputs,
                             BoardPanelResult &result,
                             const std::map<std::string, std::string> *edits) {
    check(inputs.kind == Json::Object, "Expected object inputs for r84-i3c-spreadsheet");
    result.panel = "SpreadSheet";

    const unsigned bufBytes = inputs.has("buffer_bytes")
                                  ? capture_json::uint(inputs.at("buffer_bytes"), 256u)
                                  : 64u;
    check(bufBytes == 64u || bufBytes == 256u, "Expected buffer_bytes 64 or 256");

    std::string viewStr = "byte";
    if (inputs.has("view_mode")) {
        check(inputs.at("view_mode").kind == Json::String, "Expected string view_mode");
        viewStr = inputs.at("view_mode").text;
    }
    if (edits && edits->count("view_mode")) {
        viewStr = edits->at("view_mode");
    }
    R8I3cGridViewMode viewMode = R8I3cGridViewMode::Byte;
    if (viewStr == "byte") viewMode = R8I3cGridViewMode::Byte;
    else if (viewStr == "word") viewMode = R8I3cGridViewMode::Word;
    else if (viewStr == "dword") viewMode = R8I3cGridViewMode::Dword;
    else check(false, "Expected view_mode 'byte', 'word', or 'dword'");

    R8I3cRegisterGrid grid(bufBytes, viewMode, bufBytes == 64u ? "Wr Payload" : "TX Buffer");
    if (inputs.has("bytes")) {
        const Json &arr = inputs.at("bytes");
        check(arr.kind == Json::Array && arr.items.size() <= bufBytes,
              "Expected bytes array <= buffer_bytes");
        std::vector<std::uint8_t> raw;
        raw.reserve(arr.items.size());
        for (std::size_t i = 0u; i < arr.items.size(); ++i) {
            raw.push_back(static_cast<std::uint8_t>(capture_json::uint(arr.items[i], 0xFFu)));
        }
        check(grid.loadBytes(raw.empty() ? nullptr : raw.data(), raw.size()) == 0,
              "Grid loadBytes failed");
    }

    if (edits && edits->count("cell_0_0")) {
        check(grid.setCellText(0u, 0u, edits->at("cell_0_0")) == 0, "Invalid cell_0_0 hex edit");
    }

    const R8I3cSpreadSheetItemData alignMeta = grid.itemData(0u, 0u, 7);
    const R8I3cSpreadSheetItemData colorMeta = grid.itemData(0u, 0u, 9);
    addPanelField(result, "dimensions", "Grid Dimensions",
                  std::to_string(grid.rows()) + "x" + std::to_string(grid.cols()));
    addPanelField(result, "col_width_chars", "colW", std::to_string(grid.colWidthChars()));
    addPanelField(result, "cell_0_0", "Cell [0,0]", grid.cellText(0u, 0u));
    addPanelField(result, "alignment_role", "Alignment Role 7",
                  hexByte0x(static_cast<std::uint8_t>(alignMeta.alignmentFlags)));
    addPanelField(result, "foreground_role", "Foreground Role 9",
                  std::to_string(colorMeta.foregroundColorId));
}

} // namespace

PanelActionTable r84S10Actions() {
    static const PanelAction kActions[] = {
        {"global", "r84-i3c-wizard", true, decodeR84I3cWizard},
        {"global", "r84-i3c-master-ops", true, decodeR84I3cMasterOps},
        {"global", "r84-i3c-slave-ops", true, decodeR84I3cSlaveOps},
        {"global", "r84-i3c-spreadsheet", true, decodeR84I3cSpreadSheet}
    };
    return PanelActionTable{kActions, sizeof(kActions) / sizeof(kActions[0])};
}

} } // namespace octool::core
