// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s01_rw_debug.h"

#include "bounded_json.h"
#include "r8_route_actions.h"

#include <cctype>
#include <cerrno>
#include <limits>
#include <map>
#include <sstream>
#include <utility>

namespace octool { namespace core {

// Out-of-line C++11 ODR definitions for static const class members.
const unsigned R84RwMsrController::kPollIntervalMs;
const unsigned R84RwIoPortController::kPollIntervalMs;
const unsigned R84RwPciController::kPollIntervalMs;
const unsigned R84RwMemoryController::kPollIntervalMs;
const unsigned R84RwEcRamController::kPollIntervalMs;
const std::uint32_t R84RwOcmbController::kMsrOcMailbox;
const std::uint32_t R84RwOcmbController::kRunBusyBit;
const std::uint32_t R84RwBiosMbController::kMsrBiosMbInterface;
const std::uint32_t R84RwBiosMbController::kMsrBiosMbData;
const std::uint16_t R84RwBiosMbController::kPunitRegData;
const std::uint16_t R84RwBiosMbController::kPunitRegInterface;
const std::uint16_t R84RwBiosMbController::kSprPcuCr1Vendor;
const std::uint16_t R84RwBiosMbController::kSprPcuCr1Device;
const std::uint16_t R84RwBiosMbController::kSprBiosMbData;
const std::uint16_t R84RwBiosMbController::kSprBiosMbInterface;
const std::uint32_t R84RwBiosMbController::kRunBusyBit;

namespace {

bool isAsciiSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string trimAscii(const std::string &s) {
    std::size_t start = 0;
    while (start < s.size() && isAsciiSpace(s[start])) ++start;
    std::size_t end = s.size();
    while (end > start && isAsciiSpace(s[end - 1])) --end;
    return s.substr(start, end - start);
}

std::string formatDwordGridHeader() {
    return "     03020100 07060504 0B0A0908 0F0E0D0C\n";
}

std::string formatDwordGrid256(std::uint64_t rowBase, const std::array<std::uint32_t, 64> &dwords) {
    std::ostringstream oss;
    oss << formatDwordGridHeader();
    for (unsigned row = 0; row < 16u; ++row) {
        const std::uint64_t rowAddr = rowBase + static_cast<std::uint64_t>(row) * 16u;
        oss << "0x" << r84FormatHexUpper(rowAddr & 0xFFu, 2u) << " ";
        for (unsigned col = 0; col < 4u; ++col) {
            if (col > 0u) oss << ' ';
            oss << r84FormatHexUpper(dwords[row * 4u + col], 8u);
        }
        oss << '\n';
    }
    return oss.str();
}

std::string formatByteGrid256(const std::array<std::uint8_t, 256> &bytes) {
    std::ostringstream oss;
    oss << "     00 01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 0F\n";
    for (unsigned row = 0; row < 16u; ++row) {
        oss << "0x" << r84FormatHexUpper(row * 16u, 2u) << " ";
        for (unsigned col = 0; col < 16u; ++col) {
            if (col > 0u) oss << ' ';
            oss << r84FormatHexUpper(bytes[row * 16u + col], 2u);
        }
        oss << '\n';
    }
    return oss.str();
}

std::string formatWordGrid256(std::uint16_t basePort, const std::vector<std::uint16_t> &words) {
    std::ostringstream oss;
    oss << "       0100 0302 0504 0706 0908 0B0A 0D0C 0F0E\n";
    for (unsigned row = 0; row < 16u; ++row) {
        const std::uint16_t rowPort = static_cast<std::uint16_t>(basePort + row * 16u);
        oss << "0x" << r84FormatHexUpper(rowPort, 4u) << " ";
        for (unsigned col = 0; col < 8u; ++col) {
            const std::size_t idx = static_cast<std::size_t>(row) * 8u + col;
            if (col > 0u) oss << ' ';
            const std::uint16_t val = idx < words.size() ? words[idx] : 0u;
            oss << r84FormatHexUpper(val, 4u);
        }
        oss << '\n';
    }
    return oss.str();
}

bool parsePciBdfText(const std::string &bdfText,
                     unsigned &busOut,
                     unsigned &devOut,
                     unsigned &fnOut) {
    const std::string trimmed = trimAscii(bdfText);
    const std::size_t dotPos = trimmed.rfind('.');
    if (dotPos == std::string::npos || dotPos == 0u || dotPos + 1u >= trimmed.size()) {
        return false;
    }
    const std::string fnStr = trimmed.substr(dotPos + 1u);
    const std::string left = trimmed.substr(0u, dotPos);

    const std::size_t lastColon = left.rfind(':');
    if (lastColon == std::string::npos || lastColon == 0u || lastColon + 1u >= left.size()) {
        return false;
    }
    const std::string devStr = left.substr(lastColon + 1u);
    const std::string beforeDev = left.substr(0u, lastColon);

    std::string busStr;
    const std::size_t prevColon = beforeDev.rfind(':');
    if (prevColon != std::string::npos) {
        if (prevColon == 0u || prevColon + 1u >= beforeDev.size()) return false;
        const std::string domStr = beforeDev.substr(0u, prevColon);
        if (domStr.find(':') != std::string::npos) return false;
        std::uint64_t domVal = 0u;
        if (r84ParseHexStrict(domStr, domVal, 0xFFFFu, false) != 0) return false;
        busStr = beforeDev.substr(prevColon + 1u);
    } else {
        busStr = beforeDev;
    }

    std::uint64_t busVal = 0u, devVal = 0u, fnVal = 0u;
    if (r84ParseHexStrict(busStr, busVal, 0xFFu, false) != 0 ||
        r84ParseHexStrict(devStr, devVal, 0x1Fu, false) != 0 ||
        r84ParseHexStrict(fnStr, fnVal, 0x07u, false) != 0) {
        return false;
    }
    busOut = static_cast<unsigned>(busVal);
    devOut = static_cast<unsigned>(devVal);
    fnOut = static_cast<unsigned>(fnVal);
    return true;
}

void setDialog(R84S01Status &st, const char *title, const char *text) {
    st.showsDialog = true;
    st.dialogTitle = title;
    st.dialogText = text;
}

} // namespace

// ============================================================================
// Common Hex Parsing & Formatting
// ============================================================================

int r84ParseHexStrict(const std::string &text,
                      std::uint64_t &out,
                      std::uint64_t maxValue,
                      bool allow0xPrefix) {
    out = 0;
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return -EINVAL;

    std::size_t i = 0;
    if (trimmed[0] == '+' || trimmed[0] == '-') return -EINVAL;
    if (allow0xPrefix && trimmed.size() >= 2u && trimmed[0] == '0' &&
        (trimmed[1] == 'x' || trimmed[1] == 'X')) {
        i = 2u;
        if (i >= trimmed.size()) return -EINVAL;
    }

    std::uint64_t acc = 0;
    for (; i < trimmed.size(); ++i) {
        const int d = hexVal(trimmed[i]);
        if (d < 0) return -EINVAL;
        if (acc > (std::numeric_limits<std::uint64_t>::max() >> 4u)) return -ERANGE;
        acc = (acc << 4u) | static_cast<std::uint64_t>(d);
        if (acc > maxValue) return -ERANGE;
    }
    out = acc;
    return 0;
}

std::uint64_t r84ParseHexLegacyQt(const std::string &text,
                                  bool signed64Limit,
                                  bool &okOut) {
    okOut = false;
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return 0;

    std::size_t i = 0;
    bool neg = false;
    if (trimmed[0] == '+') {
        i = 1u;
    } else if (trimmed[0] == '-') {
        if (!signed64Limit) return 0;
        neg = true;
        i = 1u;
    }
    if (i < trimmed.size() && trimmed.size() - i >= 2u && trimmed[i] == '0' &&
        (trimmed[i + 1] == 'x' || trimmed[i + 1] == 'X')) {
        i += 2u;
    }
    if (i >= trimmed.size()) return 0;

    const std::uint64_t limit = signed64Limit
        ? (neg ? (static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1u)
               : static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        : std::numeric_limits<std::uint64_t>::max();

    std::uint64_t acc = 0;
    for (; i < trimmed.size(); ++i) {
        const int d = hexVal(trimmed[i]);
        if (d < 0) return 0;
        if (acc > (limit - static_cast<std::uint64_t>(d)) / 16u) return 0;
        acc = acc * 16u + static_cast<std::uint64_t>(d);
    }
    okOut = true;
    return neg ? (0u - acc) : acc;
}

std::string r84FormatHexUpper(std::uint64_t value, unsigned minDigits) {
    static const char kDigits[] = "0123456789ABCDEF";
    std::string rev;
    do {
        rev.push_back(kDigits[value & 0xFu]);
        value >>= 4u;
    } while (value != 0u);
    while (rev.size() < minDigits) rev.push_back('0');
    return std::string(rev.rbegin(), rev.rend());
}

std::string r84FormatHexLowerUnpadded(std::uint32_t value) {
    static const char kDigits[] = "0123456789abcdef";
    std::string rev;
    do {
        rev.push_back(kDigits[value & 0xFu]);
        value >>= 4u;
    } while (value != 0u);
    return std::string(rev.rbegin(), rev.rend());
}

// ============================================================================
// 1. rw_msr Implementation
// ============================================================================

R84RwMsrController::R84RwMsrController(R8LowLevelBus &bus,
                                       const std::vector<unsigned> &physicalCoreLogicalIds,
                                       R84S01Mode mode)
    : bus_(bus),
      coreLogicalIds_(physicalCoreLogicalIds),
      mode_(mode),
      msrAddress_(0u),
      firstFill_(false),
      pollingActive_(false),
      activeTimerConnections_(0u) {}

std::vector<std::string> R84RwMsrController::comboItems() const {
    std::vector<std::string> items;
    items.reserve(coreLogicalIds_.size() + 1u);
    items.push_back("All");
    for (std::size_t i = 0; i < coreLogicalIds_.size(); ++i) {
        items.push_back(std::to_string(i));
    }
    return items;
}

R84S01Status R84RwMsrController::startRead(const std::string &msrHex, int comboIndex) {
    R84S01Status st;
    if (msrHex.empty()) {
        st.error = -EINVAL;
        setDialog(st, "Error", "Nothing to Read!");
        st.detail = "MSR index input is empty";
        return st;
    }

    if (mode_ == R84S01Mode::SafeHardwareWrite) {
        if (coreLogicalIds_.empty()) {
            st.error = -ENODEV;
            setDialog(st, "Error", "No CPU cores enumerated");
            st.detail = "Physical core topology is empty";
            return st;
        }
        if (comboIndex < 0 || static_cast<std::size_t>(comboIndex) > coreLogicalIds_.size()) {
            st.error = -EINVAL;
            setDialog(st, "Error", "Invalid core selection");
            st.detail = "Core combo index out of range";
            return st;
        }
        std::uint64_t parsed = 0;
        const int rc = r84ParseHexStrict(msrHex, parsed, 0xFFFFFFFFu);
        if (rc != 0) {
            st.error = rc;
            setDialog(st, "Error", "Invalid MSR hex address");
            st.detail = "MSR hex address failed strict 32-bit validation";
            return st;
        }
        msrAddress_ = static_cast<std::uint32_t>(parsed);
        firstFill_ = true;
        pollingActive_ = true;
        // Fix duplicate QTimer::timeout() connect bug: maintain exactly 1 slot connection.
        activeTimerConnections_ = 1u;
        return st;
    }

    // FaithfulElfReplay: toULong(&ok, 16) ignoring ok + stacking timeout() connection.
    bool ok = false;
    msrAddress_ = static_cast<std::uint32_t>(r84ParseHexLegacyQt(msrHex, false, ok));
    firstFill_ = true;
    pollingActive_ = true;
    ++activeTimerConnections_;
    return st;
}

R84RwMsrRefreshResult R84RwMsrController::refresh(int comboIndex) {
    R84RwMsrRefreshResult res;
    res.msrAddress = msrAddress_;
    res.selectedComboIndex = comboIndex;

    if (coreLogicalIds_.empty()) {
        res.status.error = -ENODEV;
        res.status.detail = "Physical core topology is empty";
        return res;
    }
    if (comboIndex < 0 || static_cast<std::size_t>(comboIndex) > coreLogicalIds_.size()) {
        res.status.error = -EINVAL;
        res.status.detail = "Core combo index out of range";
        return res;
    }

    std::ostringstream oss;
    oss << "     EDX        EAX\n";

    if (mode_ == R84S01Mode::SafeHardwareWrite) {
        const std::size_t startIdx = (comboIndex == 0) ? 0u : static_cast<std::size_t>(comboIndex - 1);
        const std::size_t endIdx = (comboIndex == 0) ? coreLogicalIds_.size() : (startIdx + 1u);
        for (std::size_t i = startIdx; i < endIdx; ++i) {
            R84RwMsrCoreReading r;
            r.physCore = static_cast<unsigned>(i);
            r.logicalCpu = coreLogicalIds_[i];
            std::uint64_t val64 = 0;
            r.error = bus_.msrRead(r.logicalCpu, msrAddress_, val64);
            ++res.coresReadCount;
            if (r.error == 0) {
                r.eax = static_cast<std::uint32_t>(val64 & 0xFFFFFFFFu);
                r.edx = static_cast<std::uint32_t>((val64 >> 32u) & 0xFFFFFFFFu);
                oss << "Core " << i << ": EDX=0x" << r84FormatHexUpper(r.edx, 8u)
                    << " EAX=0x" << r84FormatHexUpper(r.eax, 8u) << '\n';
                if (firstFill_) {
                    const std::size_t targetCore = (comboIndex == 0) ? 0u : static_cast<std::size_t>(comboIndex - 1);
                    if (i == targetCore) {
                        res.autoFilled = true;
                        res.autoFillSourceCore = static_cast<int>(i);
                        res.autoFillEdxHex = r84FormatHexUpper(r.edx, 8u);
                        res.autoFillEaxHex = r84FormatHexUpper(r.eax, 8u);
                        firstFill_ = false;
                    }
                }
            } else {
                r.eax = 0u;
                r.edx = 0u;
                if (res.status.error == 0) {
                    res.status.error = r.error;
                    res.status.detail = "MSR read failed on physical core " + std::to_string(i);
                }
                oss << "Core " << i << ": ERROR (" << r.error << ")\n";
            }
            res.readings.push_back(r);
        }
        res.formattedDump = oss.str();
        return res;
    }

    // FaithfulElfReplay: reads ALL cores unconditionally + off-by-+2 auto-fill quirk.
    if (comboIndex > 0 && coreLogicalIds_.size() > 1u) {
        res.legacyUnfilteredReadWitnessed = true;
    }
    const bool firstFillAtEntry = firstFill_;
    for (std::size_t i = 0; i < coreLogicalIds_.size(); ++i) {
        std::uint64_t val64 = 0;
        const int rc = bus_.msrRead(coreLogicalIds_[i], msrAddress_, val64);
        ++res.coresReadCount;
        const std::uint32_t eax = static_cast<std::uint32_t>(val64 & 0xFFFFFFFFu);
        const std::uint32_t edx = static_cast<std::uint32_t>((val64 >> 32u) & 0xFFFFFFFFu);

        const bool displayCore = (comboIndex == 0) || (static_cast<int>(i) == comboIndex - 1);
        if (displayCore) {
            R84RwMsrCoreReading r;
            r.physCore = static_cast<unsigned>(i);
            r.logicalCpu = coreLogicalIds_[i];
            r.eax = eax;
            r.edx = edx;
            r.error = rc;
            res.readings.push_back(r);
            oss << "Core " << i << ": EDX=0x" << r84FormatHexUpper(edx, 8u)
                << " EAX=0x" << r84FormatHexUpper(eax, 8u) << '\n';
        }

        // Exact ELF quirk (0x6beecc..0x6bf1f7):
        //   if (comboIndex <= 1) captures i == 0;
        //   else checks comboIndex == (int)i - 1  ==> i == comboIndex + 1 == core_k + 2!
        if (firstFill_) {
            const bool legacyMatch = (comboIndex <= 1)
                ? (i == 0u)
                : (comboIndex == static_cast<int>(i) - 1);
            if (legacyMatch) {
                res.autoFilled = true;
                res.autoFillSourceCore = static_cast<int>(i);
                res.autoFillEdxHex = r84FormatHexUpper(edx, 8u);
                res.autoFillEaxHex = r84FormatHexUpper(eax, 8u);
                if (comboIndex >= 2 && static_cast<int>(i) != comboIndex - 1) {
                    res.legacyAutoFillShiftWitnessed = true;
                }
                firstFill_ = false;
            }
        }
    }
    if (firstFillAtEntry && firstFill_) {
        res.legacyFirstFillStuckWitnessed = true;
    }
    res.formattedDump = oss.str();
    return res;
}

R84RwMsrWriteResult R84RwMsrController::write(const std::string &msrHex,
                                              const std::string &edxHex,
                                              const std::string &eaxHex,
                                              int comboIndex) {
    R84RwMsrWriteResult res;
    if (msrHex.empty() || edxHex.empty() || eaxHex.empty()) {
        res.status.error = -EINVAL;
        setDialog(res.status, "Error", "Nothing to Write!");
        res.status.detail = "MSR, EDX, and EAX inputs are all required";
        return res;
    }

    if (mode_ == R84S01Mode::SafeHardwareWrite) {
        if (coreLogicalIds_.empty()) {
            res.status.error = -ENODEV;
            setDialog(res.status, "Error", "No CPU cores enumerated");
            return res;
        }
        if (comboIndex < 0 || static_cast<std::size_t>(comboIndex) > coreLogicalIds_.size()) {
            res.status.error = -EINVAL;
            setDialog(res.status, "Error", "Invalid core selection");
            return res;
        }
        std::uint64_t msrVal = 0, edxVal = 0, eaxVal = 0;
        int rc = r84ParseHexStrict(msrHex, msrVal, 0xFFFFFFFFu);
        if (rc == 0) rc = r84ParseHexStrict(edxHex, edxVal, 0xFFFFFFFFu);
        if (rc == 0) rc = r84ParseHexStrict(eaxHex, eaxVal, 0xFFFFFFFFu);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error", "Invalid hex value for MSR write");
            res.status.detail = "MSR/EDX/EAX failed strict 32-bit hex validation";
            return res;
        }

        const bool wasPolling = pollingActive_;
        pollingActive_ = false;
        activeTimerConnections_ = 0u;

        res.msrAddress = static_cast<std::uint32_t>(msrVal);
        res.edx = static_cast<std::uint32_t>(edxVal);
        res.eax = static_cast<std::uint32_t>(eaxVal);
        msrAddress_ = res.msrAddress;
        const std::uint64_t combined = (static_cast<std::uint64_t>(res.edx) << 32u) | res.eax;

        const std::size_t startIdx = (comboIndex == 0) ? 0u : static_cast<std::size_t>(comboIndex - 1);
        const std::size_t endIdx = (comboIndex == 0) ? coreLogicalIds_.size() : (startIdx + 1u);
        res.status.writeAttempted = true;
        for (std::size_t i = startIdx; i < endIdx; ++i) {
            const int wrc = bus_.msrWrite(coreLogicalIds_[i], res.msrAddress, combined);
            if (wrc != 0) {
                res.firstBusError = wrc;
                res.status.error = wrc;
                setDialog(res.status, "Error", "MSR write failed");
                res.status.detail = "Wrmsr failed on physical core " + std::to_string(i);
                if (wasPolling) {
                    pollingActive_ = true;
                    activeTimerConnections_ = 1u;
                }
                return res;
            }
            ++res.coresWritten;
        }

        setDialog(res.status, "Write", "Applied!");
        pollingActive_ = true;
        activeTimerConnections_ = 1u;
        return res;
    }

    // FaithfulElfReplay
    bool ok = false;
    res.msrAddress = static_cast<std::uint32_t>(r84ParseHexLegacyQt(msrHex, false, ok));
    res.edx = static_cast<std::uint32_t>(r84ParseHexLegacyQt(edxHex, false, ok));
    res.eax = static_cast<std::uint32_t>(r84ParseHexLegacyQt(eaxHex, false, ok));
    msrAddress_ = res.msrAddress;
    const std::uint64_t combined = (static_cast<std::uint64_t>(res.edx) << 32u) | res.eax;

    activeTimerConnections_ = 0u;
    pollingActive_ = false;
    res.status.writeAttempted = true;
    if (!coreLogicalIds_.empty() && comboIndex >= 0 &&
        static_cast<std::size_t>(comboIndex) <= coreLogicalIds_.size()) {
        const std::size_t startIdx = (comboIndex == 0) ? 0u : static_cast<std::size_t>(comboIndex - 1);
        const std::size_t endIdx = (comboIndex == 0) ? coreLogicalIds_.size() : (startIdx + 1u);
        for (std::size_t i = startIdx; i < endIdx; ++i) {
            const int wrc = bus_.msrWrite(coreLogicalIds_[i], res.msrAddress, combined);
            if (wrc != 0 && res.firstBusError == 0) res.firstBusError = wrc;
            ++res.coresWritten;
        }
    }
    setDialog(res.status, "Write", "Applied!");
    pollingActive_ = true;
    activeTimerConnections_ = 1u;
    return res;
}

void R84RwMsrController::close() {
    pollingActive_ = false;
    activeTimerConnections_ = 0u;
}

// ============================================================================
// 2. rw_ioport Implementation
// ============================================================================

R84RwIoPortController::R84RwIoPortController(R8LowLevelBus &bus,
                                             const R84RwIoPortConfig &config)
    : bus_(bus),
      config_(config),
      basePort_(0u),
      firstFill_(false),
      pollingActive_(false),
      activeTimerConnections_(0u) {}

R84S01Status R84RwIoPortController::startRead(const std::string &portHex, R84IoWidth width) {
    R84S01Status st;
    if (portHex.empty()) {
        st.error = -EINVAL;
        setDialog(st, "Error", "Nothing to Read!");
        st.detail = "I/O port address input is empty";
        return st;
    }

    if (config_.mode == R84S01Mode::SafeHardwareWrite) {
        std::uint64_t parsed = 0;
        const int rc = r84ParseHexStrict(portHex, parsed, 0xFFFFu);
        if (rc != 0) {
            st.error = rc;
            setDialog(st, "Error", "Invalid 16-bit I/O port address");
            st.detail = "I/O port must be in 0x0000..0xFFFF";
            return st;
        }
        if (width == R84IoWidth::Word && parsed > 0xFFFEu) {
            st.error = -ERANGE;
            setDialog(st, "Error", "16-bit Word I/O port wraparound rejected");
            st.detail = "Word access at 0xFFFF crosses 16-bit I/O space boundary";
            return st;
        }
        if (config_.allowRangeScan256 && parsed > 0xFF00u) {
            st.error = -ERANGE;
            setDialog(st, "Error", "256-port scan would wrap 16-bit I/O space");
            st.detail = "Range scan requires basePort <= 0xFF00";
            return st;
        }
        basePort_ = static_cast<std::uint16_t>(parsed);
        firstFill_ = true;
        pollingActive_ = true;
        activeTimerConnections_ = 1u;
        return st;
    }

    bool ok = false;
    basePort_ = static_cast<std::uint16_t>(r84ParseHexLegacyQt(portHex, true, ok) & 0xFFFFu);
    firstFill_ = true;
    pollingActive_ = true;
    ++activeTimerConnections_;
    return st;
}

R84RwIoPortRefreshResult R84RwIoPortController::refresh(R84IoWidth width) {
    R84RwIoPortRefreshResult res;
    res.basePort = basePort_;
    res.width = width;
    const int byteWidth = (width == R84IoWidth::Byte) ? 1 : 2;

    if (config_.mode == R84S01Mode::SafeHardwareWrite) {
        if (width == R84IoWidth::Word && basePort_ > 0xFFFEu) {
            res.status.error = -ERANGE;
            res.status.detail = "Word access at 0xFFFF crosses 16-bit boundary";
            return res;
        }
        if (!config_.allowRangeScan256) {
            // Safe single-port read ONLY (no speculative 256-port side-effect scan).
            std::uint32_t raw = 0;
            const int rc = bus_.ioRead(basePort_, byteWidth, raw);
            ++res.portsReadCount;
            if (rc != 0) {
                res.status.error = rc;
                res.status.detail = "Single I/O port read failed";
                return res;
            }
            const std::uint16_t masked = (width == R84IoWidth::Byte)
                ? static_cast<std::uint16_t>(raw & 0xFFu)
                : static_cast<std::uint16_t>(raw & 0xFFFFu);
            res.values.push_back(masked);
            std::ostringstream oss;
            oss << "Port 0x" << r84FormatHexUpper(basePort_, 4u) << " = 0x"
                << r84FormatHexUpper(masked, width == R84IoWidth::Byte ? 2u : 4u) << '\n';
            res.formattedDump = oss.str();
            if (firstFill_) {
                res.autoFilled = true;
                res.autoFillValueHex = r84FormatHexUpper(masked, width == R84IoWidth::Byte ? 2u : 4u);
                firstFill_ = false;
            }
            return res;
        }

        // Explicit opt-in 256-byte range scan with mandatory 16-bit wraparound guard.
        if (basePort_ > 0xFF00u) {
            res.status.error = -ERANGE;
            res.status.detail = "256-port range scan rejected: basePort > 0xFF00 would wrap";
            return res;
        }
        if (width == R84IoWidth::Byte) {
            std::array<std::uint8_t, 256> bytes{};
            res.values.reserve(256u);
            for (unsigned off = 0; off < 256u; ++off) {
                std::uint32_t raw = 0;
                const int rc = bus_.ioRead(static_cast<std::uint16_t>(basePort_ + off), 1, raw);
                ++res.portsReadCount;
                if (rc != 0) {
                    res.status.error = rc;
                    res.status.detail = "I/O port byte scan failed at offset 0x" + r84FormatHexUpper(off, 2u);
                    return res;
                }
                const std::uint8_t b = static_cast<std::uint8_t>(raw & 0xFFu);
                bytes[off] = b;
                res.values.push_back(b);
            }
            res.formattedDump = formatByteGrid256(bytes);
            if (firstFill_) {
                res.autoFilled = true;
                res.autoFillValueHex = r84FormatHexUpper(bytes[0], 2u);
                firstFill_ = false;
            }
            return res;
        } else {
            res.values.reserve(128u);
            for (unsigned off = 0; off < 256u; off += 2u) {
                std::uint32_t raw = 0;
                const int rc = bus_.ioRead(static_cast<std::uint16_t>(basePort_ + off), 2, raw);
                ++res.portsReadCount;
                if (rc != 0) {
                    res.status.error = rc;
                    res.status.detail = "I/O port word scan failed at offset 0x" + r84FormatHexUpper(off, 2u);
                    return res;
                }
                res.values.push_back(static_cast<std::uint16_t>(raw & 0xFFFFu));
            }
            res.formattedDump = formatWordGrid256(basePort_, res.values);
            if (firstFill_) {
                res.autoFilled = true;
                res.autoFillValueHex = r84FormatHexUpper(res.values[0], 4u);
                firstFill_ = false;
            }
            return res;
        }
    }

    // FaithfulElfReplay: speculative 256-byte scan with 16-bit wraparound witness.
    res.legacySpeculativeScanWitnessed = true;
    if (basePort_ > 0xFF00u) res.legacyWraparoundWitnessed = true;
    if (width == R84IoWidth::Byte) {
        std::array<std::uint8_t, 256> bytes{};
        res.values.reserve(256u);
        for (unsigned off = 0; off < 256u; ++off) {
            std::uint32_t raw = 0;
            const std::uint16_t wrappedPort = static_cast<std::uint16_t>((basePort_ + off) & 0xFFFFu);
            (void)bus_.ioRead(wrappedPort, 1, raw);
            ++res.portsReadCount;
            const std::uint8_t b = static_cast<std::uint8_t>(raw & 0xFFu);
            bytes[off] = b;
            res.values.push_back(b);
        }
        res.formattedDump = formatByteGrid256(bytes);
        if (firstFill_) {
            res.autoFilled = true;
            res.autoFillValueHex = r84FormatHexUpper(bytes[0], 2u);
            firstFill_ = false;
        }
    } else {
        res.values.reserve(128u);
        for (unsigned off = 0; off < 256u; off += 2u) {
            std::uint32_t raw = 0;
            const std::uint16_t wrappedPort = static_cast<std::uint16_t>((basePort_ + off) & 0xFFFFu);
            (void)bus_.ioRead(wrappedPort, 2, raw);
            ++res.portsReadCount;
            res.values.push_back(static_cast<std::uint16_t>(raw & 0xFFFFu));
        }
        res.formattedDump = formatWordGrid256(basePort_, res.values);
        if (firstFill_) {
            res.autoFilled = true;
            res.autoFillValueHex = r84FormatHexUpper(res.values[0], 4u);
            firstFill_ = false;
        }
    }
    return res;
}

R84RwIoPortWriteResult R84RwIoPortController::write(const std::string &portHex,
                                                    const std::string &valueHex,
                                                    R84IoWidth width) {
    R84RwIoPortWriteResult res;
    res.width = width;
    if (portHex.empty() || valueHex.empty()) {
        res.status.error = -EINVAL;
        setDialog(res.status, "Error", "Nothing to Write!");
        res.status.detail = "Port address and value are both required";
        return res;
    }

    const int byteWidth = (width == R84IoWidth::Byte) ? 1 : 2;
    const std::uint64_t maxVal = (width == R84IoWidth::Byte) ? 0xFFu : 0xFFFFu;

    if (config_.mode == R84S01Mode::SafeHardwareWrite) {
        std::uint64_t portVal = 0, dataVal = 0;
        int rc = r84ParseHexStrict(portHex, portVal, 0xFFFFu);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error", "Invalid 16-bit I/O port address");
            return res;
        }
        if (width == R84IoWidth::Word && portVal > 0xFFFEu) {
            res.status.error = -ERANGE;
            setDialog(res.status, "Error", "16-bit Word I/O port wraparound rejected");
            return res;
        }
        rc = r84ParseHexStrict(valueHex, dataVal, maxVal);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error", "I/O port value out of range for selected width");
            return res;
        }

        const bool wasPolling = pollingActive_;
        pollingActive_ = false;
        activeTimerConnections_ = 0u;

        res.port = static_cast<std::uint16_t>(portVal);
        res.value = static_cast<std::uint16_t>(dataVal);
        basePort_ = res.port;
        res.status.writeAttempted = true;
        const int wrc = bus_.ioWrite(res.port, byteWidth, res.value);
        if (wrc != 0) {
            res.firstBusError = wrc;
            res.status.error = wrc;
            setDialog(res.status, "Error", "I/O port write failed");
            if (wasPolling) {
                pollingActive_ = true;
                activeTimerConnections_ = 1u;
            }
            return res;
        }
        setDialog(res.status, "Write", "Applied!");
        pollingActive_ = true;
        activeTimerConnections_ = 1u;
        return res;
    }

    // FaithfulElfReplay
    bool ok = false;
    res.port = static_cast<std::uint16_t>(r84ParseHexLegacyQt(portHex, true, ok) & 0xFFFFu);
    res.value = static_cast<std::uint16_t>(r84ParseHexLegacyQt(valueHex, true, ok) & maxVal);
    basePort_ = res.port;
    pollingActive_ = false;
    activeTimerConnections_ = 0u;
    res.status.writeAttempted = true;
    const int wrc = bus_.ioWrite(res.port, byteWidth, res.value);
    if (wrc != 0) res.firstBusError = wrc;
    setDialog(res.status, "Write", "Applied!");
    pollingActive_ = true;
    activeTimerConnections_ = 1u;
    return res;
}

void R84RwIoPortController::close() {
    pollingActive_ = false;
    activeTimerConnections_ = 0u;
}

// ============================================================================
// 3. rw_pci Implementation
// ============================================================================

R84RwPciController::R84RwPciController(R8LowLevelBus &bus,
                                       const std::vector<R84PciDeviceEntry> &devices,
                                       const R84RwPciConfig &config)
    : bus_(bus),
      devices_(devices),
      config_(config),
      pollingActive_(!devices.empty() || config.mode == R84S01Mode::FaithfulElfReplay) {}

std::vector<std::string> R84RwPciController::comboItems() const {
    std::vector<std::string> items;
    items.reserve(devices_.size());
    for (std::size_t i = 0; i < devices_.size(); ++i) {
        const R84PciDeviceEntry &d = devices_[i];
        std::ostringstream oss;
        oss << "Bus 0x" << r84FormatHexUpper(d.bus, 2u)
            << ",Dev 0x" << r84FormatHexUpper(d.device, 2u)
            << ",func 0x" << r84FormatHexUpper(d.function, 1u)
            << ",VID 0x" << r84FormatHexUpper(d.vendorId, 4u)
            << ",DID 0x" << r84FormatHexUpper(d.deviceId, 4u);
        if (config_.mode == R84S01Mode::FaithfulElfReplay) {
            oss << '\n'; // Reproduces original trailing '\n' quirk (0x9bae5c)
        }
        items.push_back(oss.str());
    }
    return items;
}

R84RwPciRefreshResult R84RwPciController::refresh(int deviceIndex, std::uint16_t windowBaseOffset) {
    R84RwPciRefreshResult res;
    res.deviceIndex = deviceIndex;
    res.windowBaseOffset = windowBaseOffset;

    if (devices_.empty() || deviceIndex < 0 ||
        static_cast<std::size_t>(deviceIndex) >= devices_.size()) {
        if (config_.mode == R84S01Mode::FaithfulElfReplay) {
            res.legacyEmptyIndexFaultWitnessed = true;
            res.status.error = -ERANGE;
            res.status.detail = "Legacy pciList.at(-1) std::out_of_range witness";
        } else {
            res.status.error = devices_.empty() ? -ENODEV : -EINVAL;
            res.status.detail = devices_.empty()
                ? "No PCI devices enumerated"
                : "PCI device index out of range";
            if (devices_.empty()) pollingActive_ = false;
        }
        return res;
    }

    const std::uint16_t maxSpace = config_.allowExtendedConfig4k ? 0x1000u : 0x0100u;
    if ((windowBaseOffset & 0xFFu) != 0u ||
        static_cast<unsigned>(windowBaseOffset) + 0x100u > maxSpace) {
        res.status.error = -ERANGE;
        res.status.detail = "PCI config window base offset out of bounds or unaligned";
        return res;
    }

    const R84PciDeviceEntry &dev = devices_[static_cast<std::size_t>(deviceIndex)];
    for (unsigned i = 0; i < 64u; ++i) {
        const std::uint16_t off = static_cast<std::uint16_t>(windowBaseOffset + i * 4u);
        std::uint32_t val = 0;
        const int rc = bus_.pciRead(dev.bus, dev.device, dev.function, off, 4, val);
        if (rc != 0) {
            res.status.error = rc;
            res.status.detail = "PCI config read failed at offset 0x" + r84FormatHexUpper(off, 3u);
            return res;
        }
        res.dwords[i] = val;
        ++res.dwordsRead;
    }
    res.formattedDump = formatDwordGrid256(windowBaseOffset, res.dwords);
    return res;
}

R84RwPciWriteResult R84RwPciController::write(int deviceIndex,
                                              const std::string &offsetHex,
                                              const std::string &valueHex) {
    R84RwPciWriteResult res;
    res.deviceIndex = deviceIndex;
    if (offsetHex.empty() || valueHex.empty()) {
        res.status.error = -EINVAL;
        setDialog(res.status, "Error", "Nothing to Write!");
        res.status.detail = "Offset and Value are both required";
        return res;
    }

    if (devices_.empty() || deviceIndex < 0 ||
        static_cast<std::size_t>(deviceIndex) >= devices_.size()) {
        if (config_.mode == R84S01Mode::FaithfulElfReplay) {
            res.legacyEmptyIndexFaultWitnessed = true;
            res.status.error = -ERANGE;
            res.status.detail = "Legacy pciList.at(-1) std::out_of_range witness";
        } else {
            res.status.error = devices_.empty() ? -ENODEV : -EINVAL;
            setDialog(res.status, "Error",
                      devices_.empty() ? "No PCI devices enumerated" : "Invalid PCI device index");
        }
        return res;
    }

    const R84PciDeviceEntry &dev = devices_[static_cast<std::size_t>(deviceIndex)];
    const std::uint64_t maxOff = config_.allowExtendedConfig4k ? 0xFFCu : 0xFCu;

    if (config_.mode == R84S01Mode::SafeHardwareWrite) {
        std::uint64_t offVal = 0, dataVal = 0;
        int rc = r84ParseHexStrict(offsetHex, offVal, maxOff);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error", "PCI config offset out of bounds");
            res.status.detail = config_.allowExtendedConfig4k
                ? "Extended PCIe offset must be in 0x000..0xFFC"
                : "Legacy PCI offset must be in 0x00..0xFC";
            return res;
        }
        if ((offVal & 3u) != 0u) {
            res.status.error = -EINVAL;
            setDialog(res.status, "Error", "PCI DWORD offset must be 4-byte aligned");
            res.status.detail = "Unaligned PCI config DWORD write rejected";
            return res;
        }
        rc = r84ParseHexStrict(valueHex, dataVal, 0xFFFFFFFFu);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error", "Invalid 32-bit PCI value");
            return res;
        }

        const bool wasPolling = pollingActive_;
        pollingActive_ = false;
        res.offset = static_cast<std::uint16_t>(offVal);
        res.value = static_cast<std::uint32_t>(dataVal);
        res.status.writeAttempted = true;
        const int wrc = bus_.pciWrite(dev.bus, dev.device, dev.function, res.offset, 4, res.value);
        if (wrc != 0) {
            res.firstBusError = wrc;
            res.status.error = wrc;
            setDialog(res.status, "Error", "PCI config write failed");
            if (wasPolling) pollingActive_ = true;
            return res;
        }
        setDialog(res.status, "Write", "Applied!");
        pollingActive_ = true;
        return res;
    }

    // FaithfulElfReplay: truncates offset to uint8_t, ignores alignment and parse ok.
    bool ok = false;
    const std::uint64_t rawOff = r84ParseHexLegacyQt(offsetHex, true, ok);
    const std::uint64_t rawVal = r84ParseHexLegacyQt(valueHex, true, ok);
    if (rawOff >= 0x100u || (rawOff & 3u) != 0u) {
        res.legacyOffsetTruncatedWitnessed = true;
    }
    res.offset = static_cast<std::uint16_t>(rawOff & 0xFFu);
    res.value = static_cast<std::uint32_t>(rawVal & 0xFFFFFFFFu);
    res.status.writeAttempted = true;
    const int wrc = bus_.pciWrite(dev.bus, dev.device, dev.function, res.offset, 4, res.value);
    if (wrc != 0) res.firstBusError = wrc;
    setDialog(res.status, "Write", "Applied!");
    pollingActive_ = true;
    return res;
}

void R84RwPciController::close() {
    pollingActive_ = false;
}

// ============================================================================
// 4. rw_memory Implementation (CRITICAL phys-0x0 & 64-bit truncation fixes)
// ============================================================================

R84RwMemoryController::R84RwMemoryController(R8LowLevelBus &bus,
                                             const R84RwMemoryConfig &config)
    : bus_(bus),
      config_(config),
      baseAddress_(0u),
      firstFill_(false),
      pollingActive_(false),
      signedLongOverflowOnRead_(false) {}

R84S01Status R84RwMemoryController::startRead(const std::string &addressHex) {
    R84S01Status st;
    if (addressHex.empty()) {
        st.error = -EINVAL;
        setDialog(st, "Error", "Nothing to Read!");
        st.detail = "Physical address input is empty";
        return st;
    }

    if (config_.mode == R84S01Mode::SafeHardwareWrite) {
        std::uint64_t parsed = 0;
        const int rc = r84ParseHexStrict(addressHex, parsed,
                                         std::numeric_limits<std::uint64_t>::max());
        if (rc != 0) {
            st.error = rc;
            setDialog(st, "Error", "Invalid 64-bit physical address");
            return st;
        }
        if ((parsed & 3u) != 0u) {
            st.error = -EINVAL;
            setDialog(st, "Error", "Physical base address must be 4-byte aligned");
            return st;
        }
        if (parsed == 0u && !config_.allowPhysicalZero) {
            st.error = -EACCES;
            setDialog(st, "Error", "Access to physical address 0x0 is blocked by default");
            return st;
        }
        if (parsed > std::numeric_limits<std::uint64_t>::max() - 0xFFu) {
            st.error = -ERANGE;
            setDialog(st, "Error", "256-byte MMIO window overflows 64-bit address space");
            return st;
        }
        baseAddress_ = parsed;
        firstFill_ = true;
        pollingActive_ = true;
        signedLongOverflowOnRead_ = false;
        return st;
    }

    // FaithfulElfReplay: QString::toLong(&ok, 16) fails for >= 0x8000000000000000 -> 0.
    bool signedOk = false;
    const std::uint64_t signedParsed = r84ParseHexLegacyQt(addressHex, true, signedOk);
    bool unsignedOk = false;
    const std::uint64_t unsignedParsed = r84ParseHexLegacyQt(addressHex, false, unsignedOk);
    signedLongOverflowOnRead_ = (!signedOk && unsignedOk && unsignedParsed >= (std::uint64_t(1) << 63u));
    baseAddress_ = signedParsed;
    firstFill_ = true;
    pollingActive_ = true;
    return st;
}

R84RwMemoryRefreshResult R84RwMemoryController::refresh() {
    R84RwMemoryRefreshResult res;
    res.baseAddress = baseAddress_;
    res.legacySignedLongOverflowWitnessed = signedLongOverflowOnRead_;

    if (config_.mode == R84S01Mode::SafeHardwareWrite) {
        if (baseAddress_ == 0u && !config_.allowPhysicalZero) {
            res.status.error = -EACCES;
            res.status.detail = "Read at physical address 0x0 blocked";
            return res;
        }
        if ((baseAddress_ & 3u) != 0u) {
            res.status.error = -EINVAL;
            res.status.detail = "MMIO base address is not 4-byte aligned";
            return res;
        }
        if (baseAddress_ > std::numeric_limits<std::uint64_t>::max() - 0xFFu) {
            res.status.error = -ERANGE;
            res.status.detail = "MMIO 256-byte dump overflows 64-bit address space";
            return res;
        }
    }

    for (unsigned i = 0; i < 64u; ++i) {
        const std::uint64_t off = static_cast<std::uint64_t>(i) * 4u;
        std::uint64_t val = 0;
        const int rc = r8MmioRead(bus_, baseAddress_, off, 4, val);
        if (rc != 0) {
            res.status.error = rc;
            res.status.detail = "MMIO read failed at offset 0x" + r84FormatHexUpper(off, 2u);
            return res;
        }
        res.dwords[i] = static_cast<std::uint32_t>(val & 0xFFFFFFFFu);
        ++res.dwordsRead;
    }
    res.formattedDump = formatDwordGrid256(baseAddress_, res.dwords);
    if (firstFill_) {
        res.autoFilled = true;
        res.autoFillValueHex = r84FormatHexUpper(res.dwords[0], 8u);
        firstFill_ = false;
    }
    return res;
}

R84RwMemoryWriteResult R84RwMemoryController::write(const std::string &addressHex,
                                                    const std::string &valueHex,
                                                    const std::string &offsetHex,
                                                    int explicitWidth) {
    R84RwMemoryWriteResult res;
    if (addressHex.empty() || valueHex.empty()) {
        res.status.error = -EINVAL;
        setDialog(res.status, "Error", "Nothing to Write!");
        res.status.detail = "Address and Value inputs are both required";
        return res;
    }

    if (config_.mode == R84S01Mode::SafeHardwareWrite) {
        std::uint64_t baseVal = 0, offVal = 0, dataVal = 0;
        int rc = r84ParseHexStrict(addressHex, baseVal, std::numeric_limits<std::uint64_t>::max());
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error", "Invalid 64-bit physical base address");
            return res;
        }
        if (!offsetHex.empty()) {
            rc = r84ParseHexStrict(offsetHex, offVal, std::numeric_limits<std::uint64_t>::max());
            if (rc != 0) {
                res.status.error = rc;
                setDialog(res.status, "Error", "Invalid MMIO offset");
                return res;
            }
        }
        rc = r84ParseHexStrict(valueHex, dataVal, std::numeric_limits<std::uint64_t>::max());
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error", "Invalid 64-bit MMIO value");
            return res;
        }
        if (baseVal > std::numeric_limits<std::uint64_t>::max() - offVal) {
            res.status.error = -ERANGE;
            setDialog(res.status, "Error", "Physical address base + offset overflow");
            return res;
        }
        const std::uint64_t targetPhys = baseVal + offVal;
        if (targetPhys == 0u && !config_.allowPhysicalZero) {
            res.status.error = -EACCES;
            setDialog(res.status, "Error", "Write to physical address 0x0 is blocked");
            res.status.detail = "Refused physical address 0x00000000 write";
            return res;
        }

        int width = explicitWidth;
        if (width == 0) {
            width = ((dataVal >> 32u) != 0u) ? 8 : 4;
        } else if (width != 4 && width != 8) {
            res.status.error = -EINVAL;
            setDialog(res.status, "Error", "Unsupported MMIO write width");
            return res;
        }
        if (width == 4 && (dataVal >> 32u) != 0u) {
            res.status.error = -ERANGE;
            setDialog(res.status, "Error", "Value exceeds 32-bit width");
            return res;
        }
        if ((targetPhys & static_cast<std::uint64_t>(width - 1)) != 0u) {
            res.status.error = -EINVAL;
            setDialog(res.status, "Error", "Unaligned MMIO write address");
            return res;
        }

        const bool wasPolling = pollingActive_;
        pollingActive_ = false;
        baseAddress_ = baseVal;
        res.baseAddress = baseVal;
        res.offset = offVal;
        res.writtenPhysAddress = targetPhys;
        res.writtenWidth = width;
        res.requestedValue = dataVal;
        res.writtenValue = dataVal;
        res.status.writeAttempted = true;

        // Route EXCLUSIVELY through r8MmioWrite (base + offset, full 64-bit value).
        const int wrc = r8MmioWrite(bus_, baseVal, offVal, width, dataVal);
        if (wrc != 0) {
            res.firstBusError = wrc;
            res.status.error = wrc;
            setDialog(res.status, "Error", "MMIO write failed");
            if (wasPolling) pollingActive_ = true;
            return res;
        }
        setDialog(res.status, "Write", "Applied!");
        pollingActive_ = true;
        return res;
    }

    // FaithfulElfReplay: witnesses BOTH the RW_MMIO::Wr_MMIO* missing base_addr
    // phys-0x0 write_hazard (0x6bbbbd/0x6bbd2d) AND Linux /dev/mem Write_MMIO64
    // upper-32-bit truncation!
    bool signedOk = false;
    const std::uint64_t signedAddr = r84ParseHexLegacyQt(addressHex, true, signedOk);
    bool unsignedAddrOk = false;
    const std::uint64_t unsignedAddr = r84ParseHexLegacyQt(addressHex, false, unsignedAddrOk);
    res.legacySignedLongOverflowWitnessed =
        (!signedOk && unsignedAddrOk && unsignedAddr >= (std::uint64_t(1) << 63u));

    bool valOk = false;
    const std::uint64_t parsedVal = r84ParseHexLegacyQt(valueHex, false, valOk);
    bool offOk = false;
    const std::uint64_t parsedOff = offsetHex.empty() ? 0u : r84ParseHexLegacyQt(offsetHex, false, offOk);

    baseAddress_ = signedAddr;
    res.baseAddress = signedAddr;
    res.offset = parsedOff;
    res.requestedValue = parsedVal;
    const bool is64 = ((parsedVal >> 32u) != 0u);
    res.writtenWidth = is64 ? 8 : 4;
    // Original RW_MMIO::Wr_MMIO(0, val) / Wr_MMIO64(0, val) omitted base_addr -> phys = offset (0)!
    res.writtenPhysAddress = parsedOff;
    res.legacyPhysZeroHazardWitnessed = true;
    // Original Linux /dev/mem Write_MMIO64 zero-truncated upper 32 bits.
    res.writtenValue = is64 ? static_cast<std::uint64_t>(static_cast<std::uint32_t>(parsedVal)) : parsedVal;
    res.legacyUpper32TruncatedWitnessed = is64;
    res.status.writeAttempted = true;

    const int wrc = bus_.memWrite(res.writtenPhysAddress, res.writtenWidth, res.writtenValue);
    if (wrc != 0) res.firstBusError = wrc;
    setDialog(res.status, "Write", "Applied!");
    pollingActive_ = true;
    return res;
}

void R84RwMemoryController::close() {
    pollingActive_ = false;
}

// ============================================================================
// 5. rw_ecram & Bounded EC Port Adapter Implementation
// ============================================================================

R84BoundedEcPortAdapter::R84BoundedEcPortAdapter(R8LowLevelBus &bus,
                                                 const R8EcLimits &limits,
                                                 std::uint16_t cmdPort,
                                                 std::uint16_t dataPort)
    : bus_(bus),
      limits_(limits),
      cmdPort_(cmdPort),
      dataPort_(dataPort),
      stopDepth_(0u),
      bankSelectCount_(0u) {}

int R84BoundedEcPortAdapter::waitIbfClear() {
    const unsigned maxPolls = limits_.maxStatusPolls > 0u ? limits_.maxStatusPolls : 1u;
    for (unsigned p = 0; p < maxPolls; ++p) {
        std::uint32_t status = 0;
        const int rc = bus_.ioRead(cmdPort_, 1, status);
        if (rc != 0) return rc;
        if ((status & 0x02u) == 0u) return 0; // IBF clear
        if (p + 1u < maxPolls) {
            const int drc = bus_.clock().delayUs(limits_.pollDelayUs);
            if (drc != 0) return drc;
        }
    }
    return -ETIMEDOUT;
}

int R84BoundedEcPortAdapter::waitObfRead(std::uint8_t &out) {
    out = 0;
    const unsigned maxPolls = limits_.maxStatusPolls > 0u ? limits_.maxStatusPolls : 1u;
    for (unsigned p = 0; p < maxPolls; ++p) {
        std::uint32_t status = 0;
        int rc = bus_.ioRead(cmdPort_, 1, status);
        if (rc != 0) return rc;
        if ((status & 0x01u) != 0u) { // OBF set
            std::uint32_t data = 0;
            rc = bus_.ioRead(dataPort_, 1, data);
            if (rc != 0) return rc;
            out = static_cast<std::uint8_t>(data & 0xFFu);
            return 0;
        }
        if (p + 1u < maxPolls) {
            const int drc = bus_.clock().delayUs(limits_.pollDelayUs);
            if (drc != 0) return drc;
        }
    }
    return -ETIMEDOUT;
}

int R84BoundedEcPortAdapter::selectBank(std::uint8_t bank) {
    int rc = waitIbfClear();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(cmdPort_, 1, 0x81u); // ACPI EC Write command
    if (rc != 0) return rc;
    rc = waitIbfClear();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(dataPort_, 1, 0xFFu); // Bank selector register 0xFF
    if (rc != 0) return rc;
    rc = waitIbfClear();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(dataPort_, 1, bank);
    if (rc != 0) return rc;
    ++bankSelectCount_;
    return 0;
}

int R84BoundedEcPortAdapter::readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) {
    out = 0;
    const unsigned retries = limits_.maxObfRetries > 0u ? limits_.maxObfRetries : 1u;
    int lastErr = -ETIMEDOUT;
    for (unsigned attempt = 0; attempt < retries; ++attempt) {
        int rc = selectBank(bank);
        if (rc != 0) return rc;
        rc = waitIbfClear();
        if (rc != 0) return rc;
        rc = bus_.ioWrite(cmdPort_, 1, 0x80u); // ACPI EC Read command
        if (rc != 0) return rc;
        rc = waitIbfClear();
        if (rc != 0) return rc;
        rc = bus_.ioWrite(dataPort_, 1, offset);
        if (rc != 0) return rc;
        rc = waitObfRead(out);
        if (rc == 0) return 0;
        lastErr = rc;
        if (rc != -ETIMEDOUT) return rc;
    }
    return lastErr;
}

int R84BoundedEcPortAdapter::writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) {
    int rc = selectBank(bank);
    if (rc != 0) return rc;
    rc = waitIbfClear();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(cmdPort_, 1, 0x81u);
    if (rc != 0) return rc;
    rc = waitIbfClear();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(dataPort_, 1, offset);
    if (rc != 0) return rc;
    rc = waitIbfClear();
    if (rc != 0) return rc;
    return bus_.ioWrite(dataPort_, 1, value);
}

int R84BoundedEcPortAdapter::readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) {
    out = 0;
    if (offset == 0xFFu) return -ERANGE;
    std::uint8_t lo = 0, hi = 0;
    int rc = readEcRamByte(bank, offset, lo);
    if (rc != 0) return rc;
    rc = readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), hi);
    if (rc != 0) return rc;
    out = static_cast<std::uint16_t>(
        static_cast<unsigned>(lo) | (static_cast<unsigned>(hi) << 8u));
    return 0;
}

int R84BoundedEcPortAdapter::writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) {
    if (offset == 0xFFu) return -ERANGE;
    int rc = writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xFFu));
    if (rc != 0) return rc;
    return writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u),
                          static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
}

int R84BoundedEcPortAdapter::stopEc() {
    if (stopDepth_ == 0u) {
        const int rc = writeEcRamByte(4u, 0u, 0u);
        if (rc != 0) return rc;
    }
    ++stopDepth_;
    return 0;
}

int R84BoundedEcPortAdapter::startEc() {
    if (stopDepth_ == 0u) return 0;
    if (stopDepth_ == 1u) {
        const int rc = writeEcRamByte(4u, 0u, 2u);
        if (rc != 0) return rc;
    }
    --stopDepth_;
    return 0;
}

int R84BoundedEcPortAdapter::readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) {
    return -ENOSYS;
}

int R84BoundedEcPortAdapter::writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) {
    return -ENOSYS;
}

R84RwEcRamController::R84RwEcRamController(R8EcTransport &ec, R84S01Mode mode)
    : ec_(ec),
      mode_(mode),
      firstFill_(true),
      cachedBank_(0u),
      pollingActive_(true) {}

const char *R84RwEcRamController::windowTitle() const {
    return (mode_ == R84S01Mode::SafeHardwareWrite) ? "RW ECRAM" : "RW IOPort";
}

R84RwEcRamRefreshResult R84RwEcRamController::refresh(const std::string &bankHex,
                                                      const std::string &autoFillOffsetHex) {
    R84RwEcRamRefreshResult res;

    std::uint8_t bank = 0;
    std::uint8_t fillOff = 0;
    if (mode_ == R84S01Mode::SafeHardwareWrite) {
        std::uint64_t parsedBank = 0;
        int rc = r84ParseHexStrict(bankHex, parsedBank, 0xFFu);
        if (rc != 0) {
            res.status.error = rc;
            res.status.detail = "EC RAM bank must be in 0x00..0xFF";
            return res;
        }
        bank = static_cast<std::uint8_t>(parsedBank);
        if (!autoFillOffsetHex.empty()) {
            std::uint64_t parsedOff = 0;
            rc = r84ParseHexStrict(autoFillOffsetHex, parsedOff, 0xFFu);
            if (rc != 0) {
                res.status.error = rc;
                res.status.detail = "EC RAM offset must be in 0x00..0xFF";
                return res;
            }
            fillOff = static_cast<std::uint8_t>(parsedOff);
        }

        res.bank = bank;
        // Arbitrate EC access with RAII guard so startEc() is guaranteed even on failure/timeout.
        int resumeErr = 0;
        {
            R8EcArbitrationGuard guard(&ec_, &resumeErr);
            if (guard.acquireError() != 0) {
                res.status.error = guard.acquireError();
                res.status.detail = "stopEc() arbitration failed before EC RAM read";
                return res;
            }
            res.arbitrated = true;
            // Explicit bank passed on every byte read (eliminating stale-bank cache race).
            for (unsigned off = 0; off < 256u; ++off) {
                std::uint8_t val = 0;
                const int rrc = ec_.readEcRamByte(bank, static_cast<std::uint8_t>(off), val);
                if (rrc != 0) {
                    res.status.error = rrc;
                    res.status.detail = "EC RAM read failed at offset 0x" + r84FormatHexUpper(off, 2u);
                    break;
                }
                res.bytes[off] = val;
                ++res.bytesRead;
            }
        }
        res.status.resumeError = resumeErr;
        if (res.status.error == 0 && resumeErr != 0) {
            res.status.error = resumeErr;
            res.status.detail = "startEc() failed after EC RAM read";
        }
        if (res.status.error != 0) return res;

        cachedBank_ = bank;
        res.formattedDump = formatByteGrid256(res.bytes);
        if (firstFill_) {
            res.autoFilled = true;
            res.autoFillValueHex = r84FormatHexUpper(res.bytes[fillOff], 2u);
            firstFill_ = false;
        }
        return res;
    }

    // FaithfulElfReplay: unarbitrated read + stale bank cache skip witness.
    bool ok = false;
    bank = static_cast<std::uint8_t>(r84ParseHexLegacyQt(bankHex, true, ok) & 0xFFu);
    fillOff = static_cast<std::uint8_t>(r84ParseHexLegacyQt(autoFillOffsetHex, true, ok) & 0xFFu);
    res.bank = bank;
    res.arbitrated = false;
    res.legacyUnarbitratedAccessWitnessed = true;
    if (bank == cachedBank_) {
        res.legacyStaleBankSkipWitnessed = true;
    } else {
        cachedBank_ = bank;
    }
    for (unsigned off = 0; off < 256u; ++off) {
        std::uint8_t val = 0;
        const int rrc = ec_.readEcRamByte(bank, static_cast<std::uint8_t>(off), val);
        if (rrc != 0 && res.status.error == 0) res.status.error = rrc;
        res.bytes[off] = val;
        ++res.bytesRead;
    }
    res.formattedDump = formatByteGrid256(res.bytes);
    if (firstFill_) {
        res.autoFilled = true;
        res.autoFillValueHex = r84FormatHexUpper(res.bytes[fillOff], 2u);
        firstFill_ = false;
    }
    return res;
}

R84RwEcRamWriteResult R84RwEcRamController::write(const std::string &bankHex,
                                                  const std::string &offsetHex,
                                                  const std::string &valueHex) {
    R84RwEcRamWriteResult res;
    if (offsetHex.empty() || valueHex.empty()) {
        res.status.error = -EINVAL;
        setDialog(res.status, "Error", "Nothing to Write!");
        res.status.detail = "Offset and Value are both required";
        return res;
    }

    if (mode_ == R84S01Mode::SafeHardwareWrite) {
        std::uint64_t bankVal = 0, offVal = 0, dataVal = 0;
        int rc = bankHex.empty() ? 0 : r84ParseHexStrict(bankHex, bankVal, 0xFFu);
        if (rc == 0) rc = r84ParseHexStrict(offsetHex, offVal, 0xFFu);
        if (rc == 0) rc = r84ParseHexStrict(valueHex, dataVal, 0xFFu);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error", "Invalid EC RAM bank/offset/value byte");
            return res;
        }

        const bool wasPolling = pollingActive_;
        pollingActive_ = false;
        res.bank = static_cast<std::uint8_t>(bankVal);
        res.offset = static_cast<std::uint8_t>(offVal);
        res.value = static_cast<std::uint8_t>(dataVal);
        res.status.writeAttempted = true;

        int resumeErr = 0;
        {
            R8EcArbitrationGuard guard(&ec_, &resumeErr);
            if (guard.acquireError() != 0) {
                res.status.error = guard.acquireError();
                setDialog(res.status, "Error", "EC arbitration stopEc() failed");
                if (wasPolling) pollingActive_ = true;
                return res;
            }
            res.arbitrated = true;
            const int wrc = ec_.writeEcRamByte(res.bank, res.offset, res.value);
            if (wrc != 0) {
                res.status.error = wrc;
                res.status.detail = "EC RAM byte write failed";
            }
        }
        res.status.resumeError = resumeErr;
        if (res.status.error == 0 && resumeErr != 0) {
            res.status.error = resumeErr;
            res.status.detail = "startEc() failed after EC RAM write";
        }
        if (res.status.error != 0) {
            setDialog(res.status, "Error", "EC RAM write failed");
            if (wasPolling) pollingActive_ = true;
            return res;
        }

        cachedBank_ = res.bank;
        firstFill_ = true;
        setDialog(res.status, "Write", "Applied!");
        pollingActive_ = true;
        return res;
    }

    // FaithfulElfReplay: unarbitrated EC::Wr_ECRAM(offset, bank, value)
    bool ok = false;
    res.bank = static_cast<std::uint8_t>(r84ParseHexLegacyQt(bankHex, true, ok) & 0xFFu);
    res.offset = static_cast<std::uint8_t>(r84ParseHexLegacyQt(offsetHex, true, ok) & 0xFFu);
    res.value = static_cast<std::uint8_t>(r84ParseHexLegacyQt(valueHex, true, ok) & 0xFFu);
    res.arbitrated = false;
    res.legacyUnarbitratedAccessWitnessed = true;
    res.status.writeAttempted = true;
    const int wrc = ec_.writeEcRamByte(res.bank, res.offset, res.value);
    if (wrc != 0) res.status.error = wrc;
    firstFill_ = true;
    setDialog(res.status, "Write", "Applied!");
    pollingActive_ = true;
    return res;
}

void R84RwEcRamController::close() {
    pollingActive_ = false;
}

// ============================================================================
// 6 & 7. rw_ocmb & rw_ocmb_gnr Implementation
// ============================================================================

R84OcmbVariant r84SelectOcmbVariant(bool isGnrSp, bool isNvl, bool isSpr) {
    if (isGnrSp) return R84OcmbVariant::GnrSp;
    if (isNvl) return R84OcmbVariant::Nvl;
    if (isSpr) return R84OcmbVariant::Spr;
    return R84OcmbVariant::Client;
}

bool r84IsGnrOrNvlOcmb(R84OcmbVariant variant) {
    return variant == R84OcmbVariant::GnrSp || variant == R84OcmbVariant::Nvl;
}

const std::vector<R84S01PresetEntry> &r84OcmbCommandPresets(R84OcmbVariant variant) {
    static const std::vector<R84S01PresetEntry> kClientSpr = {
        {"GET_OC_CAPABILITIES              0x01", 0x01u, "1"},
        {"GET_PER_CORE_RATIO_LIMIT         0x02", 0x02u, "2"},
        {"GET_DDR_CAPABILITIES             0x03", 0x03u, "3"},
        {"GET_VR_TOPOLOGY                  0x04", 0x04u, "4"},
        {"BCLK_FREQUENCY_CMD               0x05", 0x05u, "5"},
        {"GET_FUSED_P0_RATIO_VOLTAGE       0x07", 0x07u, "7"},
        {"GET_UNDERVOLT_BASELINE           0x09", 0x09u, "9"},
        {"GET_VOLTAGE_FREQUENCY            0x10", 0x10u, "10"},
        {"SET_VOLTAGE_FREQUENCY            0x11", 0x11u, "11"},
        {"GET_MISC_GLOBAL_CONFIG           0x14", 0x14u, "14"},
        {"SET_MISC_GLOBAL_CONFIG           0x15", 0x15u, "15"},
        {"GET_ICCMAX                       0x16", 0x16u, "16"},
        {"SET_ICCMAX                       0x17", 0x17u, "17"},
        {"GET_MISC_TURBO_CONTROL           0x18", 0x18u, "18"},
        {"SET_MISC_TURBO_CONTROL           0x19", 0x19u, "19"},
        {"GET_AVX_RATIO_OFFSET             0x1A", 0x1Au, "1A"},
        {"SET_AVX_RATIO_OFFSET             0x1B", 0x1Bu, "1B"},
        {"READ_PER_CORE_RATIO_LIMITS_CMD   0x1C", 0x1Cu, "1C"},
        {"WRITE_PER_CORE_RATIO_LIMITS_CMD  0x1D", 0x1Du, "1D"},
        {"READ_MEM_TIMINGS                 0x1E", 0x1Eu, "1E"},
        {"WRITE_MEM_TIMINGS                0x1F", 0x1Fu, "1F"},
        {"GET_AVX_VOLTAGE_GUARDBAND        0x20", 0x20u, "20"},
        {"SET_AVX_VOLTAGE_GUARDBAND        0x21", 0x21u, "21"},
        {"GET_CPU_BCLK_FREQUENCY           0x22", 0x22u, "22"},
        {"SET_CPU_BCLK_FREQUENCY           0x23", 0x23u, "23"},
        {"GET_OC_TVB_CONFIG                0x24", 0x24u, "24"},
        {"SET_OC_TVB_CONFIG                0x25", 0x25u, "25"},
        {"READ_GRANULAR_RATIO_SUPPORT_CMD  0x26", 0x26u, "26"},
        {"WRITE_GRANULAR_RATIO_SUPPOR_CMD  0x27", 0x27u, "27"},
        {"READ_MAX_VOLTAGE_LIMIT           0x28", 0x28u, "28"},
        {"WRITE_MAX_VOLTAGE_LIMIT          0x29", 0x29u, "29"}
    };
    static const std::vector<R84S01PresetEntry> kGnrSp = {
        {"GET_OC_CAPABILITIES              0x01", 0x01u, "1"},
        {"GET_PER_CORE_RATIO_LIMIT         0x02", 0x02u, "2"},
        {"GET_DDR_CAPABILITIES             0x03", 0x03u, "3"},
        {"GET_VR_TOPOLOGY                  0x04", 0x04u, "4"},
        {"BCLK_FREQUENCY_CMD               0x05", 0x05u, "5"},
        {"GET_FUSED_P0_RATIO_VOLTAGE       0x07", 0x07u, "7"},
        {"GET_UNDERVOLT_BASELINE           0x09", 0x09u, "9"},
        {"GET_VOLTAGE_FREQUENCY            0x10", 0x10u, "10"},
        {"SET_VOLTAGE_FREQUENCY            0x11", 0x11u, "11"},
        {"GET_SVID Configuration           0x12", 0x12u, "12"},
        {"SET_SVID Configuration           0x13", 0x13u, "13"},
        {"GET_MISC_GLOBAL_CONFIG           0x14", 0x14u, "14"},
        {"SET_MISC_GLOBAL_CONFIG           0x15", 0x15u, "15"},
        {"GET_ICCMAX                       0x16", 0x16u, "16"},
        {"SET_ICCMAX                       0x17", 0x17u, "17"},
        {"GET_MISC_TURBO_CONTROL           0x18", 0x18u, "18"},
        {"SET_MISC_TURBO_CONTROL           0x19", 0x19u, "19"},
        {"GET_AVX_RATIO_OFFSET             0x1A", 0x1Au, "1A"},
        {"SET_AVX_RATIO_OFFSET             0x1B", 0x1Bu, "1B"},
        {"READ_PER_CORE_RATIO_LIMITS_CMD   0x1C", 0x1Cu, "1C"},
        {"WRITE_PER_CORE_RATIO_LIMITS_CMD  0x1D", 0x1Du, "1D"},
        {"READ_MEM_TIMINGS                 0x1E", 0x1Eu, "1E"},
        {"WRITE_MEM_TIMINGS                0x1F", 0x1Fu, "1F"},
        {"GET_AVX_VOLTAGE_GUARDBAND        0x20", 0x20u, "20"},
        {"SET_AVX_VOLTAGE_GUARDBAND        0x21", 0x21u, "21"},
        {"GET_CPU_BCLK_FREQUENCY           0x22", 0x22u, "22"},
        {"SET_CPU_BCLK_FREQUENCY           0x23", 0x23u, "23"},
        {"GET_OC_TVB_CONFIG                0x24", 0x24u, "24"},
        {"SET_OC_TVB_CONFIG                0x25", 0x25u, "25"},
        {"READ_GRANULAR_RATIO_SUPPORT_CMD  0x26", 0x26u, "26"},
        {"WRITE_GRANULAR_RATIO_SUPPOR_CMD  0x27", 0x27u, "27"},
        {"READ_MAX_VOLTAGE_LIMIT           0x28", 0x28u, "28"},
        {"WRITE_MAX_VOLTAGE_LIMIT          0x29", 0x29u, "29"}
    };
    static const std::vector<R84S01PresetEntry> kNvl = {
        {"GET_OC_CAPABILITIES             0x01", 0x01u, "1"},
        {"GET_PER_CORE_RATIO_LIMIT         0x02", 0x02u, "2"},
        {"GET_DDR_CAPABILITIES             0x03", 0x03u, "3"},
        {"GET_VR_TOPOLOGY                  0x04", 0x04u, "4"},
        {"BCLK_FREQUENCY_CMD               0x05", 0x05u, "5"},
        {"GET_FUSED_P0_RATIO_VOLTAGE       0x07", 0x07u, "7"},
        {"GET_UNDERVOLT_BASELINE           0x09", 0x09u, "9"},
        {"GET_VOLTAGE_FREQUENCY            0x10", 0x10u, "10"},
        {"SET_VOLTAGE_FREQUENCY            0x11", 0x11u, "11"},
        {"GET_SVID Configuration           0x12", 0x12u, "12"},
        {"SET_SVID Configuration           0x13", 0x13u, "13"},
        {"GET_MISC_GLOBAL_CONFIG           0x14", 0x14u, "14"},
        {"SET_MISC_GLOBAL_CONFIG           0x15", 0x15u, "15"},
        {"GET_ICCMAX                       0x16", 0x16u, "16"},
        {"SET_ICCMAX                       0x17", 0x17u, "17"},
        {"GET_MISC_TURBO_CONTROL           0x18", 0x18u, "18"},
        {"SET_MISC_TURBO_CONTROL           0x19", 0x19u, "19"},
        {"GET_AVX_RATIO_OFFSET             0x1A", 0x1Au, "1A"},
        {"SET_AVX_RATIO_OFFSET             0x1B", 0x1Bu, "1B"},
        {"GET_FAVORED_CORE_RATIO_CMD       0x1C", 0x1Cu, "1C"},
        {"SET_FAVORED_CORE_RATIO_CMD       0x1D", 0x1Du, "1D"},
        {"READ_MEM_TIMINGS                 0x1E", 0x1Eu, "1E"},
        {"WRITE_MEM_TIMINGS                0x1F", 0x1Fu, "1F"},
        {"GET_AVX_VOLTAGE_GUARDBAND        0x20", 0x20u, "20"},
        {"SET_AVX_VOLTAGE_GUARDBAND        0x21", 0x21u, "21"},
        {"GET_CPU_BCLK_FREQUENCY           0x22", 0x22u, "22"},
        {"SET_CPU_BCLK_FREQUENCY           0x23", 0x23u, "23"},
        {"GET_OC_TVB_CONFIG                0x24", 0x24u, "24"},
        {"SET_OC_TVB_CONFIG                0x25", 0x25u, "25"},
        {"READ_GRANULAR_RATIO_SUPPORT_CMD  0x26", 0x26u, "26"},
        {"WRITE_GRANULAR_RATIO_SUPPOR_CMD  0x27", 0x27u, "27"},
        {"READ_MAX_VOLTAGE_LIMIT           0x28", 0x28u, "28"},
        {"WRITE_MAX_VOLTAGE_LIMIT          0x29", 0x29u, "29"},
        {"READ_TURBO_RATIO_LIMITS_CONTROL  0x2A", 0x2Au, "2A"},
        {"WRITE_TURBO_RATIO_LIMITS_CONTROL 0x2B", 0x2Bu, "2B"},
        {"Read Undervolt Config            0x30", 0x30u, "30"},
        {"Write Undervolt Config           0x31", 0x31u, "31"},
        {"GET_VF_POINT_OFFSET              0x32", 0x32u, "32"},
        {"SET_VF_POINT_OFFSET              0x33", 0x33u, "33"}
    };
    if (variant == R84OcmbVariant::GnrSp) return kGnrSp;
    if (variant == R84OcmbVariant::Nvl) return kNvl;
    return kClientSpr;
}

const std::vector<R84S01PresetEntry> &r84OcmbDomainPresets(R84OcmbVariant variant) {
    static const std::vector<R84S01PresetEntry> kClient = {
        {"ID_IA_CORE            0x00", 0x00u, "0"},
        {"ID_GT                 0x01", 0x01u, "1"},
        {"ID_RING               0x02", 0x02u, "2"},
        {"ID_RESERVED           0x03", 0x03u, "3"},
        {"ID_SYSTEM_AGENT       0x04", 0x04u, "4"},
        {"ID_IA_ATOM            0x05", 0x05u, "5"},
        {"ID_MEMORY_SUBSYSTEM   0x06", 0x06u, "6"},
        {"ID_NGU                0x07", 0x07u, "7"},
        {"ID_CPU_SA             0x08", 0x08u, "8"}
    };
    static const std::vector<R84S01PresetEntry> kSpr = {
        {"ID_IA_CORE            0x00", 0x00u, "0"},
        {"ID_GT                 0x01", 0x01u, "1"},
        {"ID_RING               0x02", 0x02u, "2"},
        {"ID_RESERVED           0x03", 0x03u, "3"},
        {"ID_MEMORY_CONTROLLER  0x04", 0x04u, "4"},
        {"ID_PCIE               0x05", 0x05u, "5"},
        {"ID_RLINK              0x06", 0x06u, "6"},
        {"ID_UPI                0x07", 0x07u, "7"},
        {"ID_VCC_CFN            0x08", 0x08u, "8"},
        {"ID_VCC_DDRA           0x09", 0x09u, "9"},
        {"ID_VCC_MDFIA          0x0A", 0x0Au, "A"}
    };
    static const std::vector<R84S01PresetEntry> kGnrSp = {
        {"ID_IA_CORE            0x00", 0x00u, "0"},
        {"ID_GT                 0x01", 0x01u, "1"},
        {"ID_RING               0x02", 0x02u, "2"},
        {"ID_RESERVED           0x03", 0x03u, "3"},
        {"ID_VCC_CFN            0x04", 0x04u, "4"},
        {"ID_VCCIO               0x05", 0x05u, "5"},
        {"ID_VCCMDFIA           0x06", 0x06u, "6"},
        {"ID_UPI                0x07", 0x07u, "7"},
        {"ID_VCC_DDRD           0x08", 0x08u, "8"},
        {"ID_VCC_INF            0x09", 0x09u, "9"},
        {"ID_VCC_MDFIA          0x0A", 0x0Au, "A"}
    };
    static const std::vector<R84S01PresetEntry> kNvl = {
        {"ID_IA_CORE            0x00", 0x00u, "0"},
        {"ID_GT                 0x01", 0x01u, "1"},
        {"ID_RING               0x02", 0x02u, "2"},
        {"ID_RESERVED           0x03", 0x03u, "3"},
        {"ID_RESERVED_2         0x04", 0x04u, "4"},
        {"ID_MEMORY_SUBSYSTEM   0x06", 0x06u, "6"},
        {"ID_COMPUTE_SAF        0x07", 0x07u, "7"},
        {"ID_NPU                0x08", 0x08u, "8"}
    };
    switch (variant) {
    case R84OcmbVariant::Spr:   return kSpr;
    case R84OcmbVariant::GnrSp: return kGnrSp;
    case R84OcmbVariant::Nvl:   return kNvl;
    case R84OcmbVariant::Client:
    default:                    return kClient;
    }
}

std::vector<std::string> r84OcmbParam2Presets(
    R84OcmbVariant variant,
    const std::vector<R84OcmbInstanceEntry> &dynamicInstances) {
    std::vector<std::string> out;
    if (variant == R84OcmbVariant::Client) {
        for (unsigned i = 0; i <= 8u; ++i) out.push_back(std::to_string(i));
        return out;
    }
    if (variant == R84OcmbVariant::Spr) {
        for (unsigned i = 0; i <= 4u; ++i) out.push_back(std::to_string(i));
        return out;
    }
    out.reserve(dynamicInstances.size());
    for (std::size_t i = 0; i < dynamicInstances.size(); ++i) {
        const R84OcmbInstanceEntry &e = dynamicInstances[i];
        std::ostringstream oss;
        oss << e.die << " Die " << e.core << " Core 0x"
            << r84FormatHexLowerUnpadded(e.instanceId);
        out.push_back(oss.str());
    }
    return out;
}

const char *r84DecodeOcmbCompletionName(std::uint8_t code) {
    switch (code) {
    case 0x00u: return "SUCCESS";
    case 0x01u: return "OC_LOCKED";
    case 0x02u: return "INVALID_DOMAIN";
    case 0x03u: return "MAX_RATIO_EXCEEDED";
    case 0x04u: return "MAX_VOLTAGE_EXCEEDED";
    case 0x05u: return "OC_NOT_SUPPORTED";
    case 0x06u: return "ILLEGAL_VR_ADDRESS";
    case 0x07u: return "INVALID_ICCMAX";
    case 0x08u: return "OCVOLT_OVRD_DIS";
    case 0x09u: return "INVALID_AVX_LEVEL";
    case 0x0Au: return "RUNTIME_DDR_OC_DIS";
    case 0x0Bu: return "INVALID_MC_REG_ID";
    case 0x0Cu: return "INVALID_CH_REG_ID";
    case 0x0Du: return "INVALID_SAGV_PT";
    case 0x0Eu: return "SAGV_NOT_EN";
    case 0x0Fu: return "SAGV_BUSY";
    case 0x10u: return "INVALID_PARAMETER/SAGV_PT_IN_USE";
    case 0x11u: return "VF_PT_INDEX_NOT_SUPPORT";
    case 0x12u: return "EXCEED_MAX_VOLTAGE";
    case 0x13u: return "BELOW_UVP";
    case 0x14u: return "BELOW_MIN_VOLTAGE";
    case 0x1Fu: return "UNRECOGNIZED_CMD";
    default:    return "";
    }
}

std::string r84FormatOcmbCompletion(std::uint8_t code) {
    std::string text = "Completion Code 0x" + r84FormatHexLowerUnpadded(code);
    const char *name = r84DecodeOcmbCompletionName(code);
    if (name[0] != '\0') {
        text += ": ";
        text += name;
    }
    return text;
}

std::uint32_t r84EncodeOcmbEdx(R84OcmbVariant variant,
                               std::uint32_t cmd,
                               std::uint32_t param1,
                               std::uint32_t param2,
                               R84S01Mode mode) {
    if (r84IsGnrOrNvlOcmb(variant)) {
        const std::uint32_t domField = (param1 & 0x1Fu) << 8u;
        const std::uint32_t instField = (param2 & 0x1FFFu) << 13u;
        if (mode == R84S01Mode::FaithfulElfReplay) {
            // Reproduces unmasked cmd ORing directly into DomainID/InstanceID/reserved bits.
            return 0x80000000u | cmd | domField | instField;
        }
        return 0x80000000u | (cmd & 0xFFu) | domField | instField;
    }

    const std::uint32_t p1Field = (param1 & 0xFFu) << 8u;
    const std::uint32_t p2Field = (param2 & 0xFFu) << 16u;
    if (mode == R84S01Mode::FaithfulElfReplay) {
        return 0x80000000u | cmd | p1Field | p2Field;
    }
    return 0x80000000u | (cmd & 0xFFu) | p1Field | p2Field;
}

R84RwOcmbController::R84RwOcmbController(R8LowLevelBus &bus,
                                         const std::vector<unsigned> &physicalCoreLogicalIds,
                                         const R84RwOcmbConfig &config)
    : bus_(bus),
      coreLogicalIds_(physicalCoreLogicalIds),
      config_(config) {}

std::vector<std::string> R84RwOcmbController::coreComboItems() const {
    std::vector<std::string> items;
    items.reserve(coreLogicalIds_.size() + 1u);
    items.push_back("All Cores");
    for (std::size_t i = 0; i < coreLogicalIds_.size(); ++i) {
        items.push_back("Core" + std::to_string(i));
    }
    return items;
}

int R84RwOcmbController::transactCore(unsigned logicalCpu,
                                      std::uint32_t eaxIn,
                                      std::uint32_t edxIn,
                                      std::uint32_t &eaxOut,
                                      std::uint32_t &edxOut,
                                      unsigned &pollsOut,
                                      bool &legacySpinWitnessed) {
    eaxOut = 0;
    edxOut = 0;
    const std::uint64_t reqWord = (static_cast<std::uint64_t>(edxIn) << 32u) | eaxIn;
    int rc = bus_.msrWrite(logicalCpu, kMsrOcMailbox, reqWord);
    if (rc != 0) return rc;

    const unsigned maxPolls = config_.maxBusyPolls > 0u ? config_.maxBusyPolls : 1u;
    for (unsigned p = 0; p < maxPolls; ++p) {
        ++pollsOut;
        std::uint64_t rspWord = 0;
        rc = bus_.msrRead(logicalCpu, kMsrOcMailbox, rspWord);
        if (rc != 0) return rc;
        eaxOut = static_cast<std::uint32_t>(rspWord & 0xFFFFFFFFu);
        edxOut = static_cast<std::uint32_t>((rspWord >> 32u) & 0xFFFFFFFFu);
        if ((edxOut & kRunBusyBit) == 0u) {
            return 0;
        }
        if (p + 1u < maxPolls) {
            const int drc = bus_.clock().delayUs(config_.pollDelayUs);
            if (drc != 0) return drc;
        }
    }
    if (config_.mode == R84S01Mode::FaithfulElfReplay) {
        legacySpinWitnessed = true;
    }
    return -ETIMEDOUT;
}

R84RwOcmbResult R84RwOcmbController::read(const std::string &cmdHex,
                                          const std::string &param1Hex,
                                          const std::string &param2Hex,
                                          int coreComboIndex) {
    R84RwOcmbResult res;
    res.variant = config_.variant;
    res.isWrite = false;

    if (cmdHex.empty() || param1Hex.empty() || param2Hex.empty()) {
        res.status.error = -EINVAL;
        setDialog(res.status, "Error", "Empty Param!");
        res.status.detail = "OC CMD, Param1, and Param2 are all required";
        return res;
    }
    if (coreLogicalIds_.empty()) {
        res.status.error = -ENODEV;
        setDialog(res.status, "Error", "No CPU cores enumerated");
        return res;
    }
    if (coreComboIndex < 0 || static_cast<std::size_t>(coreComboIndex) > coreLogicalIds_.size()) {
        res.status.error = -EINVAL;
        setDialog(res.status, "Error", "Invalid core selection");
        return res;
    }

    const bool gnr = r84IsGnrOrNvlOcmb(config_.variant);
    std::uint32_t cmd = 0, p1 = 0, p2 = 0;

    if (config_.mode == R84S01Mode::SafeHardwareWrite) {
        std::uint64_t cVal = 0, p1Val = 0, p2Val = 0;
        int rc = r84ParseHexStrict(cmdHex, cVal, 0xFFu);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error", "OC CMD must be in 0x00..0xFF");
            res.status.detail = "Rejected out-of-range OC CMD to prevent DomainID bit-bleed";
            return res;
        }
        rc = r84ParseHexStrict(param1Hex, p1Val, gnr ? 0x1Fu : 0xFFu);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error",
                      gnr ? "Param1 DomainID must be in 0x00..0x1F" : "Param1 must be in 0x00..0xFF");
            return res;
        }
        rc = r84ParseHexStrict(param2Hex, p2Val, gnr ? 0x1FFFu : 0xFFu);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error",
                      gnr ? "Param2 InstanceID must be in 0x0000..0x1FFF" : "Param2 must be in 0x00..0xFF");
            return res;
        }
        cmd = static_cast<std::uint32_t>(cVal);
        p1 = static_cast<std::uint32_t>(p1Val);
        p2 = static_cast<std::uint32_t>(p2Val);
    } else {
        bool ok = false;
        cmd = static_cast<std::uint32_t>(r84ParseHexLegacyQt(cmdHex, false, ok) & 0xFFFFFFFFu);
        p1 = static_cast<std::uint32_t>(r84ParseHexLegacyQt(param1Hex, false, ok) & 0xFFFFFFFFu);
        p2 = static_cast<std::uint32_t>(r84ParseHexLegacyQt(param2Hex, false, ok) & 0xFFFFFFFFu);
        if (cmd > 0xFFu) res.legacyCmdUnmaskedBleedWitnessed = true;
    }

    const std::size_t targetCore = (coreComboIndex == 0) ? 0u : static_cast<std::size_t>(coreComboIndex - 1);
    std::string cpuVendor;
    const int intelRc = r8RequireIntelCpu(bus_, &cpuVendor);
    if (intelRc != 0) {
        res.status.error = intelRc;
        setDialog(res.status, "Error", "Intel-only OC Mailbox refused on non-Intel CPU");
        res.status.detail = "Intel-only OC Mailbox (MSR 0x150) refused on non-Intel host" +
                            (cpuVendor.empty() ? std::string() : (" (" + cpuVendor + ")"));
        return res;
    }

    res.encodedEdx = r84EncodeOcmbEdx(config_.variant, cmd, p1, p2, config_.mode);
    res.requestEax = 0u;
    const int rc = transactCore(coreLogicalIds_[targetCore],
                                0u,
                                res.encodedEdx,
                                res.responseEax,
                                res.responseEdx,
                                res.busyPolls,
                                res.legacyInfiniteSpinWitnessed);
    res.coresTransacted = 1u;
    if (rc != 0) {
        res.status.error = rc;
        res.status.detail = (rc == -ETIMEDOUT)
            ? "OC Mailbox MSR 0x150 RUN_BUSY poll timed out"
            : "OC Mailbox MSR 0x150 read transaction failed";
        return res;
    }

    res.completionCode = static_cast<std::uint8_t>(res.responseEdx & 0xFFu);
    res.completionName = r84DecodeOcmbCompletionName(res.completionCode);
    res.completionLabel = r84FormatOcmbCompletion(res.completionCode);
    res.dataHex = r84FormatHexUpper(res.responseEax, 8u);
    return res;
}

R84RwOcmbResult R84RwOcmbController::write(const std::string &cmdHex,
                                           const std::string &param1Hex,
                                           const std::string &param2Hex,
                                           const std::string &dataHex,
                                           int coreComboIndex) {
    R84RwOcmbResult res;
    res.variant = config_.variant;
    res.isWrite = true;

    if (cmdHex.empty() || param1Hex.empty() || param2Hex.empty() || dataHex.empty()) {
        res.status.error = -EINVAL;
        setDialog(res.status, "Error", "Empty Param!");
        res.status.detail = "OC CMD, Param1, Param2, and Data are all required";
        return res;
    }
    if (coreLogicalIds_.empty()) {
        res.status.error = -ENODEV;
        setDialog(res.status, "Error", "No CPU cores enumerated");
        return res;
    }
    if (coreComboIndex < 0 || static_cast<std::size_t>(coreComboIndex) > coreLogicalIds_.size()) {
        res.status.error = -EINVAL;
        setDialog(res.status, "Error", "Invalid core selection");
        return res;
    }

    const bool gnr = r84IsGnrOrNvlOcmb(config_.variant);
    std::uint32_t cmd = 0, p1 = 0, p2 = 0, data = 0;

    if (config_.mode == R84S01Mode::SafeHardwareWrite) {
        std::uint64_t cVal = 0, p1Val = 0, p2Val = 0, dVal = 0;
        int rc = r84ParseHexStrict(cmdHex, cVal, 0xFFu);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error", "OC CMD must be in 0x00..0xFF");
            return res;
        }
        rc = r84ParseHexStrict(param1Hex, p1Val, gnr ? 0x1Fu : 0xFFu);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error",
                      gnr ? "Param1 DomainID must be in 0x00..0x1F" : "Param1 must be in 0x00..0xFF");
            return res;
        }
        rc = r84ParseHexStrict(param2Hex, p2Val, gnr ? 0x1FFFu : 0xFFu);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error",
                      gnr ? "Param2 InstanceID must be in 0x0000..0x1FFF" : "Param2 must be in 0x00..0xFF");
            return res;
        }
        rc = r84ParseHexStrict(dataHex, dVal, 0xFFFFFFFFu);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error", "Data must be a valid 32-bit hex DWORD");
            return res;
        }
        cmd = static_cast<std::uint32_t>(cVal);
        p1 = static_cast<std::uint32_t>(p1Val);
        p2 = static_cast<std::uint32_t>(p2Val);
        data = static_cast<std::uint32_t>(dVal);
    } else {
        bool ok = false;
        cmd = static_cast<std::uint32_t>(r84ParseHexLegacyQt(cmdHex, false, ok) & 0xFFFFFFFFu);
        p1 = static_cast<std::uint32_t>(r84ParseHexLegacyQt(param1Hex, false, ok) & 0xFFFFFFFFu);
        p2 = static_cast<std::uint32_t>(r84ParseHexLegacyQt(param2Hex, false, ok) & 0xFFFFFFFFu);
        data = static_cast<std::uint32_t>(r84ParseHexLegacyQt(dataHex, false, ok) & 0xFFFFFFFFu);
        if (cmd > 0xFFu) res.legacyCmdUnmaskedBleedWitnessed = true;
    }

    std::string cpuVendor;
    const int intelRc = r8RequireIntelCpu(bus_, &cpuVendor);
    if (intelRc != 0) {
        res.status.error = intelRc;
        setDialog(res.status, "Error", "Intel-only OC Mailbox refused on non-Intel CPU");
        res.status.detail = "Intel-only OC Mailbox (MSR 0x150) refused on non-Intel host" +
                            (cpuVendor.empty() ? std::string() : (" (" + cpuVendor + ")"));
        return res;
    }

    res.encodedEdx = r84EncodeOcmbEdx(config_.variant, cmd, p1, p2, config_.mode);
    res.requestEax = data;
    res.status.writeAttempted = true;

    const std::size_t startIdx = (coreComboIndex == 0) ? 0u : static_cast<std::size_t>(coreComboIndex - 1);
    const std::size_t endIdx = (coreComboIndex == 0) ? coreLogicalIds_.size() : (startIdx + 1u);
    for (std::size_t i = startIdx; i < endIdx; ++i) {
        const int rc = transactCore(coreLogicalIds_[i],
                                    data,
                                    res.encodedEdx,
                                    res.responseEax,
                                    res.responseEdx,
                                    res.busyPolls,
                                    res.legacyInfiniteSpinWitnessed);
        ++res.coresTransacted;
        if (rc != 0) {
            res.status.error = rc;
            res.status.detail = (rc == -ETIMEDOUT)
                ? "OC Mailbox MSR 0x150 RUN_BUSY poll timed out on core " + std::to_string(i)
                : "OC Mailbox MSR 0x150 write failed on core " + std::to_string(i);
            return res;
        }
    }

    res.completionCode = static_cast<std::uint8_t>(res.responseEdx & 0xFFu);
    res.completionName = r84DecodeOcmbCompletionName(res.completionCode);
    res.completionLabel = r84FormatOcmbCompletion(res.completionCode);
    res.dataHex = r84FormatHexUpper(res.responseEax, 8u);
    return res;
}

// ============================================================================
// 8. rw_biosmb Implementation
// ============================================================================

const std::vector<R84S01PresetEntry> &r84BiosMbCommandPresets() {
    static const std::vector<R84S01PresetEntry> kCmds = {
        {"OC_CMD_OC_INTERFACE                          0x37", 0x37u, "37"},
        {"BIOS_CMD_DFX                                 0x49", 0x49u, "49"},
        {"PCODE_CMD_READ_PEG_CRIO_CR                   0x29", 0x29u, "29"},
        {"PCODE_CMD_WRITE_PEG_CRIO_CR                  0x2A", 0x2Au, "2A"},
        {"PCODE_CMD_BCLK_CONFIG                        0x3F", 0x3Fu, "3F"},
        {"PCODE_CMD_DLVR_SOC                           0x72", 0x72u, "72"},
        {"PCODE_CMD_UPDATE_GRAPHICS_DEVICE_ID          0x55", 0x55u, "55"},
        {"PCODE_CMD_FLR_CONFIGURATION                  0x50", 0x50u, "50"},
        {"PCODE_IP_VALUE_FLR_SET_GCD_RC_CONFIG         0x0",  0x00u, "0"},
        {"PCODE_IP_VALUE_FLR_SET_MEDIA_RC_CONFIG       0x1",  0x01u, "1"},
        {"PCODE_CMD_READ_AUTONOMOUS_PARAMS             0x10", 0x10u, "10"},
        {"PCODE_CMD_WRITE_AUTONOMOUS_PARAMS            0x11", 0x11u, "11"},
        {"PCODE_CMD_MISC_ALG_CONFIG_INTERFACE          0x2B", 0x2Bu, "2B"},
        {"BIOS_CMD_WRITE_HSPHY_CONFIG                  0x2D", 0x2Du, "2D"},
        {"BIOS_CMD_POWER_FLOOR_CONFIG                  0x3D", 0x3Du, "3D"},
        {"PCODE_CMD_BIOS_WRITE_DFD_POLICY              0x42", 0x42u, "42"},
        {"PCODE_CMD_BIOS_READ_DFD_POLICY               0x43", 0x43u, "43"},
        {"BIOS_CMD_PLATFORM_CONFIG                     0x44", 0x44u, "44"},
        {"BIOS_CMD_SET_SAGV_CONFIG_POLICY              0x22", 0x22u, "22"},
        {"VR_CMD_ACOUSTIC_MITIGATION_CONFIG                          0x0A", 0x0Au, "0A"},
        {"VR_CMD_READ_VR_TDC_CONFIG                                  0x19", 0x19u, "19"},
        {"VR_CMD_WRITE_VR_TDC_CONFIG                                 0x1A", 0x1Au, "1A"},
        {"BIOS_CMD_READ_CORE_SCALING_FACTOR                          0x21", 0x21u, "21"},
        {"PCODE_CMD_READ_POWER_FLOOR_CONFIG                          0x3C", 0x3Cu, "3C"},
        {"PCODE_CMD_WRITE_POWER_FLOOR_CONFIG                         0x3D", 0x3Du, "3D"},
        {"V_MAILBOX_DFD_EN                                           0x00", 0x00u, "00"},
        {"V_MAILBOX_DFD_DIS                                          0x01", 0x01u, "01"},
        {"BIOS_SUB_COMMAND_DFX_GET_FREQUENCIES_DIE                   0x01", 0x01u, "01"},
        {"PCODE_CMD_READ_MISC_CONFIG_STATUS                          0x4A", 0x4Au, "4A"},
        {"PCODE_CMD_READ_SOFT_STRAPS                                 0x1F", 0x1Fu, "1F"},
        {"VR_CMD_PM_HANDSHAKE                                        0x46", 0x46u, "46"},
        {"VR_CMD_SVID_VR_HANDLER                                     0x18", 0x18u, "18"},
        {"VR_PARAM2_GET_DVFSQ_RAMP_TIMER                             0x00", 0x00u, "00"},
        {"VR_PARAM2_SET_DVFSQ_RAMP_TIMER                             0x01", 0x01u, "01"}
    };
    return kCmds;
}

const std::vector<R84S01PresetEntry> &r84BiosMbSubcommandPresets() {
    static const std::vector<R84S01PresetEntry> kSubcmds = {
        {"OC_SUBCMD_READ_OC_MISC_CONFIG                0x00", 0x00u, "0"},
        {"OC_SUBCMD_WRITE_OC_MISC_CONFIG               0x01", 0x01u, "1"},
        {"OC_SUBCMD_READ_OC_PERSISTENT_OVERRIDES       0x02", 0x02u, "2"},
        {"OC_SUBCMD_WRITE_OC_PERSISTENT_OVERRIDES      0x03", 0x03u, "3"},
        {"OC_SUBCMD_READ_TJ_MAX_OFFSET                 0x04", 0x04u, "4"},
        {"OC_SUBCMD_WRITE_TJ_MAX_OFFSET                0x05", 0x05u, "5"},
        {"OC_SUBCMD_READ_PLL_VCC_TRIM_OFFSET           0x06", 0x06u, "6"},
        {"OC_SUBCMD_WRITE_PLL_VCC_TRIM_OFFSET          0x07", 0x07u, "7"},
        {"OC_SUBCMD_READ_PVD_RATIO_THRESHOLD_OVERRIDE  0x08", 0x08u, "8"},
        {"OC_SUBCMD_WRITE_PVD_RATIO_THRESHOLD_OVERRIDE 0x09", 0x09u, "9"},
        {"OC_SUBCMD_READ_PERCORE_HT_DISABLE            0x0C", 0x0Cu, "0C"},
        {"OC_SUBCMD_WRITE_PERCORE_HT_DISABLE           0x0D", 0x0Du, "0D"},
        {"OC_SUBCMD_READ_D2D_CONFIG                    0x12", 0x12u, "12"},
        {"OC_SUBCMD_WRITE_D2D_CONFIG                   0x13", 0x13u, "13"},
        {"OC_SUBCMD_READ_FLL_OVERRIDE                  0x14", 0x14u, "14"},
        {"OC_SUBCMD_WRITE_FLL_OVERRIDE                 0x15", 0x15u, "15"},
        {"OC_SUBCMD_READ_UNDERVOLT_PROTECTION          0x16", 0x16u, "16"},
        {"OC_SUBCMD_WRITE_UNDERVOLT_PROTECTION         0x17", 0x17u, "17"},
        {"OC_SUBCMD_READ_FIXED_RAIL_VOLTAGE_LEVEL      0x1A", 0x1Au, "1A"},
        {"OC_SUBCMD_WRITE_FIXED_RAIL_VOLTAGE_LEVEL     0x1B", 0x1Bu, "1B"},
        {"OC_SUBCMD_READ_PLL_IREFTUNE                  0x1C", 0x1Cu, "1C"},
        {"OC_SUBCMD_WRITE_PLL_IREFTUNE                 0x1D", 0x1Du, "1D"},
        {"OC_SUBCMD_READ_IA_MIN_RATIO                  0x1E", 0x1Eu, "1E"},
        {"OC_SUBCMD_WRITE_IA_MIN_RATIO                 0x1F", 0x1Fu, "1F"},
        {"BIOS_SUB_COMMAND_DFX_GET_FREQUENCIES         0x00", 0x00u, "0"},
        {"PCODE_BCLK_CONFIG_SET_SSC_CONTROL_SUBCOMMAND 0x04", 0x04u, "4"},
        {"PCODE_BCLK_CONFIG_GET_SSC_CONTROL_SUBCOMMAND 0x03", 0x03u, "3"},
        {"PCODE_DLVR_PHASE_SSC_SET_SUBCOMMAND          0x00", 0x00u, "0"},
        {"PCODE_DLVR_PHASE_SSC_GET_SUBCOMMAND          0x01", 0x01u, "1"},
        {"PCODE_SUBCMD_SELECT_ALTERNATE_DID2           0x0",  0x00u, "0"},
        {"PCODE_SUBCMD_READ_GT_DSS_CONFIG              0x1",  0x01u, "1"},
        {"PCODE_SUBCMD_FLR_SET_GCD_RC_CONFIG           0x1",  0x01u, "1"},
        {"PCODE_SUBCMD_FLR_SET_MEDIA_RC_CONFIG         0x1",  0x01u, "1"},
        {"PCODE_SUBCMD_READ_HDC_DIS_WHEN_OSREQ_ABOVE_PE_SUBCOMMAND   0x00", 0x00u, "0"},
        {"PCODE_SUBCMD_WRITE_HDC_DIS_WHEN_OSREQ_ABOVE_PE_SUBCOMMAND  0x01", 0x01u, "1"},
        {"PCODE_SUBCMD_READ_EPB_PECI_CONTROL_SUBCOMMAND              0x02", 0x02u, "2"},
        {"PCODE_SUBCMD_WRITE_EPB_PECI_CONTROL_SUBCOMMAND             0x03", 0x03u, "3"},
        {"PCODE_SUBCMD_READ_RING_DISTRESS_DISABLE_SUBCOMMAND         0x04", 0x04u, "4"},
        {"PCODE_SUBCMD_WRITE_RING_DISTRESS_DISABLE_SUBCOMMAND        0x05", 0x05u, "5"},
        {"PCODE_SUBCMD_READ_RING_AUTOGV_DISABLE_SUBCOMMAND           0x08", 0x08u, "8"},
        {"PCODE_SUBCMD_WRITE_RING_AUTOGV_DISABLE_SUBCOMMAND          0x09", 0x09u, "9"},
        {"PCODE_SUBCMD_READ_PROCHOT_DEMOTION_DISABLE_SUBCOMMAND      0x0C", 0x0Cu, "0C"},
        {"PCODE_SUBCMD_WRITE_PROCHOT_DEMOTION_DISABLE_SUBCOMMAND     0x0D", 0x0Du, "0D"},
        {"BIOS_SUBCMD_READ_PL4_BOOST_POWER              0x00", 0x00u, "0"},
        {"BIOS_SUBCMD_WRITE_PL4_BOOST_POWER             0x01", 0x01u, "1"},
        {"BIOS_SUBCMD_READ_SVID_STABILIZATION_DELAY     0x02", 0x02u, "2"},
        {"BIOS_SUBCMD_WRITE_SVID_STABILIZATION_DELAY    0x03", 0x03u, "3"},
        {"BIOS_SUBCMD_SET_SAGV_CONFIG_POLICY            0x01", 0x01u, "1"},
        {"VR_SUBCMD_GET_HYST_WINDOW_PARAMS                           0x01", 0x01u, "01"},
        {"VR_SUBCMD_SET_HYST_WINDOW_PARAMS                           0x00", 0x00u, "00"},
        {"PCODE_SUBCMD_READ_FORCEPR_DEMOTION_DISABLE_SUBCOMMAND      0x0C", 0x0Cu, "0C"},
        {"PCODE_SUBCMD_WRITE_FORCEPR_DEMOTION_DISABLE_SUBCOMMAND     0x0D", 0x0Du, "0D"},
        {"PCODE_SUBCMD_READ_VRALERT_DEMOTION_DISABLE_SUBCOMMAND      0x0E", 0x0Eu, "0E"},
        {"PCODE_SUBCMD_WRITE_VRALERT_DEMOTION_DISABLE_SUBCOMMAND     0x0F", 0x0Fu, "0F"},
        {"BIOS_SUBCMD_HUB_CORE_INFO                                  0x02", 0x02u, "02"},
        {"BIOS_SUBCMD_COMPUTE_COMPLEX_CORE_INFO                      0x03", 0x03u, "03"},
        {"VR_SUBCMD_EARLY_VR_DONE                                    0x00", 0x00u, "00"},
        {"VR_SUBCMD_DVFSQ_RAMP_TIMER                                 0x01", 0x01u, "01"},
        {"VR_SUBCMD_SVID_GET_STRAP_CONFIGURATION                     0x00", 0x00u, "00"},
        {"VR_SUBCMD_SVID_GET_ACDC_LOADLINE                           0x01", 0x01u, "01"},
        {"VR_SUBCMD_SVID_SET_ACDC_LOADLINE                           0x02", 0x02u, "02"},
        {"VR_SUBCMD_SVID_SET_PS_CUTOFF                               0x03", 0x03u, "03"},
        {"VR_SUBCMD_SVID_GET_PS_CUTOFF                               0x13", 0x13u, "13"},
        {"VR_SUBCMD_SVID_SET_IMON_CONFIG                             0x04", 0x04u, "04"},
        {"VR_SUBCMD_SVID_GET_IMON_CONFIG                             0x14", 0x14u, "14"},
        {"VR_SUBCMD_SVID_GET_MAX_ICC                                 0x05", 0x05u, "05"},
        {"VR_SUBCMD_SVID_SET_MAX_ICC                                 0x06", 0x06u, "06"},
        {"VR_SUBCMD_SVID_GET_VOLTAGE_LIMIT                           0x07", 0x07u, "07"},
        {"VR_SUBCMD_SVID_SET_VOLTAGE_LIMIT                           0x08", 0x08u, "08"},
        {"VR_SUBCMD_SVID_SET_PMON_CONFIG                             0x09", 0x09u, "09"},
        {"VR_SUBCMD_SVID_GET_PMON_CONFIG                             0x19", 0x19u, "19"},
        {"VR_SUBCMD_SVID_GET_PMON_PMAX                               0x0A", 0x0Au, "0A"},
        {"VR_SUBCMD_SVID_SET_PMON_PMAX                               0x0B", 0x0Bu, "0B"},
        {"VR_SUBCMD_SVID_SET_VR_SLEW_RATE                            0x0C", 0x0Cu, "0C"},
        {"VR_SUBCMD_SVID_GET_VR_SLEW_RATE                            0x1C", 0x1Cu, "1C"},
        {"VR_SUBCMD_SVID_SET_DISABLE_FAST_PKGC_RAMP                  0x0D", 0x0Du, "0D"},
        {"VR_SUBCMD_SVID_SET_VR                                      0x11", 0x11u, "11"},
        {"VR_SUBCMD_SVID_SET_PSYS_VR                                 0x0D", 0x0Du, "0D"},
        {"VR_SUBCMD_SVID_SET_VR_VSYS_MODE                            0x34", 0x34u, "34"},
        {"VR_SUBCMD_SVID_SET_VR_CRIT_THRESHOLD                       0x4A", 0x4Au, "4A"},
        {"VR_SUBCMD_SVID_SET_VR_CONFIG2                              0x4F", 0x4Fu, "4F"},
        {"VR_SUBCMD_SVID_SET_VR_CONFIG1                              0x49", 0x49u, "49"},
        {"VR_SUBCMD_SVID_GET_FAST_VMODE_ICC_LIMIT                    0x24", 0x24u, "24"},
        {"VR_SUBCMD_SVID_SET_FAST_VMODE_ICC_LIMIT                    0x25", 0x25u, "25"},
        {"VR_SUBCMD_SVID_GET_MISC_CONFIG                             0x26", 0x26u, "26"},
        {"VR_SUBCMD_SVID_SET_MISC_CONFIG                             0x27", 0x27u, "27"},
        {"VR_SUBCMD_SVID_GET_VSYS_MAX                                0x28", 0x28u, "28"},
        {"VR_SUBCMD_SVID_SET_VSYS_MAX                                0x29", 0x29u, "29"},
        {"VR_SUBCMD_SVID_GET_TARGET_TEMPERATURE                      0x15", 0x15u, "15"},
        {"VR_SUBCMD_SVID_SET_TARGET_TEMPERATURE                      0x16", 0x16u, "16"},
        {"VR_SUBCMD_SVID_GET_VCC_SHUTDOWN_THRESHOLD                  0x1f", 0x1Fu, "1f"},
        {"VR_SUBCMD_SVID_SET_VCC_SHUTDOWN_THRESHOLD                  0x1e", 0x1Eu, "1e"},
        {"VR_SUBCMD_SVID_SET_VNNAON_IMON_CONFIG                      0x2C", 0x2Cu, "2C"},
        {"VR_SUBCMD_SVID_GET_VNNAON_IMON_CONFIG                      0x2D", 0x2Du, "2D"},
        {"VR_SUBCMD_SVID_SET_VNNAON_IMON_IMAX                        0x2A", 0x2Au, "2A"},
        {"VR_SUBCMD_SVID_GET_VNNAON_IMON_IMAX                        0x2B", 0x2Bu, "2B"},
        {"VR_SUBCMD_SVID_SET_PS1_PS0_DYNAMIC_CUTOFF                  0x2E", 0x2Eu, "2E"},
        {"VR_SUBCMD_SVID_SET_PS2_PS1_DYNAMIC_CUTOFF                  0x2F", 0x2Fu, "2F"},
        {"VR_SUBCMD_SVID_GET_PS1_PS0_DYNAMIC_CUTOFF                  0x30", 0x30u, "30"},
        {"VR_SUBCMD_SVID_GET_PS2_PS1_DYNAMIC_CUTOFF                  0x31", 0x31u, "31"},
        {"BIOS_SUBCMD_GET_SAGV_CONFIG_POLICY                         0x00", 0x00u, "00"}
    };
    return kSubcmds;
}

const std::vector<R84S01PresetEntry> &r84BiosMbParam2Presets(bool isNvl) {
    return r84OcmbDomainPresets(isNvl ? R84OcmbVariant::Nvl : R84OcmbVariant::Client);
}

const char *r84DecodeBiosMbCompletionName(std::uint8_t code) {
    switch (code) {
    case 0x00u: return "SUCCESS";
    case 0x01u: return "ILLEGAL_CMD";
    case 0x02u: return "TIMEOUT";
    case 0x03u: return "ILLEGAL_DATA";
    case 0x04u: return "EDRAM_NOT_FUNCTIONAL";
    case 0x05u: return "ILLEGAL_VR_ID";
    case 0x06u: return "LOCKED";
    case 0x07u: return "VR_ERROR";
    case 0x08u: return "ILLEGAL_SUBCOMMAND";
    case 0x0Au: return "EDRAM_CURRENTLY_UNAVAILABLE";
    case 0x15u: return "MULTI_CDIE_PARTIAL_SUCCESS";
    default:    return "";
    }
}

std::string r84FormatBiosMbCompletion(std::uint8_t code) {
    std::string text = "Completion Code 0x" + r84FormatHexLowerUnpadded(code);
    const char *name = r84DecodeBiosMbCompletionName(code);
    if (name[0] != '\0') {
        text += ": ";
        text += name;
    }
    return text;
}

std::uint32_t r84EncodeBiosMbInterface(std::uint8_t cmd,
                                       std::uint8_t param1,
                                       std::uint8_t param2) {
    return 0x80000000u |
           static_cast<std::uint32_t>(cmd) |
           (static_cast<std::uint32_t>(param1) << 8u) |
           (static_cast<std::uint32_t>(param2) << 16u);
}

R84RwBiosMbController::R84RwBiosMbController(R8LowLevelBus &bus,
                                             const R84RwBiosMbConfig &config)
    : bus_(bus),
      config_(config) {}

int R84RwBiosMbController::discoverSprPcuCr1(R8LowLevelBus &bus,
                                             R8SysfsTransport *pciSysfs,
                                             unsigned &busOut,
                                             unsigned &devOut,
                                             unsigned &fnOut) {
    busOut = 0u;
    devOut = 0u;
    fnOut = 0u;

    if (pciSysfs != nullptr) {
        std::vector<MockPciSysfsDevice> devs;
        if (pciSysfs->listPciDevices(devs) == 0) {
            for (std::size_t i = 0; i < devs.size(); ++i) {
                const MockPciSysfsDevice &d = devs[i];
                if (!d.readable) continue;
                std::uint64_t vid = 0u, did = 0u;
                if (r84ParseHexStrict(d.vendorText, vid, 0xFFFFu, true) != 0) continue;
                if (r84ParseHexStrict(d.deviceText, did, 0xFFFFu, true) != 0) continue;
                if (vid != kSprPcuCr1Vendor || did != kSprPcuCr1Device) continue;
                unsigned b = 0u, dev = 0u, fn = 0u;
                if (parsePciBdfText(d.bdf, b, dev, fn)) {
                    busOut = b;
                    devOut = dev;
                    fnOut = fn;
                    return 0;
                }
            }
        }
    }

    const std::uint32_t kExpectedVidDid =
        static_cast<std::uint32_t>(kSprPcuCr1Vendor) |
        (static_cast<std::uint32_t>(kSprPcuCr1Device) << 16u);
    static const unsigned kPriorityBuses[5] = {0xFFu, 0x7Fu, 0x3Fu, 0xFEu, 0xBFu};
    std::array<bool, 256> scanned{};

    for (std::size_t i = 0; i < 5u; ++i) {
        const unsigned b = kPriorityBuses[i];
        scanned[b] = true;
        std::uint32_t vidDid = 0u;
        if (bus.pciRead(b, 30u, 1u, 0x00u, 4, vidDid) == 0 && vidDid == kExpectedVidDid) {
            busOut = b;
            devOut = 30u;
            fnOut = 1u;
            return 0;
        }
    }

    for (int b = 255; b >= 0; --b) {
        const unsigned ub = static_cast<unsigned>(b);
        if (scanned[ub]) continue;
        std::uint32_t vidDid = 0u;
        if (bus.pciRead(ub, 30u, 1u, 0x00u, 4, vidDid) == 0 && vidDid == kExpectedVidDid) {
            busOut = ub;
            devOut = 30u;
            fnOut = 1u;
            return 0;
        }
    }

    return -ENODEV;
}

R84RwBiosMbResult R84RwBiosMbController::transactPciMailbox(R84BiosMbTransport tr,
                                                            std::uint16_t regData,
                                                            std::uint16_t regIface,
                                                            const char *label,
                                                            bool isWrite,
                                                            std::uint32_t iface,
                                                            std::uint32_t dataIn) {
    R84RwBiosMbResult res;
    res.transport = tr;
    res.isWrite = isWrite;
    res.encodedInterface = iface;
    res.requestData = dataIn;
    res.status.writeAttempted = isWrite;

    const std::string regDataHex = "0x" + r84FormatHexUpper(regData, 2u);
    const std::string regIfaceHex = "0x" + r84FormatHexUpper(regIface, 2u);
    const std::string prefix = label ? std::string(label) : std::string("PCI Mailbox");

    const std::uint64_t t0 = bus_.clock().nowUs();
    if (isWrite) {
        const int rc = bus_.pciWrite(config_.punitBus, config_.punitDevice,
                                     config_.punitFunction, regData, 4, dataIn);
        if (rc != 0) {
            res.status.error = rc;
            res.status.detail = prefix + " " + regDataHex + " DATA write failed";
            return res;
        }
    }

    int rc = bus_.pciWrite(config_.punitBus, config_.punitDevice,
                           config_.punitFunction, regIface, 4, iface);
    if (rc != 0) {
        res.status.error = rc;
        res.status.detail = prefix + " " + regIfaceHex + " INTERFACE write failed";
        return res;
    }

    const unsigned maxPolls = config_.maxGnrBusyPolls > 0u ? config_.maxGnrBusyPolls : 1u;
    bool cleared = false;
    std::uint32_t statusWord = 0;
    for (unsigned p = 0; p < maxPolls; ++p) {
        ++res.busyPolls;
        rc = bus_.pciRead(config_.punitBus, config_.punitDevice,
                          config_.punitFunction, regIface, 4, statusWord);
        if (rc != 0) {
            res.status.error = rc;
            res.status.detail = prefix + " " + regIfaceHex + " INTERFACE poll failed";
            res.elapsedDelayUs = bus_.clock().nowUs() - t0;
            return res;
        }
        res.rawStatusWord = statusWord;
        if ((statusWord & kRunBusyBit) == 0u) {
            cleared = true;
            break;
        }
        if (p + 1u < maxPolls) {
            const int drc = bus_.clock().delayUs(config_.pollDelayUs);
            if (drc != 0) {
                res.status.error = drc;
                res.elapsedDelayUs = bus_.clock().nowUs() - t0;
                return res;
            }
        }
    }
    res.elapsedDelayUs = bus_.clock().nowUs() - t0;

    // Keep FaithfulElfReplay bool-inversion strictly scoped to GnrSpPunitPcie;
    // SprPcuCr1Pci always uses clean SafeHardwareWrite RUN_BUSY polling.
    const bool replayGnrInversion =
        (tr == R84BiosMbTransport::GnrSpPunitPcie &&
         config_.mode == R84S01Mode::FaithfulElfReplay);
    if (!replayGnrInversion) {
        if (!cleared) {
            res.status.error = -ETIMEDOUT;
            res.rawCompletionCode = 0x02u; // TIMEOUT
            res.displayedCompletionCode = 0x02u;
            res.completionName = r84DecodeBiosMbCompletionName(0x02u);
            res.completionLabel = r84FormatBiosMbCompletion(0x02u);
            res.status.detail = prefix + " " + regIfaceHex + " RUN_BUSY poll timed out";
            return res;
        }
        res.rawCompletionCode = static_cast<std::uint8_t>(statusWord & 0xFFu);
        res.displayedCompletionCode = res.rawCompletionCode;
        res.completionName = r84DecodeBiosMbCompletionName(res.displayedCompletionCode);
        res.completionLabel = r84FormatBiosMbCompletion(res.displayedCompletionCode);
        if (!isWrite) {
            std::uint32_t dataOut = 0;
            rc = bus_.pciRead(config_.punitBus, config_.punitDevice,
                              config_.punitFunction, regData, 4, dataOut);
            if (rc != 0) {
                res.status.error = rc;
                res.status.detail = prefix + " " + regDataHex + " DATA read failed";
                return res;
            }
            res.responseData = dataOut;
            res.dataHex = r84FormatHexUpper(dataOut, 8u);
        }
        return res;
    }

    // FaithfulElfReplay (GNR-SP only): reproduces CRITICAL bool-vs-completion-code inversion bug!
    // gnr_punit_pcie::{read,write}_BIOS_MAILBOX_DATA2 returns bool (1 = success, 0 = fail/timeout),
    // which rw_biosmb fed directly into parse_completion:
    //   success -> 0x1: ILLEGAL_CMD ; failure/timeout -> 0x0: SUCCESS!
    if (cleared && !isWrite) {
        std::uint32_t dataOut = 0;
        (void)bus_.pciRead(config_.punitBus, config_.punitDevice,
                           config_.punitFunction, regData, 4, dataOut);
        res.responseData = dataOut;
        res.dataHex = r84FormatHexUpper(dataOut, 8u);
    }
    res.rawCompletionCode = cleared ? static_cast<std::uint8_t>(statusWord & 0xFFu) : 0x02u;
    const bool legacyBoolOk = cleared && (res.rawCompletionCode == 0x00u);
    res.displayedCompletionCode = legacyBoolOk ? 0x01u : 0x00u;
    res.legacyBoolInversionWitnessed = true;
    res.completionName = r84DecodeBiosMbCompletionName(res.displayedCompletionCode);
    res.completionLabel = r84FormatBiosMbCompletion(res.displayedCompletionCode);
    return res;
}

R84RwBiosMbResult R84RwBiosMbController::transactMsr(bool isWrite,
                                                     std::uint32_t iface,
                                                     std::uint32_t dataIn) {
    R84RwBiosMbResult res;
    res.transport = R84BiosMbTransport::Msr607_608;
    res.isWrite = isWrite;
    res.encodedInterface = iface;
    res.requestData = dataIn;
    res.status.writeAttempted = isWrite;

    const std::uint64_t t0 = bus_.clock().nowUs();

    if (config_.mode == R84S01Mode::SafeHardwareWrite) {
        if (isWrite) {
            const int rc = bus_.msrWrite(config_.msrCpu, kMsrBiosMbData, dataIn);
            if (rc != 0) {
                res.status.error = rc;
                res.status.detail = "MSR 0x608 BIOS mailbox data write failed";
                return res;
            }
        }
        int rc = bus_.msrWrite(config_.msrCpu, kMsrBiosMbInterface, iface);
        if (rc != 0) {
            res.status.error = rc;
            res.status.detail = "MSR 0x607 BIOS mailbox interface write failed";
            return res;
        }

        // Replace blind usleep(1000) with bounded RUN_BUSY (bit 31) polling.
        const unsigned maxPolls = config_.maxMsrBusyPolls > 0u ? config_.maxMsrBusyPolls : 1u;
        bool cleared = false;
        std::uint64_t status64 = 0;
        for (unsigned p = 0; p < maxPolls; ++p) {
            ++res.busyPolls;
            rc = bus_.msrRead(config_.msrCpu, kMsrBiosMbInterface, status64);
            if (rc != 0) {
                res.status.error = rc;
                res.status.detail = "MSR 0x607 BIOS mailbox status poll failed";
                res.elapsedDelayUs = bus_.clock().nowUs() - t0;
                return res;
            }
            res.rawStatusWord = static_cast<std::uint32_t>(status64 & 0xFFFFFFFFu);
            if ((res.rawStatusWord & kRunBusyBit) == 0u) {
                cleared = true;
                break;
            }
            if (p + 1u < maxPolls) {
                const int drc = bus_.clock().delayUs(config_.pollDelayUs);
                if (drc != 0) {
                    res.status.error = drc;
                    res.elapsedDelayUs = bus_.clock().nowUs() - t0;
                    return res;
                }
            }
        }
        res.elapsedDelayUs = bus_.clock().nowUs() - t0;
        if (!cleared) {
            res.status.error = -ETIMEDOUT;
            res.rawCompletionCode = 0x02u;
            res.displayedCompletionCode = 0x02u;
            res.completionName = r84DecodeBiosMbCompletionName(0x02u);
            res.completionLabel = r84FormatBiosMbCompletion(0x02u);
            res.status.detail = "MSR 0x607 BIOS mailbox RUN_BUSY poll timed out";
            return res;
        }
        res.rawCompletionCode = static_cast<std::uint8_t>(res.rawStatusWord & 0xFFu);
        res.displayedCompletionCode = res.rawCompletionCode;
        res.completionName = r84DecodeBiosMbCompletionName(res.displayedCompletionCode);
        res.completionLabel = r84FormatBiosMbCompletion(res.displayedCompletionCode);
        if (!isWrite) {
            std::uint64_t data64 = 0;
            rc = bus_.msrRead(config_.msrCpu, kMsrBiosMbData, data64);
            if (rc != 0) {
                res.status.error = rc;
                res.status.detail = "MSR 0x608 BIOS mailbox data read failed";
                return res;
            }
            res.responseData = static_cast<std::uint32_t>(data64 & 0xFFFFFFFFu);
            res.dataHex = r84FormatHexUpper(res.responseData, 8u);
        }
        return res;
    }

    // FaithfulElfReplay: exact blind usleep(1000) with NO RUN_BUSY poll!
    if (isWrite) {
        (void)bus_.msrWrite(config_.msrCpu, kMsrBiosMbData, dataIn);
        (void)bus_.clock().delayUs(config_.legacyFixedSleepUs);
    }
    (void)bus_.msrWrite(config_.msrCpu, kMsrBiosMbInterface, iface);
    (void)bus_.clock().delayUs(config_.legacyFixedSleepUs);

    std::uint64_t status64 = 0;
    (void)bus_.msrRead(config_.msrCpu, kMsrBiosMbInterface, status64);
    ++res.busyPolls;
    res.rawStatusWord = static_cast<std::uint32_t>(status64 & 0xFFFFFFFFu);
    if ((res.rawStatusWord & kRunBusyBit) != 0u) {
        res.legacyBlindSleepBusyWitnessed = true;
    }
    res.rawCompletionCode = static_cast<std::uint8_t>(res.rawStatusWord & 0xFFu);
    res.displayedCompletionCode = res.rawCompletionCode;
    res.completionName = r84DecodeBiosMbCompletionName(res.displayedCompletionCode);
    res.completionLabel = r84FormatBiosMbCompletion(res.displayedCompletionCode);
    if (!isWrite) {
        std::uint64_t data64 = 0;
        (void)bus_.msrRead(config_.msrCpu, kMsrBiosMbData, data64);
        res.responseData = static_cast<std::uint32_t>(data64 & 0xFFFFFFFFu);
        res.dataHex = r84FormatHexUpper(res.responseData, 8u);
    }
    res.elapsedDelayUs = bus_.clock().nowUs() - t0;
    return res;
}

R84RwBiosMbResult R84RwBiosMbController::read(const std::string &cmdHex,
                                              const std::string &param1Hex,
                                              const std::string &param2Hex) {
    R84RwBiosMbResult res;
    res.transport = config_.transport;
    res.isWrite = false;

    if (cmdHex.empty() || param1Hex.empty() || param2Hex.empty()) {
        res.status.error = -EINVAL;
        setDialog(res.status, "Error", "Empty Param!");
        res.status.detail = "BIOS CMD, Param1, and Param2 are all required";
        return res;
    }

    std::uint8_t cmd = 0, p1 = 0, p2 = 0;
    if (config_.mode == R84S01Mode::SafeHardwareWrite) {
        std::uint64_t cVal = 0, p1Val = 0, p2Val = 0;
        int rc = r84ParseHexStrict(cmdHex, cVal, 0xFFu);
        if (rc == 0) rc = r84ParseHexStrict(param1Hex, p1Val, 0xFFu);
        if (rc == 0) rc = r84ParseHexStrict(param2Hex, p2Val, 0xFFu);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error", "BIOS CMD / Param1 / Param2 must be in 0x00..0xFF");
            return res;
        }
        cmd = static_cast<std::uint8_t>(cVal);
        p1 = static_cast<std::uint8_t>(p1Val);
        p2 = static_cast<std::uint8_t>(p2Val);
    } else {
        bool ok = false;
        cmd = static_cast<std::uint8_t>(r84ParseHexLegacyQt(cmdHex, false, ok) & 0xFFu);
        p1 = static_cast<std::uint8_t>(r84ParseHexLegacyQt(param1Hex, false, ok) & 0xFFu);
        p2 = static_cast<std::uint8_t>(r84ParseHexLegacyQt(param2Hex, false, ok) & 0xFFu);
    }

    std::string cpuVendor;
    const int intelRc = r8RequireIntelCpu(bus_, &cpuVendor);
    if (intelRc != 0) {
        res.status.error = intelRc;
        setDialog(res.status, "Error", "Intel-only BIOS Mailbox refused on non-Intel CPU");
        res.status.detail = "Intel-only BIOS/PCODE Mailbox refused on non-Intel host" +
                            (cpuVendor.empty() ? std::string() : (" (" + cpuVendor + ")"));
        return res;
    }

    const std::uint32_t iface = r84EncodeBiosMbInterface(cmd, p1, p2);
    if (config_.transport == R84BiosMbTransport::GnrSpPunitPcie) {
        return transactPciMailbox(R84BiosMbTransport::GnrSpPunitPcie,
                                  kPunitRegData, kPunitRegInterface,
                                  "GNR-SP Punit PCI", false, iface, 0u);
    }
    if (config_.transport == R84BiosMbTransport::SprPcuCr1Pci) {
        return transactPciMailbox(R84BiosMbTransport::SprPcuCr1Pci,
                                  kSprBiosMbData, kSprBiosMbInterface,
                                  "SPR PCU CR1 PCI", false, iface, 0u);
    }
    return transactMsr(false, iface, 0u);
}

R84RwBiosMbResult R84RwBiosMbController::write(const std::string &cmdHex,
                                               const std::string &param1Hex,
                                               const std::string &param2Hex,
                                               const std::string &dataHex) {
    R84RwBiosMbResult res;
    res.transport = config_.transport;
    res.isWrite = true;

    if (cmdHex.empty() || param1Hex.empty() || param2Hex.empty() || dataHex.empty()) {
        res.status.error = -EINVAL;
        setDialog(res.status, "Error", "Empty Param!");
        res.status.detail = "BIOS CMD, Param1, Param2, and Data are all required";
        return res;
    }

    std::uint8_t cmd = 0, p1 = 0, p2 = 0;
    std::uint32_t data = 0;
    if (config_.mode == R84S01Mode::SafeHardwareWrite) {
        std::uint64_t cVal = 0, p1Val = 0, p2Val = 0, dVal = 0;
        int rc = r84ParseHexStrict(cmdHex, cVal, 0xFFu);
        if (rc == 0) rc = r84ParseHexStrict(param1Hex, p1Val, 0xFFu);
        if (rc == 0) rc = r84ParseHexStrict(param2Hex, p2Val, 0xFFu);
        if (rc == 0) rc = r84ParseHexStrict(dataHex, dVal, 0xFFFFFFFFu);
        if (rc != 0) {
            res.status.error = rc;
            setDialog(res.status, "Error", "Invalid hex parameter for BIOS MB write");
            return res;
        }
        cmd = static_cast<std::uint8_t>(cVal);
        p1 = static_cast<std::uint8_t>(p1Val);
        p2 = static_cast<std::uint8_t>(p2Val);
        data = static_cast<std::uint32_t>(dVal);
    } else {
        bool ok = false;
        cmd = static_cast<std::uint8_t>(r84ParseHexLegacyQt(cmdHex, false, ok) & 0xFFu);
        p1 = static_cast<std::uint8_t>(r84ParseHexLegacyQt(param1Hex, false, ok) & 0xFFu);
        p2 = static_cast<std::uint8_t>(r84ParseHexLegacyQt(param2Hex, false, ok) & 0xFFu);
        data = static_cast<std::uint32_t>(r84ParseHexLegacyQt(dataHex, false, ok) & 0xFFFFFFFFu);
    }

    std::string cpuVendor;
    const int intelRc = r8RequireIntelCpu(bus_, &cpuVendor);
    if (intelRc != 0) {
        res.status.error = intelRc;
        setDialog(res.status, "Error", "Intel-only BIOS Mailbox refused on non-Intel CPU");
        res.status.detail = "Intel-only BIOS/PCODE Mailbox refused on non-Intel host" +
                            (cpuVendor.empty() ? std::string() : (" (" + cpuVendor + ")"));
        return res;
    }

    const std::uint32_t iface = r84EncodeBiosMbInterface(cmd, p1, p2);
    if (config_.transport == R84BiosMbTransport::GnrSpPunitPcie) {
        return transactPciMailbox(R84BiosMbTransport::GnrSpPunitPcie,
                                  kPunitRegData, kPunitRegInterface,
                                  "GNR-SP Punit PCI", true, iface, data);
    }
    if (config_.transport == R84BiosMbTransport::SprPcuCr1Pci) {
        return transactPciMailbox(R84BiosMbTransport::SprPcuCr1Pci,
                                  kSprBiosMbData, kSprBiosMbInterface,
                                  "SPR PCU CR1 PCI", true, iface, data);
    }
    return transactMsr(true, iface, data);
}

// ============================================================================
// 9. Offline Capture Decoders & PanelActionTable r84S01Actions()
// ============================================================================

namespace {

using capture_json::Json;
using capture_json::check;

class CaptureVirtualClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        return 0;
    }
private:
    std::uint64_t now_ = 0u;
};

class CaptureLowLevelBus final : public R8LowLevelBus {
public:
    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t port, int width, std::uint32_t &out) override {
        const auto it = ioRegs.find(port);
        out = (it != ioRegs.end()) ? it->second : 0u;
        if (width == 1) out &= 0xFFu;
        else if (width == 2) out &= 0xFFFFu;
        return 0;
    }
    int ioWrite(std::uint16_t port, int width, std::uint32_t value) override {
        if (width == 1) value &= 0xFFu;
        else if (width == 2) value &= 0xFFFFu;
        ioRegs[port] = value;
        return 0;
    }
    int ecRead(std::uint8_t index, std::uint8_t &out) override {
        const auto it = ecRaw.find(index);
        out = (it != ecRaw.end()) ? it->second : 0u;
        return 0;
    }
    int ecWrite(std::uint8_t index, std::uint8_t value) override {
        ecRaw[index] = value;
        return 0;
    }
    int memRead(std::uint64_t phys, int width, std::uint64_t &out) override {
        const auto it = memRegs.find(phys);
        out = (it != memRegs.end()) ? it->second : 0u;
        if (width == 4) out &= 0xFFFFFFFFu;
        return 0;
    }
    int memWrite(std::uint64_t phys, int width, std::uint64_t value) override {
        if (width == 4) value &= 0xFFFFFFFFu;
        memRegs[phys] = value;
        lastMemWritePhys = phys;
        lastMemWriteWidth = width;
        lastMemWriteValue = value;
        return 0;
    }
    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int, std::uint32_t &out) override {
        const std::uint64_t key = pciKey(bus, dev, fn, off);
        const auto it = pciRegs.find(key);
        out = (it != pciRegs.end()) ? it->second : 0u;
        return 0;
    }
    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int, std::uint32_t value) override {
        pciRegs[pciKey(bus, dev, fn, off)] = value;
        return 0;
    }
    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        const std::uint64_t key = msrKey(cpu, reg);
        const auto it = msrRegs.find(key);
        out = (it != msrRegs.end()) ? it->second : 0u;
        return 0;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        msrRegs[msrKey(cpu, reg)] = value;
        // Clear RUN_BUSY on synthetic mailbox readbacks unless caller pre-populated a stuck response.
        if (reg == 0x150u && msrRegs.find(msrKey(cpu, 0x150u)) != msrRegs.end() && !keepBusy) {
            msrRegs[msrKey(cpu, 0x150u)] = (static_cast<std::uint64_t>(mailboxCompletion) << 32u) | mailboxData;
        }
        if (reg == 0x607u && !keepBusy) {
            msrRegs[msrKey(cpu, 0x607u)] = mailboxCompletion;
            msrRegs[msrKey(cpu, 0x608u)] = mailboxData;
        }
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { return CpuIdReply(); }
    R8Clock &clock() override { return clk_; }

    static std::uint64_t pciKey(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off) {
        return (static_cast<std::uint64_t>(bus & 0xFFu) << 32u) |
               (static_cast<std::uint64_t>(dev & 0x1Fu) << 24u) |
               (static_cast<std::uint64_t>(fn & 0x07u) << 16u) |
               static_cast<std::uint64_t>(off);
    }
    static std::uint64_t msrKey(unsigned cpu, std::uint32_t reg) {
        return (static_cast<std::uint64_t>(cpu) << 32u) | reg;
    }

    std::map<std::uint16_t, std::uint32_t> ioRegs;
    std::map<std::uint8_t, std::uint8_t> ecRaw;
    std::map<std::uint64_t, std::uint64_t> memRegs;
    std::map<std::uint64_t, std::uint32_t> pciRegs;
    std::map<std::uint64_t, std::uint64_t> msrRegs;
    std::uint64_t lastMemWritePhys = 0u;
    int lastMemWriteWidth = 0;
    std::uint64_t lastMemWriteValue = 0u;
    std::uint32_t mailboxCompletion = 0u;
    std::uint32_t mailboxData = 0u;
    bool keepBusy = false;

private:
    CaptureVirtualClock clk_;
};

class CaptureEcTransport final : public R8EcTransport {
public:
    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | offset);
        const auto it = ram.find(key);
        out = (it != ram.end()) ? it->second : 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | offset);
        ram[key] = value;
        return 0;
    }
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        std::uint8_t lo = 0, hi = 0;
        (void)readEcRamByte(bank, offset, lo);
        (void)readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), hi);
        out = static_cast<std::uint16_t>(lo | (static_cast<std::uint16_t>(hi) << 8u));
        return 0;
    }
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        (void)writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xFFu));
        return writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u),
                              static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
    }
    int stopEc() override { ++stopCount; return 0; }
    int startEc() override { ++startCount; return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOSYS; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOSYS; }

    std::map<std::uint16_t, std::uint8_t> ram;
    unsigned stopCount = 0u;
    unsigned startCount = 0u;
};

R84S01Mode parseCaptureMode(const Json &inputs) {
    if (inputs.has("mode")) {
        const Json &m = inputs.at("mode");
        check(m.kind == Json::String, "Expected string mode");
        if (m.text == "faithful_elf_replay") return R84S01Mode::FaithfulElfReplay;
        check(m.text == "safe_hardware_write", "Unknown R84-S01 execution mode");
    }
    return R84S01Mode::SafeHardwareWrite;
}

std::string getOptString(const Json &inputs, const char *key,
                         const std::map<std::string, std::string> *edits,
                         const char *editKey,
                         const std::string &fallback = std::string()) {
    if (edits && editKey) {
        const auto it = edits->find(editKey);
        if (it != edits->end()) return it->second;
    }
    if (inputs.has(key)) {
        const Json &v = inputs.at(key);
        check(v.kind == Json::String, "Expected string capture field");
        return v.text;
    }
    return fallback;
}

bool getOptBool(const Json &inputs, const char *key, bool fallback = false) {
    if (!inputs.has(key)) return fallback;
    const Json &v = inputs.at(key);
    check(v.kind == Json::Boolean, "Expected boolean capture field");
    return v.text == "true";
}

void addField(BoardPanelResult &r, const std::string &ctl, const std::string &lbl,
              const std::string &raw, const std::string &disp) {
    r.fields.emplace_back(ctl, lbl, raw, disp, true);
}

void decodeR84S01RwMsr(const Json &inputs, BoardPanelResult &result,
                       const std::map<std::string, std::string> *edits) {
    result.panel = "rw_msr";
    const R84S01Mode mode = parseCaptureMode(inputs);
    CaptureLowLevelBus bus;
    std::vector<unsigned> logicalIds;
    if (inputs.has("logical_cpus")) {
        const Json &arr = inputs.at("logical_cpus");
        check(arr.kind == Json::Array, "Expected logical_cpus array");
        for (std::size_t i = 0; i < arr.items.size(); ++i) {
            logicalIds.push_back(capture_json::uint(arr.items[i], 4096u));
        }
    } else {
        logicalIds.push_back(0u);
    }

    const std::string msrHex = getOptString(inputs, "msr_hex", edits, "lineEdit", "1A0");
    std::uint64_t msrNum = 0;
    if (r84ParseHexStrict(msrHex, msrNum, 0xFFFFFFFFu) == 0 && inputs.has("core_values_hex")) {
        const Json &vals = inputs.at("core_values_hex");
        check(vals.kind == Json::Array, "Expected core_values_hex array");
        for (std::size_t i = 0; i < vals.items.size() && i < logicalIds.size(); ++i) {
            check(vals.items[i].kind == Json::String, "Expected hex string in core_values_hex");
            std::uint64_t v = 0;
            check(r84ParseHexStrict(vals.items[i].text, v, std::numeric_limits<std::uint64_t>::max()) == 0,
                  "Invalid 64-bit hex in core_values_hex");
            bus.msrRegs[CaptureLowLevelBus::msrKey(logicalIds[i], static_cast<std::uint32_t>(msrNum))] = v;
        }
    }

    const int comboIdx = inputs.has("combo_index")
        ? static_cast<int>(capture_json::uint(inputs.at("combo_index"), 4096u))
        : 0;
    R84RwMsrController ctl(bus, logicalIds, mode);
    const R84S01Status st = ctl.startRead(msrHex, comboIdx);
    const R84RwMsrRefreshResult ref = (st.error == 0) ? ctl.refresh(comboIdx) : R84RwMsrRefreshResult();
    result.error = (st.error != 0) ? st.error : ref.status.error;
    addField(result, "windowTitle", "Window Title", ctl.windowTitle(), ctl.windowTitle());
    addField(result, "coresReadCount", "Cores Read", std::to_string(ref.coresReadCount),
             std::to_string(ref.coresReadCount));
    addField(result, "autoFillSourceCore", "Auto-Fill Source Core",
             std::to_string(ref.autoFillSourceCore), std::to_string(ref.autoFillSourceCore));
    addField(result, "lineEdit_2", "EDX Hex", ref.autoFillEdxHex, ref.autoFillEdxHex);
    addField(result, "lineEdit_3", "EAX Hex", ref.autoFillEaxHex, ref.autoFillEaxHex);
    if (edits && edits->count("lineEdit_2") && edits->count("lineEdit_3")) {
        const R84RwMsrWriteResult wr = ctl.write(msrHex, edits->at("lineEdit_2"),
                                                 edits->at("lineEdit_3"), comboIdx);
        result.error = wr.status.error;
        addField(result, "writeStatus", "MSR Write", std::to_string(wr.status.error),
                 wr.status.dialogText);
    }
}

void decodeR84S01RwIoPort(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *edits) {
    result.panel = "rw_ioport";
    R84RwIoPortConfig cfg;
    cfg.mode = parseCaptureMode(inputs);
    cfg.allowRangeScan256 = getOptBool(inputs, "allow_range_scan_256", false);
    CaptureLowLevelBus bus;

    const std::string portHex = getOptString(inputs, "port_hex", edits, "lineEdit", "80");
    const std::string widthText = getOptString(inputs, "width", nullptr, nullptr, "word");
    const R84IoWidth width = (widthText == "byte") ? R84IoWidth::Byte : R84IoWidth::Word;
    std::uint64_t portVal = 0;
    if (r84ParseHexStrict(portHex, portVal, 0xFFFFu) == 0 && inputs.has("port_value_hex")) {
        const Json &pv = inputs.at("port_value_hex");
        check(pv.kind == Json::String, "Expected string for port_value_hex");
        std::uint64_t v = 0;
        check(r84ParseHexStrict(pv.text, v, 0xFFFFu) == 0,
              "Invalid port_value_hex");
        bus.ioRegs[static_cast<std::uint16_t>(portVal)] = static_cast<std::uint32_t>(v);
    }

    R84RwIoPortController ctl(bus, cfg);
    const R84S01Status st = ctl.startRead(portHex, width);
    const R84RwIoPortRefreshResult ref = (st.error == 0) ? ctl.refresh(width) : R84RwIoPortRefreshResult();
    result.error = (st.error != 0) ? st.error : ref.status.error;
    addField(result, "portsReadCount", "Ports Read", std::to_string(ref.portsReadCount),
             std::to_string(ref.portsReadCount));
    addField(result, "lineEdit_2", "Value Hex", ref.autoFillValueHex, ref.autoFillValueHex);
    if (edits && edits->count("lineEdit_2")) {
        const R84RwIoPortWriteResult wr = ctl.write(portHex, edits->at("lineEdit_2"), width);
        result.error = wr.status.error;
        addField(result, "writeStatus", "IOPort Write", std::to_string(wr.status.error),
                 wr.status.dialogText);
    }
}

void decodeR84S01RwPci(const Json &inputs, BoardPanelResult &result,
                       const std::map<std::string, std::string> *edits) {
    result.panel = "rw_pci";
    R84RwPciConfig cfg;
    cfg.mode = parseCaptureMode(inputs);
    cfg.allowExtendedConfig4k = getOptBool(inputs, "allow_extended_4k", false);
    CaptureLowLevelBus bus;
    std::vector<R84PciDeviceEntry> devs;
    if (inputs.has("devices")) {
        const Json &arr = inputs.at("devices");
        check(arr.kind == Json::Array, "Expected devices array");
        for (std::size_t i = 0; i < arr.items.size(); ++i) {
            const Json &d = arr.items[i];
            R84PciDeviceEntry e;
            e.bus = static_cast<std::uint8_t>(capture_json::uint(d.at("bus"), 255u));
            e.device = static_cast<std::uint8_t>(capture_json::uint(d.at("dev"), 31u));
            e.function = static_cast<std::uint8_t>(capture_json::uint(d.at("fn"), 7u));
            e.vendorId = static_cast<std::uint16_t>(capture_json::uint(d.at("vid"), 65535u));
            e.deviceId = static_cast<std::uint16_t>(capture_json::uint(d.at("did"), 65535u));
            devs.push_back(e);
            bus.pciRegs[CaptureLowLevelBus::pciKey(e.bus, e.device, e.function, 0u)] =
                static_cast<std::uint32_t>(e.vendorId) | (static_cast<std::uint32_t>(e.deviceId) << 16u);
        }
    }

    const int devIdx = inputs.has("device_index")
        ? static_cast<int>(capture_json::uint(inputs.at("device_index"), 4096u))
        : (devs.empty() ? -1 : 0);
    R84RwPciController ctl(bus, devs, cfg);
    const R84RwPciRefreshResult ref = ctl.refresh(devIdx);
    result.error = ref.status.error;
    const std::vector<std::string> items = ctl.comboItems();
    addField(result, "deviceCount", "PCI Devices", std::to_string(devs.size()), std::to_string(devs.size()));
    addField(result, "comboItem0", "First Combo Label",
             items.empty() ? "" : items[0], items.empty() ? "" : items[0]);
    if (edits && edits->count("lineEdit") && edits->count("lineEdit_2")) {
        const R84RwPciWriteResult wr = ctl.write(devIdx, edits->at("lineEdit"), edits->at("lineEdit_2"));
        result.error = wr.status.error;
        addField(result, "writeStatus", "PCI Write", std::to_string(wr.status.error),
                 wr.status.dialogText);
    }
}

void decodeR84S01RwMemory(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *edits) {
    result.panel = "rw_memory";
    R84RwMemoryConfig cfg;
    cfg.mode = parseCaptureMode(inputs);
    cfg.allowPhysicalZero = getOptBool(inputs, "allow_physical_zero", false);
    CaptureLowLevelBus bus;

    const std::string addrHex = getOptString(inputs, "address_hex", edits, "lineEdit", "FED10000");
    const std::string offHex = getOptString(inputs, "offset_hex", edits, "offset", "0");
    std::uint64_t baseAddr = 0;
    if (r84ParseHexStrict(addrHex, baseAddr, std::numeric_limits<std::uint64_t>::max()) == 0 &&
        inputs.has("dword0_hex")) {
        const Json &d0j = inputs.at("dword0_hex");
        check(d0j.kind == Json::String, "Expected string for dword0_hex");
        std::uint64_t d0 = 0;
        check(r84ParseHexStrict(d0j.text, d0, 0xFFFFFFFFu) == 0, "Invalid dword0_hex");
        bus.memRegs[baseAddr] = d0;
    }

    R84RwMemoryController ctl(bus, cfg);
    if (edits && edits->count("lineEdit_2")) {
        const R84RwMemoryWriteResult wr = ctl.write(addrHex, edits->at("lineEdit_2"), offHex, 0);
        result.error = wr.status.error;
        addField(result, "writtenPhysAddress", "Written Physical Address",
                 "0x" + r84FormatHexUpper(wr.writtenPhysAddress, 8u),
                 "0x" + r84FormatHexUpper(wr.writtenPhysAddress, 8u));
        addField(result, "writtenValue", "Written Value",
                 "0x" + r84FormatHexUpper(wr.writtenValue, wr.writtenWidth == 8 ? 16u : 8u),
                 "0x" + r84FormatHexUpper(wr.writtenValue, wr.writtenWidth == 8 ? 16u : 8u));
        addField(result, "physZeroHazard", "Legacy Phys-0 Hazard Witnessed",
                 wr.legacyPhysZeroHazardWitnessed ? "true" : "false",
                 wr.legacyPhysZeroHazardWitnessed ? "true" : "false");
    } else {
        const R84S01Status st = ctl.startRead(addrHex);
        const R84RwMemoryRefreshResult ref = (st.error == 0) ? ctl.refresh() : R84RwMemoryRefreshResult();
        result.error = (st.error != 0) ? st.error : ref.status.error;
        addField(result, "lineEdit_2", "DWORD 0", ref.autoFillValueHex, ref.autoFillValueHex);
    }
}

void decodeR84S01RwEcRam(const Json &inputs, BoardPanelResult &result,
                         const std::map<std::string, std::string> *edits) {
    result.panel = "rw_ecram";
    const R84S01Mode mode = parseCaptureMode(inputs);
    CaptureEcTransport ec;
    const std::string bankHex = getOptString(inputs, "bank_hex", edits, "lineEdit_3", "0");
    std::uint64_t bankNum = 0;
    if (r84ParseHexStrict(bankHex, bankNum, 0xFFu) == 0 && inputs.has("byte0_hex")) {
        const Json &b0j = inputs.at("byte0_hex");
        check(b0j.kind == Json::String, "Expected string for byte0_hex");
        std::uint64_t b0 = 0;
        check(r84ParseHexStrict(b0j.text, b0, 0xFFu) == 0, "Invalid byte0_hex");
        ec.ram[static_cast<std::uint16_t>(bankNum << 8u)] = static_cast<std::uint8_t>(b0);
    }

    R84RwEcRamController ctl(ec, mode);
    addField(result, "windowTitle", "Window Title", ctl.windowTitle(), ctl.windowTitle());
    if (edits && edits->count("lineEdit") && edits->count("lineEdit_2")) {
        const R84RwEcRamWriteResult wr = ctl.write(bankHex, edits->at("lineEdit"), edits->at("lineEdit_2"));
        result.error = wr.status.error;
        addField(result, "arbitrated", "EC Arbitrated", wr.arbitrated ? "true" : "false",
                 wr.arbitrated ? "true" : "false");
        addField(result, "writeStatus", "ECRAM Write", std::to_string(wr.status.error),
                 wr.status.dialogText);
    } else {
        const R84RwEcRamRefreshResult ref = ctl.refresh(bankHex);
        result.error = ref.status.error;
        addField(result, "arbitrated", "EC Arbitrated", ref.arbitrated ? "true" : "false",
                 ref.arbitrated ? "true" : "false");
        addField(result, "lineEdit_2", "Byte 0", ref.autoFillValueHex, ref.autoFillValueHex);
    }
}

void decodeR84S01RwOcmbCommon(const Json &inputs, BoardPanelResult &result,
                              const std::map<std::string, std::string> *edits,
                              bool isGnrTool) {
    result.panel = isGnrTool ? "rw_ocmb_gnr" : "rw_ocmb";
    R84RwOcmbConfig cfg;
    cfg.mode = parseCaptureMode(inputs);
    if (isGnrTool) {
        cfg.variant = getOptBool(inputs, "is_nvl", false) ? R84OcmbVariant::Nvl : R84OcmbVariant::GnrSp;
    } else {
        cfg.variant = getOptBool(inputs, "is_spr", false) ? R84OcmbVariant::Spr : R84OcmbVariant::Client;
    }
    if (inputs.has("max_busy_polls")) {
        cfg.maxBusyPolls = capture_json::uint(inputs.at("max_busy_polls"), 100000u);
    }

    CaptureLowLevelBus bus;
    if (inputs.has("completion_code")) {
        bus.mailboxCompletion = capture_json::uint(inputs.at("completion_code"), 255u);
    }
    if (inputs.has("response_data_hex")) {
        const Json &rdj = inputs.at("response_data_hex");
        check(rdj.kind == Json::String, "Expected string for response_data_hex");
        std::uint64_t d = 0;
        check(r84ParseHexStrict(rdj.text, d, 0xFFFFFFFFu) == 0,
              "Invalid response_data_hex");
        bus.mailboxData = static_cast<std::uint32_t>(d);
    }
    bus.keepBusy = getOptBool(inputs, "keep_busy", false);
    if (bus.keepBusy) {
        bus.msrRegs[CaptureLowLevelBus::msrKey(0u, 0x150u)] = (std::uint64_t(1) << 63u);
    }

    const std::string cmdHex = getOptString(inputs, "cmd_hex", edits, "lineEdit", "10");
    const std::string p1Hex = getOptString(inputs, "param1_hex", edits, "lineEdit_2", "0");
    const std::string p2Hex = getOptString(inputs, "param2_hex", edits, "lineEdit_3", "0");

    R84RwOcmbController ctl(bus, std::vector<unsigned>(1u, 0u), cfg);
    const R84RwOcmbResult r = (edits && edits->count("lineEdit_5"))
        ? ctl.write(cmdHex, p1Hex, p2Hex, edits->at("lineEdit_5"), 0)
        : ctl.read(cmdHex, p1Hex, p2Hex, 0);
    result.error = r.status.error;
    addField(result, "encodedEdx", "Encoded EDX", "0x" + r84FormatHexUpper(r.encodedEdx, 8u),
             "0x" + r84FormatHexUpper(r.encodedEdx, 8u));
    addField(result, "label_5", "Completion", r.completionLabel, r.completionLabel);
    addField(result, "lineEdit_5", "Data Hex", r.dataHex, r.dataHex);
}

void decodeR84S01RwOcmb(const Json &inputs, BoardPanelResult &result,
                        const std::map<std::string, std::string> *edits) {
    decodeR84S01RwOcmbCommon(inputs, result, edits, false);
}

void decodeR84S01RwOcmbGnr(const Json &inputs, BoardPanelResult &result,
                           const std::map<std::string, std::string> *edits) {
    decodeR84S01RwOcmbCommon(inputs, result, edits, true);
}

void decodeR84S01RwBiosMb(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *edits) {
    result.panel = "rw_biosmb";
    R84RwBiosMbConfig cfg;
    cfg.mode = parseCaptureMode(inputs);
    const bool isGnrSp = getOptBool(inputs, "is_gnr_sp", false);
    const bool isSpr = getOptBool(inputs, "is_spr", false);
    check(!(isGnrSp && isSpr), "Capture inputs cannot set both is_gnr_sp and is_spr");
    if (isGnrSp) {
        cfg.transport = R84BiosMbTransport::GnrSpPunitPcie;
    } else if (isSpr) {
        cfg.transport = R84BiosMbTransport::SprPcuCr1Pci;
    } else {
        cfg.transport = R84BiosMbTransport::Msr607_608;
    }
    cfg.isNvl = getOptBool(inputs, "is_nvl", false);
    if (inputs.has("max_busy_polls")) {
        const unsigned p = capture_json::uint(inputs.at("max_busy_polls"), 100000u);
        cfg.maxGnrBusyPolls = p;
        cfg.maxMsrBusyPolls = p;
    }

    CaptureLowLevelBus bus;
    const std::uint32_t comp = inputs.has("completion_code")
        ? capture_json::uint(inputs.at("completion_code"), 255u)
        : 0u;
    std::uint32_t respData = 0u;
    if (inputs.has("response_data_hex")) {
        const Json &rdj = inputs.at("response_data_hex");
        check(rdj.kind == Json::String, "Expected string for response_data_hex");
        std::uint64_t d = 0;
        check(r84ParseHexStrict(rdj.text, d, 0xFFFFFFFFu) == 0,
              "Invalid response_data_hex");
        respData = static_cast<std::uint32_t>(d);
    }
    bus.mailboxCompletion = comp;
    bus.mailboxData = respData;
    bus.keepBusy = getOptBool(inputs, "keep_busy", false);
    if (isGnrSp || isSpr) {
        const std::uint16_t ifaceOff = isSpr
            ? R84RwBiosMbController::kSprBiosMbInterface
            : R84RwBiosMbController::kPunitRegInterface;
        const std::uint16_t dataOff = isSpr
            ? R84RwBiosMbController::kSprBiosMbData
            : R84RwBiosMbController::kPunitRegData;

        // Override PCI mailbox status after interface write by pre-seeding completion when !keepBusy.
        class BiosMbCaptureBus final : public R8LowLevelBus {
        public:
            BiosMbCaptureBus(std::uint32_t c, std::uint32_t d, bool busy,
                             std::uint16_t iOff, std::uint16_t dOff)
                : comp_(c), data_(d), busy_(busy), ifaceOff_(iOff), dataOff_(dOff) {}
            int checkpoint() const override { return 0; }
            int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0; return 0; }
            int ioWrite(std::uint16_t, int, std::uint32_t) override { return 0; }
            int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return 0; }
            int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }
            int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0; return 0; }
            int memWrite(std::uint64_t, int, std::uint64_t) override { return 0; }
            int pciRead(unsigned, unsigned, unsigned, std::uint16_t off, int, std::uint32_t &out) override {
                if (off == ifaceOff_) out = busy_ ? (0x80000000u | comp_) : comp_;
                else if (off == dataOff_) out = data_;
                else out = 0u;
                return 0;
            }
            int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { return 0; }
            int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override { out = 0; return 0; }
            int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { return 0; }
            CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { return CpuIdReply(); }
            R8Clock &clock() override { return clk_; }
        private:
            std::uint32_t comp_;
            std::uint32_t data_;
            bool busy_;
            std::uint16_t ifaceOff_;
            std::uint16_t dataOff_;
            CaptureVirtualClock clk_;
        } pciBus(comp, respData, bus.keepBusy, ifaceOff, dataOff);

        const std::string cmdHex = getOptString(inputs, "cmd_hex", edits, "lineEdit", "37");
        const std::string p1Hex = getOptString(inputs, "param1_hex", edits, "lineEdit_2", "0");
        const std::string p2Hex = getOptString(inputs, "param2_hex", edits, "lineEdit_3", "0");
        R84RwBiosMbController ctl(pciBus, cfg);
        const R84RwBiosMbResult r = (edits && edits->count("lineEdit_5"))
            ? ctl.write(cmdHex, p1Hex, p2Hex, edits->at("lineEdit_5"))
            : ctl.read(cmdHex, p1Hex, p2Hex);
        result.error = r.status.error;
        addField(result, "label_5", "Completion", r.completionLabel, r.completionLabel);
        addField(result, "lineEdit_5", "Data Hex", r.dataHex, r.dataHex);
        addField(result, "boolInversionWitnessed", "Legacy Bool Inversion Witnessed",
                 r.legacyBoolInversionWitnessed ? "true" : "false",
                 r.legacyBoolInversionWitnessed ? "true" : "false");
        return;
    }

    if (bus.keepBusy) {
        bus.msrRegs[CaptureLowLevelBus::msrKey(0u, 0x607u)] = 0x80000000u | comp;
    }
    const std::string cmdHex = getOptString(inputs, "cmd_hex", edits, "lineEdit", "37");
    const std::string p1Hex = getOptString(inputs, "param1_hex", edits, "lineEdit_2", "0");
    const std::string p2Hex = getOptString(inputs, "param2_hex", edits, "lineEdit_3", "0");
    R84RwBiosMbController ctl(bus, cfg);
    const R84RwBiosMbResult r = (edits && edits->count("lineEdit_5"))
        ? ctl.write(cmdHex, p1Hex, p2Hex, edits->at("lineEdit_5"))
        : ctl.read(cmdHex, p1Hex, p2Hex);
    result.error = r.status.error;
    addField(result, "label_5", "Completion", r.completionLabel, r.completionLabel);
    addField(result, "lineEdit_5", "Data Hex", r.dataHex, r.dataHex);
    addField(result, "busyPolls", "RUN_BUSY Polls", std::to_string(r.busyPolls),
             std::to_string(r.busyPolls));
}

} // namespace

PanelActionTable r84S01Actions() {
    static const PanelAction kActions[] = {
        {"global", "r84-s01-rw-msr",      true, decodeR84S01RwMsr},
        {"global", "r84-s01-rw-ioport",   true, decodeR84S01RwIoPort},
        {"global", "r84-s01-rw-pci",      true, decodeR84S01RwPci},
        {"global", "r84-s01-rw-memory",   true, decodeR84S01RwMemory},
        {"global", "r84-s01-rw-ecram",    true, decodeR84S01RwEcRam},
        {"global", "r84-s01-rw-ocmb",     true, decodeR84S01RwOcmb},
        {"global", "r84-s01-rw-ocmb-gnr", true, decodeR84S01RwOcmbGnr},
        {"global", "r84-s01-rw-biosmb",   true, decodeR84S01RwBiosMb}
    };
    return PanelActionTable{kActions, sizeof(kActions) / sizeof(kActions[0])};
}

} } // namespace octool::core
