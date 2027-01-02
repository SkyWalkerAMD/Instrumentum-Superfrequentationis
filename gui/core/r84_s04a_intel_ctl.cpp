// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s04a_intel_ctl.h"

#include "board_qt_integer.h"
#include "board_qt_number.h"
#include "bounded_json.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

namespace octool { namespace core {

namespace r84_s04a {

namespace {

static_assert(sizeof(float) == 4u, "IEEE-754 32-bit float required");

// ---------------------------------------------------------------------------
// Strict C++11 numeric, endian & bitfield helpers (zero UB, zero warnings)
// ---------------------------------------------------------------------------

inline std::uint64_t makeMask64(unsigned lo, unsigned hi) {
    if (lo >= 64u || hi < lo) return 0ULL;
    const unsigned clampedHi = hi >= 64u ? 63u : hi;
    const unsigned width = clampedHi - lo + 1u;
    if (width >= 64u) return ~0ULL;
    return ((UINT64_C(1) << width) - UINT64_C(1)) << lo;
}

inline std::uint64_t insertBits64(std::uint64_t orig, unsigned lo, unsigned hi, std::uint64_t value) {
    const std::uint64_t mask = makeMask64(lo, hi);
    if (mask == 0ULL) return orig;
    return (orig & ~mask) | ((value << lo) & mask);
}

inline void writeLe16(std::vector<std::uint8_t> &buf, std::size_t off, std::uint16_t v) {
    buf[off] = static_cast<std::uint8_t>(v & 0xffu);
    buf[off + 1u] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
}

inline std::uint16_t readLe16(const std::vector<std::uint8_t> &buf, std::size_t off) {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(buf[off]) |
        (static_cast<std::uint16_t>(buf[off + 1u]) << 8));
}

inline void writeLe32(std::vector<std::uint8_t> &buf, std::size_t off, std::uint32_t v) {
    buf[off] = static_cast<std::uint8_t>(v & 0xffu);
    buf[off + 1u] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
    buf[off + 2u] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
    buf[off + 3u] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
}

inline std::uint32_t readLe32(const std::vector<std::uint8_t> &buf, std::size_t off) {
    return static_cast<std::uint32_t>(buf[off]) |
           (static_cast<std::uint32_t>(buf[off + 1u]) << 8) |
           (static_cast<std::uint32_t>(buf[off + 2u]) << 16) |
           (static_cast<std::uint32_t>(buf[off + 3u]) << 24);
}

inline void writeLeFloat(std::vector<std::uint8_t> &buf, std::size_t off, float f) {
    std::uint32_t bits = 0u;
    std::memcpy(&bits, &f, sizeof(bits));
    writeLe32(buf, off, bits);
}

inline float readLeFloat(const std::vector<std::uint8_t> &buf, std::size_t off) {
    const std::uint32_t bits = readLe32(buf, off);
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

std::string trimAscii(const std::string &s) {
    std::size_t start = skipBoardQtSpace(s, 0u);
    std::size_t end = s.size();
    while (end > start) {
        const std::size_t next = skipBoardQtSpace(s, end - 1u);
        if (next == end) --end;
        else break;
    }
    return s.substr(start, end - start);
}

bool parseStrictDouble(const std::string &text, double &out) {
    out = 0.0;
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return false;
    std::istringstream in(trimmed);
    in.imbue(std::locale::classic());
    double v = 0.0;
    if (!(in >> v)) return false;
    if (in.rdbuf()->sgetc() != std::char_traits<char>::eof()) return false;
    if (!std::isfinite(v)) return false;
    out = v;
    return true;
}

bool parseStrictInt(const std::string &text, int &out) {
    out = 0;
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return false;
    std::size_t pos = 0u;
    bool neg = false;
    if (trimmed[pos] == '+') ++pos;
    else if (trimmed[pos] == '-') { neg = true; ++pos; }
    if (pos >= trimmed.size()) return false;
    const std::uint64_t limit = neg ? UINT64_C(2147483648) : UINT64_C(2147483647);
    std::uint64_t val = 0u;
    while (pos < trimmed.size()) {
        const char c = trimmed[pos++];
        if (c < '0' || c > '9') return false;
        val = val * 10u + static_cast<std::uint64_t>(c - '0');
        if (val > limit) return false;
    }
    if (neg) {
        out = (val == UINT64_C(2147483648)) ? std::numeric_limits<int>::min()
                                            : -static_cast<int>(val);
    } else {
        out = static_cast<int>(val);
    }
    return true;
}

bool parseStrictUInt64(const std::string &text, std::uint64_t &out) {
    out = 0u;
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return false;
    std::size_t pos = 0u;
    if (trimmed[pos] == '+') ++pos;
    if (pos >= trimmed.size()) return false;
    std::uint64_t val = 0u;
    while (pos < trimmed.size()) {
        const char c = trimmed[pos++];
        if (c < '0' || c > '9') return false;
        const std::uint64_t d = static_cast<std::uint64_t>(c - '0');
        if (val > (std::numeric_limits<std::uint64_t>::max() - d) / 10u) return false;
        val = val * 10u + d;
    }
    out = val;
    return true;
}

bool parseHexUInt16(const std::string &hexText, std::uint16_t &out) {
    out = 0u;
    const std::string t = trimAscii(hexText);
    if (t.empty()) return false;
    std::size_t pos = 0u;
    if (t.size() >= 2u && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) pos = 2u;
    if (pos >= t.size()) return false;
    std::uint32_t acc = 0u;
    for (; pos < t.size(); ++pos) {
        const char c = t[pos];
        unsigned d = 16u;
        if (c >= '0' && c <= '9') d = static_cast<unsigned>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<unsigned>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = static_cast<unsigned>(c - 'A' + 10);
        else return false;
        acc = (acc << 4) | d;
        if (acc > 0xffffu) return false;
    }
    out = static_cast<std::uint16_t>(acc);
    return true;
}

std::string formatDoubleCsv(double v) {
    return boardQtNumber(v);
}

std::uint32_t encodeOcmbVoltageStep(double mv) {
    const double steps = mv / kOcmbVidScaleMv;
    if (!std::isfinite(steps) || steps <= 0.0) return 0u;
    const double clamped = steps > 4095.0 ? 4095.0 : steps;
    return static_cast<std::uint32_t>(std::floor(clamped + 0.5));
}

// Exact ELF cvttsd2si truncation used by set_max_voltage_limit (0x38db20) and
// intel_ctl6::on_pushButton_clicked (0x62249b / 0x622785).
std::uint32_t encodeOcmbVoltageStepTrunc(double mv) {
    const double steps = mv / kOcmbVidScaleMv;
    if (!std::isfinite(steps) || steps <= 0.0) return 0u;
    if (steps >= 4095.0) return 4095u;
    return static_cast<std::uint32_t>(static_cast<int>(steps));
}

std::uint32_t encodeOcmbVLimitTrunc(std::uint32_t mv) {
    if (mv == 0u) return 0u;
    const double steps = static_cast<double>(mv) / kOcmbVidScaleMv;
    if (!std::isfinite(steps) || steps <= 0.0) return 0u;
    if (steps >= static_cast<double>(0x00ffffffu)) return 0x00ffffffu;
    return static_cast<std::uint32_t>(static_cast<int>(steps));
}

int perCoreOverrideEnable(R8LowLevelBus &bus, unsigned maxPolls);

int writeOcmbNvlGlobalOffsetRaw(R8LowLevelBus &bus,
                                std::uint32_t cmdEdx,
                                int offsetMv,
                                unsigned maxOcmbPolls) {
    // Exact ELF set_percore_nvl_global_offset (0x3954e0 / 0x3956b0):
    //   scaled = offsetMv * 0xfa000 (1024000); steps = scaled / 1000000
    //   isNeg = (scaled <= -1000000) -> bit 31 set
    //   eax = ((steps & 0x3ff) << 21) | (isNeg ? 0x80000000u : 0u)
    //   On statusByte 0x04 or 0x12 while retrySteps > 0: step down by 10 (bounded).
    const int rcEn = perCoreOverrideEnable(bus, maxOcmbPolls);
    if (rcEn != 0) return rcEn;

    const std::int64_t scaled = static_cast<std::int64_t>(offsetMv) * INT64_C(1024000);
    int steps = static_cast<int>(scaled / INT64_C(1000000));
    const bool isNeg = (scaled <= INT64_C(-1000000));
    std::uint32_t eax = ((static_cast<std::uint32_t>(steps) & 0x3ffu) << 21) |
                        (isNeg ? 0x80000000u : 0u);
    int retrySteps = isNeg ? static_cast<int>(static_cast<std::uint32_t>(steps) & 0x3ffu) : steps;

    R8OcmbMailbox mb(bus, maxOcmbPolls);
    OcmbResult r = mb.transact(0u, cmdEdx, eax, true, true);
    if (r.error != 0) return r.error;

    for (unsigned attempt = 0u; attempt < 64u; ++attempt) {
        if ((r.statusByte != 0x04u && r.statusByte != 0x12u) || retrySteps <= 0) {
            break;
        }
        retrySteps -= 10;
        eax = (eax & 0x801fffffu) | ((static_cast<std::uint32_t>(retrySteps) & 0x3ffu) << 21);
        r = mb.transact(0u, cmdEdx, eax, true, true);
        if (r.error != 0) return r.error;
    }
    return 0;
}

unsigned representativeCpuForCcd(const R8CoreTopology &topo, unsigned ccd) {
    for (std::size_t i = 0u; i < topo.ccdOfCore.size(); ++i) {
        if (topo.ccdOfCore[i] == ccd) return static_cast<unsigned>(i);
    }
    return ccd == 0u ? 0u : 1u;
}

// Raw ELF NVL_MEM_CFG::set_ufs_min_max_ratio (0x24d580):
// Per-CCD RdmsrTx / WrmsrTx on MSR 0x620 using the CCD's representative logical CPU.
int nvlSetUfsMinMaxRatio(R8LowLevelBus &bus,
                         const R8CoreTopology &topo,
                         unsigned ccd,
                         unsigned minRatio,
                         unsigned maxRatio) {
    const unsigned cpu = representativeCpuForCcd(topo, ccd);
    std::uint64_t cur = 0u;
    const int rc = bus.msrRead(cpu, 0x620u, cur);
    if (rc != 0) return rc;
    const std::uint64_t next =
        (cur & ~UINT64_C(0xffff)) |
        (static_cast<std::uint64_t>(minRatio & 0xffu) << 8) |
        static_cast<std::uint64_t>(maxRatio & 0xffu);
    return bus.msrWrite(cpu, 0x620u, next);
}

// Raw ELF NVL_MEM_CFG::Set_OcTurboRatioLimits (0x24d810):
// Writes 8 TRL slots via OCMB MSR 0x150:
//   edx = 0x8000002b | (isEcore << 26) | ((cu & 7) << 21) | ((slot & 7) << 8) | ((slot == 7) << 28)
//   eax = ratio | (count << 8)
int nvlSetOcTurboRatioLimits(R8LowLevelBus &bus,
                             bool isEcore,
                             unsigned cu,
                             const std::array<std::uint8_t, 8> &ratios,
                             const std::array<std::uint8_t, 8> &counts,
                             unsigned maxOcmbPolls) {
    R8OcmbMailbox mb(bus, maxOcmbPolls);
    for (unsigned slot = 0u; slot < 8u; ++slot) {
        const std::uint32_t cmd =
            0x8000002bu |
            ((isEcore ? 1u : 0u) << 26) |
            ((cu & 7u) << 21) |
            ((slot & 7u) << 8) |
            ((slot == 7u ? 1u : 0u) << 28);
        const std::uint32_t eax =
            static_cast<std::uint32_t>(ratios[slot]) |
            (static_cast<std::uint32_t>(counts[slot]) << 8);
        const OcmbResult r = mb.transact(0u, cmd, eax, true, true);
        if (r.error != 0) return r.error;
    }
    return 0;
}

std::uint32_t physIdForCore(const R8CoreTopology &topo, unsigned coreIdx) {
    if (coreIdx < topo.physIds.size()) return topo.physIds[coreIdx];
    return coreIdx;
}

double clampDouble(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

int writePacked8BytesMsr(R8LowLevelBus &bus, unsigned cpu, std::uint32_t msr,
                         const std::array<std::uint8_t, 8> &bytes) {
    std::uint64_t packed = 0u;
    for (std::size_t i = 0u; i < 8u; ++i) {
        packed |= (static_cast<std::uint64_t>(bytes[i]) << (i * 8u));
    }
    return bus.msrWrite(cpu, msr, packed);
}

int writeUniformTrlMsr(R8LowLevelBus &bus, unsigned cpu, std::uint32_t msr, std::uint8_t ratio) {
    std::array<std::uint8_t, 8> arr{};
    arr.fill(ratio);
    return writePacked8BytesMsr(bus, cpu, msr, arr);
}

int wr199AllCores(R8LowLevelBus &bus, unsigned logicalCores, std::uint8_t ratio) {
    const std::uint64_t val = static_cast<std::uint64_t>(ratio) << 8;
    const unsigned count = logicalCores == 0u ? 1u : logicalCores;
    for (unsigned cpu = 0u; cpu < count; ++cpu) {
        const int rc = bus.msrWrite(cpu, 0x199u, val);
        if (rc != 0) return rc;
    }
    return 0;
}

int perCoreOverrideEnable(R8LowLevelBus &bus, unsigned maxPolls) {
    R8OcmbMailbox mb(bus, maxPolls);
    const OcmbResult rd = mb.transact(0u, 0x80000014u, 0u, true, false);
    if (rd.error != 0) return rd.error;
    const std::uint32_t next = rd.data | 0x8u;
    const OcmbResult wr = mb.transact(0u, 0x80000015u, next, true, false);
    return wr.error;
}

int perCoreOverrideDisable(R8LowLevelBus &bus, unsigned maxPolls) {
    R8OcmbMailbox mb(bus, maxPolls);
    const OcmbResult rd = mb.transact(0u, 0x80000014u, 0u, true, false);
    if (rd.error != 0) return rd.error;
    const std::uint32_t next = rd.data & ~0x8u;
    const OcmbResult wr = mb.transact(0u, 0x80000015u, next, true, false);
    return wr.error;
}

int writeBiosMailboxData(R8LowLevelBus &bus,
                         std::uint64_t mchbarBase,
                         std::uint32_t command,
                         std::uint32_t data,
                         R84S04aMode mode,
                         SetNguResult &diag) {
    // Pre-poll mchbar + 0x5da4 busy bit 31 (max 101 reads matching NVL_MEM_CFG::write_BIOS_MAILBOX_DATA)
    bool preReady = false;
    for (unsigned p = 0u; p < kNvlBiosMailboxMaxPolls; ++p) {
        std::uint64_t status = 0u;
        const int rc = r8MmioRead(bus, mchbarBase, 0x5da4u, 4, status);
        if (rc != 0) return rc;
        if ((static_cast<std::uint32_t>(status) & 0x80000000u) == 0u) {
            preReady = true;
            break;
        }
    }
    if (!preReady && mode == R84S04aMode::SafeHardwareWrite) {
        return -ETIMEDOUT;
    }

    const std::uint32_t wireCmd = (command & 0x1fffffffu) | 0x80000000u;
    if (mode == R84S04aMode::SafeHardwareWrite) {
        diag.mmioWriteAddresses.push_back(mchbarBase + 0x5da0u);
        int rc = r8MmioWrite(bus, mchbarBase, 0x5da0u, 4, data);
        if (rc != 0) return rc;
        diag.mmioWriteAddresses.push_back(mchbarBase + 0x5da4u);
        rc = r8MmioWrite(bus, mchbarBase, 0x5da4u, 4, wireCmd);
        if (rc != 0) return rc;
    } else {
        // FaithfulElfReplay witnesses RW_MMIO::Wr_MMIO base_addr omission bug (Q10)
        diag.q10BaseOmissionWitnessed = true;
        diag.mmioWriteAddresses.push_back(0x5da0u);
        int rc = bus.memWrite(0x5da0u, 4, data);
        if (rc != 0) return rc;
        diag.mmioWriteAddresses.push_back(0x5da4u);
        rc = bus.memWrite(0x5da4u, 4, wireCmd);
        if (rc != 0) return rc;
    }

    bool postReady = false;
    for (unsigned p = 0u; p < kNvlBiosMailboxMaxPolls; ++p) {
        std::uint64_t status = 0u;
        const int rc = r8MmioRead(bus, mchbarBase, 0x5da4u, 4, status);
        if (rc != 0) return rc;
        if ((static_cast<std::uint32_t>(status) & 0x80000000u) == 0u) {
            postReady = true;
            break;
        }
    }
    if (!postReady && mode == R84S04aMode::SafeHardwareWrite) {
        return -ETIMEDOUT;
    }
    return 0;
}

std::vector<std::string> splitCsvLines(const std::string &csv) {
    std::vector<std::string> lines;
    std::size_t start = 0u;
    while (start < csv.size()) {
        std::size_t nl = csv.find('\n', start);
        if (nl == std::string::npos) nl = csv.size();
        std::string line = csv.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
        if (nl == csv.size()) break;
        start = nl + 1u;
    }
    return lines;
}

bool parseCsvDoubleRow(const std::string &line, std::vector<double> &out) {
    out.clear();
    if (trimAscii(line).empty()) return true;
    std::size_t start = 0u;
    while (start <= line.size()) {
        std::size_t comma = line.find(',', start);
        if (comma == std::string::npos) comma = line.size();
        const std::string tok = trimAscii(line.substr(start, comma - start));
        if (!tok.empty()) {
            double v = 0.0;
            if (!parseStrictDouble(tok, v)) return false;
            out.push_back(v);
        }
        if (comma == line.size()) break;
        start = comma + 1u;
    }
    return true;
}

void appendCsvRow(std::ostringstream &os, const std::vector<double> &vals) {
    for (std::size_t i = 0u; i < vals.size(); ++i) {
        if (i > 0u) os << ',';
        os << formatDoubleCsv(vals[i]);
    }
    os << '\n';
}

template <std::size_t N>
void appendCsvArrayRow(std::ostringstream &os, const std::array<double, N> &vals) {
    for (std::size_t i = 0u; i < N; ++i) {
        if (i > 0u) os << ',';
        os << formatDoubleCsv(vals[i]);
    }
    os << '\n';
}

} // namespace

// ============================================================================
// 0. R8OcmbMailbox & PCI Sysfs Match Helper
// ============================================================================

R8OcmbMailbox::R8OcmbMailbox(R8LowLevelBus &bus, unsigned maxPolls, std::uint32_t pollDelayUs)
    : bus_(bus),
      maxPolls_(maxPolls == 0u ? 1u : maxPolls),
      pollDelayUs_(pollDelayUs) {}

OcmbResult R8OcmbMailbox::transact(unsigned cpu,
                                   std::uint32_t cmdEdx,
                                   std::uint32_t dataEax,
                                   bool waitCompletion,
                                   bool trailingRead,
                                   unsigned maxPollsOverride) {
    OcmbResult res;
    const int cpuRc = r8RequireIntelCpu(bus_);
    if (cpuRc != 0) {
        res.error = cpuRc;
        return res;
    }
    const std::uint64_t packed = (static_cast<std::uint64_t>(cmdEdx) << 32) |
                                 static_cast<std::uint64_t>(dataEax);
    int rc = bus_.msrWrite(cpu, 0x150u, packed);
    if (rc != 0) {
        res.error = rc;
        return res;
    }
    if (!waitCompletion) {
        return res;
    }

    const unsigned limit = maxPollsOverride != 0u ? maxPollsOverride : maxPolls_;
    bool cleared = false;
    for (unsigned p = 0u; p < limit; ++p) {
        std::uint64_t raw = 0u;
        rc = bus_.msrRead(cpu, 0x150u, raw);
        if (rc != 0) {
            res.error = rc;
            return res;
        }
        res.polls = p + 1u;
        res.data = static_cast<std::uint32_t>(raw & 0xffffffffu);
        res.edx = static_cast<std::uint32_t>((raw >> 32) & 0xffffffffu);
        res.statusByte = static_cast<std::uint8_t>(res.edx & 0xffu);
        if ((res.edx & 0x80000000u) == 0u) {
            cleared = true;
            break;
        }
        if (pollDelayUs_ > 0u) {
            rc = bus_.clock().delayUs(pollDelayUs_);
            if (rc != 0) {
                res.error = rc;
                return res;
            }
        }
    }

    if (trailingRead) {
        std::uint64_t raw = 0u;
        rc = bus_.msrRead(cpu, 0x150u, raw);
        if (rc != 0) {
            res.error = rc;
            return res;
        }
        res.trailingReadDone = true;
        res.data = static_cast<std::uint32_t>(raw & 0xffffffffu);
        res.edx = static_cast<std::uint32_t>((raw >> 32) & 0xffffffffu);
        res.statusByte = static_cast<std::uint8_t>(res.edx & 0xffu);
    }

    if (!cleared) {
        res.error = -ETIMEDOUT;
    }
    return res;
}

OcmbResult R8OcmbMailbox::transactNvlCore(unsigned cpu,
                                          std::uint32_t physId,
                                          std::uint32_t baseCmdEdx,
                                          std::uint32_t dataEax,
                                          bool waitCompletion,
                                          bool trailingRead,
                                          unsigned maxPollsOverride) {
    const std::uint32_t routed = baseCmdEdx | ((physId & 0x1fffu) << 13);
    return transact(cpu, routed, dataEax, waitCompletion, trailingRead, maxPollsOverride);
}

bool matchPciSysfsIds(const std::string &sysfsVendorHex,
                      const std::string &sysfsDeviceHex,
                      std::uint16_t expectedVendor,
                      std::uint16_t expectedDevice,
                      R84S04aMode mode,
                      bool *q06BugWitnessed) {
    if (q06BugWitnessed) *q06BugWitnessed = false;
    std::uint16_t actualVendor = 0u;
    std::uint16_t actualDevice = 0u;
    if (!parseHexUInt16(sysfsVendorHex, actualVendor) ||
        !parseHexUInt16(sysfsDeviceHex, actualDevice)) {
        return false;
    }
    if (mode == R84S04aMode::FaithfulElfReplay) {
        // Q06 register clobber in disable_enable_device (0x4d3960):
        // compares sysfs `device` file against `expectedVendor` instead of `expectedDevice`!
        const bool properMatch = (actualVendor == expectedVendor && actualDevice == expectedDevice);
        const bool buggyMatch = (actualVendor == expectedVendor && actualDevice == expectedVendor);
        if (properMatch && !buggyMatch && q06BugWitnessed) {
            *q06BugWitnessed = true;
        }
        return buggyMatch;
    }
    return actualVendor == expectedVendor && actualDevice == expectedDevice;
}

// ============================================================================
// 1. MainWindow::on_actionControls_triggered (0x90d450)
// ============================================================================

ControlsLaunchDecision resolveControlsLaunch(const ControlsLaunchContext &ctx) {
    ControlsLaunchDecision d;
    if (ctx.isAmd) {
        d.error = -ENOTSUP;
        d.launched = false;
        d.warningShown = true;
        d.warningTitle = "Error";
        d.warningBody = "Not Supported!";
        return d;
    }
    if (ctx.isNvl) {
        const bool ocOk = (!ctx.nvlOcLock && ctx.nvlOcEnabled && ctx.nvlOcOptIn);
        if (!ocOk) {
            std::string msg;
            if (ctx.nvlOcLock) msg += "OC Lock! ";
            if (!ctx.nvlOcEnabled) msg += "OC Dis! ";
            if (!ctx.nvlOcOptIn) msg += "OC OptIn Dis! ";
            d.warningShown = true;
            d.warningTitle = "Error";
            d.warningBody = msg;
        }
        // Even when !ocOk, MainWindow still opens intel_ctl6(nullptr, !ocOk)
        d.launched = true;
        d.restrictedReadOnly = !ocOk;
        d.targetClass = "intel_ctl6";
        d.quitOnClose = true;
        d.deleteOnClose = true;
        return d;
    }
    if (ctx.isGnrSp) {
        d.launched = true;
        d.targetClass = "intel_ctl5";
        d.quitOnClose = true;
        d.deleteOnClose = true;
        return d;
    }
    if (ctx.isArl) {
        d.launched = true;
        d.targetClass = "intel_ctl3";
        d.quitOnClose = true;
        d.deleteOnClose = true;
        return d;
    }
    if ((ctx.coreCount > 24u && !ctx.isAdl) || (ctx.intelHedtId != -1)) {
        d.launched = true;
        d.targetClass = "intel_ctl2";
        d.quitOnClose = true;
        d.deleteOnClose = true;
        return d;
    }
    d.launched = true;
    d.targetClass = "intel_ctl";
    d.quitOnClose = true;
    d.deleteOnClose = true;
    return d;
}

// ============================================================================
// 2. Group A Sub-Widgets: gnr_vidtable & specific_core_widget
// ============================================================================

GnrVidTableModel buildGnrVidTable(const std::vector<double> &coreVids,
                                  const std::vector<int> &coreRatios,
                                  const std::vector<double> &ringVids,
                                  const std::vector<int> &ringRatios,
                                  const std::vector<int> &favoredIndices) {
    GnrVidTableModel model;
    if (coreVids.size() != coreRatios.size() || ringVids.size() != ringRatios.size()) {
        model.error = -EINVAL;
        return model;
    }
    model.coreRows.reserve(coreVids.size());
    for (std::size_t i = 0u; i < coreVids.size(); ++i) {
        GnrVidTableRow row;
        row.index = static_cast<unsigned>(i);
        row.ratio = coreRatios[i];
        row.vidMv = coreVids[i];
        row.favored = std::find(favoredIndices.begin(), favoredIndices.end(),
                                static_cast<int>(i)) != favoredIndices.end();
        row.label = (row.favored ? "*Core" : "Core") + std::to_string(i);
        model.coreRows.push_back(row);
    }
    model.ringRows.reserve(ringVids.size());
    for (std::size_t i = 0u; i < ringVids.size(); ++i) {
        GnrVidTableRow row;
        row.index = static_cast<unsigned>(i);
        row.ratio = ringRatios[i];
        row.vidMv = ringVids[i];
        row.favored = false;
        row.label = "Ring" + std::to_string(i);
        model.ringRows.push_back(row);
    }
    return model;
}

void SpecificCoreWidgetModel::initialize(unsigned coreCount, int modeFlags, const R8CoreTopology *topo) {
    modeFlags_ = modeFlags;
    sortedByRank_ = false;
    rows_.clear();
    rows_.reserve(coreCount);
    for (unsigned i = 0u; i < coreCount; ++i) {
        SpecificCoreRow row;
        row.coreIndex = i;
        row.coreLabel = "Core" + std::to_string(i);
        row.vidRank = static_cast<int>(i + 1u);
        if (topo) {
            if (i < topo->ccdOfCore.size()) row.ccdIndex = topo->ccdOfCore[i];
            if (i < topo->coreTypes.size()) row.isECore = (topo->coreTypes[i] == 0u);
            if (i < topo->fusedRatios.size()) row.fusedRatio = topo->fusedRatios[i];
            if (i < topo->fusedVidsMv.size()) row.fusedVidMv = topo->fusedVidsMv[i];
        }
        rows_.push_back(row);
    }
    // Assign deterministic VID rank (ascending fusedVidMv, tie-break by coreIndex)
    if (topo && !topo->fusedVidsMv.empty()) {
        std::vector<std::size_t> order(rows_.size());
        for (std::size_t i = 0u; i < rows_.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [this](std::size_t a, std::size_t b) {
            if (rows_[a].fusedVidMv != rows_[b].fusedVidMv) {
                return rows_[a].fusedVidMv < rows_[b].fusedVidMv;
            }
            return rows_[a].coreIndex < rows_[b].coreIndex;
        });
        for (std::size_t rank = 0u; rank < order.size(); ++rank) {
            rows_[order[rank]].vidRank = static_cast<int>(rank + 1u);
        }
    }
}

std::size_t SpecificCoreWidgetModel::synchAllOverridesFromCore0() {
    if (rows_.empty()) return 0u;
    const bool state0 = rows_[0].overrideChecked;
    for (std::size_t i = 1u; i < rows_.size(); ++i) {
        rows_[i].overrideChecked = state0;
    }
    return rows_.size();
}

std::size_t SpecificCoreWidgetModel::synchCcdVoltageFromFirst(unsigned ccdIndex) {
    bool foundFirst = false;
    std::string firstVoltage;
    std::size_t updated = 0u;
    for (auto &row : rows_) {
        if (row.ccdIndex != ccdIndex) continue;
        if (!foundFirst) {
            foundFirst = true;
            firstVoltage = row.voltageMvText;
        } else {
            row.voltageMvText = firstVoltage;
            ++updated;
        }
    }
    return updated;
}

void SpecificCoreWidgetModel::toggleSortOrder() {
    sortedByRank_ = !sortedByRank_;
    if (sortedByRank_) {
        std::stable_sort(rows_.begin(), rows_.end(), [](const SpecificCoreRow &a, const SpecificCoreRow &b) {
            if (a.vidRank != b.vidRank) return a.vidRank < b.vidRank;
            return a.coreIndex < b.coreIndex;
        });
    } else {
        std::stable_sort(rows_.begin(), rows_.end(), [](const SpecificCoreRow &a, const SpecificCoreRow &b) {
            return a.coreIndex < b.coreIndex;
        });
    }
}

// ============================================================================
// 3. Shared Helpers: nova_lake_cpu (all 10 methods)
// ============================================================================

NovaLakeCpu::NovaLakeCpu(std::uint64_t mchbarBase, std::uint64_t regbar, std::uint32_t lvrBaseMv)
    : mchbarBase_(mchbarBase), regbar_(regbar), lvrBaseMv_(lvrBaseMv) {}

NovaLakeInitResult NovaLakeCpu::init(R8LowLevelBus &bus, R84S04aMode mode, unsigned maxOcmbPolls) {
    NovaLakeInitResult res;
    const int cpuRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (cpuRc != 0) {
        res.error = cpuRc;
        return res;
    }
    std::uint32_t reg48 = 0u;
    std::uint32_t reg4c = 0u;
    int rc = bus.pciRead(0u, 0u, 0u, 0x48u, 4, reg48);
    if (rc != 0) {
        res.error = rc;
        return res;
    }
    rc = bus.pciRead(0u, 0u, 0u, 0x4cu, 4, reg4c);
    if (rc != 0) {
        res.error = rc;
        return res;
    }
    if (mode == R84S04aMode::SafeHardwareWrite) {
        mchbarBase_ = (static_cast<std::uint64_t>(reg4c) << 32) | static_cast<std::uint64_t>(reg48 & ~1u);
    } else {
        mchbarBase_ = (static_cast<std::uint64_t>(reg4c) << 32) | static_cast<std::uint64_t>(reg48 - 1u);
    }
    res.mchbarBase = mchbarBase_;

    // Probe PCI 0x8086:0x461d (DPTF / thermal device on bus 0 dev 4 fn 0)
    std::uint32_t vidDid = 0u;
    if (bus.pciRead(0u, 4u, 0u, 0x00u, 4, vidDid) == 0) {
        const std::uint16_t vid = static_cast<std::uint16_t>(vidDid & 0xffffu);
        const std::uint16_t did = static_cast<std::uint16_t>((vidDid >> 16) & 0xffffu);
        res.pci461dFound = (vid == 0x8086u && did == 0x461du);
    }

    R8OcmbMailbox mb(bus, maxOcmbPolls);
    const OcmbResult r0005 = mb.transact(0u, 0x80000005u, 0u, true, false);
    if (r0005.error != 0) {
        res.error = r0005.error;
        return res;
    }
    res.ocmb0005Data = r0005.data;

    const OcmbResult r0205 = mb.transact(0u, 0x80000205u, 0u, true, false);
    if (r0205.error != 0) {
        res.error = r0205.error;
        return res;
    }
    res.ocmb0205Data = r0205.data;
    return res;
}

int NovaLakeCpu::getSaPerfStatus(R8LowLevelBus &bus, std::uint64_t &out) const {
    const int cpuRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (cpuRc != 0) {
        out = 0u;
        return cpuRc;
    }
    return r8MmioRead(bus, mchbarBase_, kSaPerfStatusOffset, 8, out);
}

int NovaLakeCpu::getIpuRatio(R8LowLevelBus &bus, std::uint32_t &out) const {
    out = 0u;
    std::uint64_t v = 0u;
    const int rc = getSaPerfStatus(bus, v);
    if (rc != 0) return rc;
    out = static_cast<std::uint32_t>((v >> 27) & 0xffu);
    return 0;
}

int NovaLakeCpu::getSavVid(R8LowLevelBus &bus, std::uint32_t &outMv) const {
    outMv = 0u;
    std::uint64_t v = 0u;
    const int rc = getSaPerfStatus(bus, v);
    if (rc != 0) return rc;
    const std::uint32_t low = static_cast<std::uint32_t>(v & 0xffu);
    if (low == 0u) {
        outMv = 0u;
        return 0;
    }
    const std::uint32_t step = ((v & 0x100ULL) != 0ULL) ? 10u : 5u;
    const std::uint32_t hi = static_cast<std::uint32_t>((v >> 9) & 0xffu);
    outMv = (hi + low) * step;
    return 0;
}

int NovaLakeCpu::getSaPllStatus(R8LowLevelBus &bus, std::uint64_t &out) const {
    const int cpuRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (cpuRc != 0) {
        out = 0u;
        return cpuRc;
    }
    return r8MmioRead(bus, mchbarBase_, kSaPllStatusOffset, 8, out);
}

int NovaLakeCpu::bandgapBypass(R8LowLevelBus &bus, std::uint32_t &outBit) {
    outBit = 0u;
    const int cpuRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (cpuRc != 0) return cpuRc;
    const std::uint64_t savedBase = mchbarBase_;
    mchbarBase_ = regbar_;
    std::uint64_t raw = 0u;
    const int rc = r8MmioRead(bus, mchbarBase_, kBandgapOffset, 4, raw);
    // Always restore active MMIO base even if read failed
    mchbarBase_ = savedBase;
    if (rc != 0) return rc;
    outBit = static_cast<std::uint32_t>((raw >> 1) & 1u);
    return 0;
}

int NovaLakeCpu::getMemssQclkRatio(R8LowLevelBus &bus, std::uint32_t &outRatio) const {
    outRatio = 0u;
    const int cpuRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (cpuRc != 0) return cpuRc;
    std::uint64_t raw = 0u;
    const int rc = r8MmioRead(bus, mchbarBase_, kMemssQclkOffset, 4, raw);
    if (rc != 0) return rc;
    outRatio = static_cast<std::uint32_t>(raw & 0xffu);
    return 0;
}

int NovaLakeCpu::getGeardown(R8LowLevelBus &bus, std::uint32_t &outBit) const {
    outBit = 0u;
    const int cpuRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (cpuRc != 0) return cpuRc;
    std::uint64_t raw = 0u;
    const int rc = r8MmioRead(bus, mchbarBase_, kGeardownOffset, 4, raw);
    if (rc != 0) return rc;
    outBit = static_cast<std::uint32_t>(raw & 1u);
    return 0;
}

int NovaLakeCpu::getDllBwCb(R8LowLevelBus &bus, NovaLakeDllBwCb &out) const {
    out = NovaLakeDllBwCb{};
    const int cpuRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (cpuRc != 0) return cpuRc;
    std::uint64_t raw = 0u;
    const int rc = r8MmioRead(bus, mchbarBase_, kDllBwCbOffset, 4, raw);
    if (rc != 0) return rc;
    const std::uint32_t v = static_cast<std::uint32_t>(raw & 0xffffffffu);
    out.bw = (v >> 23) & 0xfu;
    out.cb1 = (v >> 27) & 0x3u;
    out.cb2 = (v >> 21) & 0x3u;
    return 0;
}

int NovaLakeCpu::getLvrTarget(std::uint32_t raw,
                              std::uint32_t idx,
                              std::uint32_t &outMv,
                              R84S04aMode mode,
                              bool *q13OobWitnessed) const {
    outMv = 0u;
    if (q13OobWitnessed) *q13OobWitnessed = false;
    // Verified stack table at 0x24eeda..0x24ef04: {(1,1), (4,5), (3,5), (2,5)}
    static const std::array<std::pair<std::uint32_t, std::uint32_t>, 4> kTable{{
        {1u, 1u},
        {4u, 5u},
        {3u, 5u},
        {2u, 5u}
    }};
    if (idx >= kTable.size()) {
        if (mode == R84S04aMode::FaithfulElfReplay && q13OobWitnessed) {
            *q13OobWitnessed = true;
        }
        return -EINVAL; // Q13: never read OOB stack memory!
    }
    const std::uint64_t denom = kTable[idx].first;
    const std::uint64_t num = kTable[idx].second;
    const std::uint64_t v = (static_cast<std::uint64_t>(lvrBaseMv_) * static_cast<std::uint64_t>(raw) + 0x100ULL) >> 9;
    const std::uint64_t scaled = (v * num + (denom >> 1)) / denom;
    outMv = static_cast<std::uint32_t>(scaled);
    return 0;
}

int NovaLakeCpu::getLvrRails(R8LowLevelBus &bus,
                             std::vector<NovaLakeLvrRail> &outRails,
                             R84S04aMode mode) const {
    // Exact ELF nova_lake_cpu::get_lvr_rails (0x3cd730):
    // 10 MCHBAR MMIO 32-bit registers; Rail 4 (0xa030) checks enable bit 21 (0x200000),
    // all other 9 rails check enable bit 12 (0x1000).
    static const std::array<std::uint32_t, 10> kOffsets{{
        0x4148u, 0x4158u, 0x4110u, 0x4610u, 0xa030u,
        0x4930u, 0x4100u, 0x492cu, 0x4928u, 0x4890u
    }};
    outRails.clear();
    const int cpuRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (cpuRc != 0) return cpuRc;
    outRails.reserve(kOffsets.size());
    for (unsigned i = 0u; i < kOffsets.size(); ++i) {
        std::uint64_t raw64 = 0u;
        const int rc = r8MmioRead(bus, mchbarBase_, kOffsets[i], 4, raw64);
        if (rc != 0) return rc;
        const std::uint32_t raw = static_cast<std::uint32_t>(raw64 & 0xffffffffu);
        NovaLakeLvrRail rail;
        rail.index = i;
        rail.mmioOffset = kOffsets[i];
        rail.rawValue = raw;
        rail.enabled = (i == 4u) ? ((raw & 0x200000u) != 0u) : ((raw & 0x1000u) != 0u);
        std::uint32_t mv = 0u;
        const int lrc = getLvrTarget(raw & 0x1ffu, 0u, mv, mode);
        if (lrc != 0) return lrc;
        rail.targetMv = mv;
        outRails.push_back(rail);
    }
    return 0;
}

// ============================================================================
// 3.2..3.7 Shared Helpers
// ============================================================================

int rdCorePllRatioVoltageNew(R8LowLevelBus &bus, unsigned cpu, double &freqMhzOut, int &vidMvOut) {
    freqMhzOut = 0.0;
    vidMvOut = 0;
    const int cpuRc = r8RequireIntelGen(bus, kIntelGenGnr | kIntelGenNvl);
    if (cpuRc != 0) return cpuRc;
    std::uint64_t raw = 0u;
    const int rc = bus.msrRead(cpu, 0x196u, raw);
    if (rc != 0) return rc;
    const std::uint32_t eax = static_cast<std::uint32_t>(raw & 0xffffffffu);
    freqMhzOut = static_cast<double>(eax & 0xffffu) * 16.67;
    vidMvOut = static_cast<int>(static_cast<double>(eax >> 16) * 2.5);
    return 0;
}

const std::array<double, 5> &granularStepTableCswtch7390() {
    // Verified raw ELF .rodata @ 0x1646020
    static const std::array<double, 5> kTable{{50.0, 33.33, 25.0, 100.0, 16.67}};
    return kTable;
}

double granularStepMhzForCode(std::uint32_t stepCode) {
    const auto &table = granularStepTableCswtch7390();
    if (stepCode >= 2u && stepCode <= 6u) {
        return table[stepCode - 2u];
    }
    return 100.0;
}

GranularMinusResult setGranularFrequencyMinus(R8LowLevelBus &bus,
                                              const R8CoreTopology &topo,
                                              unsigned coreIdx,
                                              double deltaMhz,
                                              bool isNvl,
                                              R84S04aMode mode,
                                              unsigned maxOcmbPolls) {
    GranularMinusResult res;
    if (!std::isfinite(deltaMhz) || (mode == R84S04aMode::SafeHardwareWrite && deltaMhz < 0.0)) {
        res.error = -EINVAL;
        return res;
    }
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) {
        res.error = cpuRc;
        return res;
    }

    R8OcmbMailbox mb(bus, maxOcmbPolls);
    const std::uint32_t physId = physIdForCore(topo, coreIdx);
    // Exact ELF set_granular_frequency_minus (0x38cf80): always targets coreIdx via WrmsrTx/RdmsrTx.
    const unsigned targetCpu = coreIdx;
    const OcmbResult rd = isNvl
        ? mb.transactNvlCore(targetCpu, physId, 0x80000026u, 0u, true, false)
        : mb.transact(targetCpu, 0x80000026u, 0u, true, false);
    if (rd.error != 0) {
        res.error = rd.error;
        return res;
    }

    res.stepCode = rd.data & 0x7u;
    res.stepMhz = granularStepMhzForCode(res.stepCode);
    const double q = deltaMhz / res.stepMhz;
    if (mode == R84S04aMode::SafeHardwareWrite && q > 255.0) {
        res.error = -EINVAL;
        return res;
    }
    const double qSafe = clampDouble(q, -255.0, 255.0);
    int n = static_cast<int>(qSafe);
    if (100.0 * (qSafe - static_cast<double>(n)) >= 50.0) {
        ++n;
    }
    if (mode == R84S04aMode::SafeHardwareWrite) {
        if (n < 0) n = 0;
        if (n > 255) n = 255;
    }
    res.computedBins = n;

    const std::uint32_t wrEax = (rd.data & ~0xff00u) |
                                (static_cast<std::uint32_t>(n & 0xff) << 8);
    res.writtenEax = wrEax;

    const bool waitAfterWrite = (mode == R84S04aMode::SafeHardwareWrite);
    const OcmbResult wr = isNvl
        ? mb.transactNvlCore(targetCpu, physId, 0x80000027u, wrEax, waitAfterWrite, false)
        : mb.transact(targetCpu, 0x80000027u, wrEax, waitAfterWrite, false);
    if (wr.error != 0) {
        res.error = wr.error;
        return res;
    }
    if (waitAfterWrite) {
        res.postWritePolled = true;
        if (wr.statusByte != 0u) {
            res.error = -EIO;
        }
    } else {
        // Q12: original set_granular_frequency_minus does not poll after 0x80000027 write
        res.postWritePolled = false;
        res.q12NoPollWitnessed = true;
    }
    return res;
}

GranularSuffixParseResult parseIntelCtl6RatioInput(const std::string &text, R84S04aMode mode) {
    GranularSuffixParseResult res;
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) {
        res.error = -EINVAL;
        return res;
    }
    const std::size_t pos = trimmed.find("12345");
    if (pos != std::string::npos && pos + 5u < trimmed.size()) {
        const std::string leftPart = trimmed.substr(0u, pos);
        const char digitCh = trimmed[pos + 5u];
        if (mode == R84S04aMode::SafeHardwareWrite) {
            if (digitCh < '0' || digitCh > '9') {
                res.error = -EINVAL;
                return res;
            }
            if (pos + 6u != trimmed.size()) {
                res.error = -EINVAL;
                return res;
            }
            double base = 0.0;
            if (!parseStrictDouble(leftPart, base) || base < 0.0 || base > 254.0) {
                res.error = -EINVAL;
                return res;
            }
            res.baseRatio = base;
            res.extraStep = static_cast<int>(digitCh - '0');
        } else {
            const double rawBase = boardQtToDouble(leftPart);
            res.baseRatio = std::isfinite(rawBase) ? clampDouble(rawBase, 0.0, 254.0) : 0.0;
            res.extraStep = (digitCh >= '0' && digitCh <= '9') ? static_cast<int>(digitCh - '0') : 0;
        }
        res.hasSecretSuffix = true;
        res.targetIntegerRatio = static_cast<int>(res.baseRatio) + 1;
        res.granularDeltaMhz = (static_cast<double>(res.targetIntegerRatio) - res.baseRatio) * 100.0 +
                               static_cast<double>(res.extraStep) * 100.0;
        return res;
    }

    double val = 0.0;
    if (mode == R84S04aMode::SafeHardwareWrite) {
        if (!parseStrictDouble(trimmed, val) || val < 0.0 || val > 255.0) {
            res.error = -EINVAL;
            return res;
        }
    } else {
        const double rawVal = boardQtToDouble(trimmed);
        val = std::isfinite(rawVal) ? clampDouble(rawVal, 0.0, 255.0) : 0.0;
    }
    res.baseRatio = val;
    const double floored = std::floor(val);
    if (val > floored) {
        res.targetIntegerRatio = static_cast<int>(floored) + 1;
        res.granularDeltaMhz = (static_cast<double>(res.targetIntegerRatio) - val) * 100.0;
    } else {
        res.targetIntegerRatio = static_cast<int>(floored);
        res.granularDeltaMhz = 0.0;
    }
    return res;
}

int wrRatio(R8LowLevelBus &bus,
            const R8CoreTopology &topo,
            unsigned coreIdx,
            std::uint8_t ratio,
            bool isNvl,
            unsigned maxOcmbPolls) {
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) return cpuRc;
    // Exact ELF wrratio (0x386060 / 0x38613d): OCMB 0x8000001c (GET) / 0x8000001d (SET).
    // On NVL: ELF 0x38613d writes static_cast<uint32_t>(ratio) ([31:8] = 0) via physId << 13 on CPU 0.
    // On ARL/non-NVL: RMW preserves [31:8] via per-core WrmsrTx/RdmsrTx on coreIdx.
    R8OcmbMailbox mb(bus, maxOcmbPolls);
    const std::uint32_t physId = physIdForCore(topo, coreIdx);
    const OcmbResult rd = isNvl
        ? mb.transactNvlCore(0u, physId, 0x8000001cu, 0u, true, true)
        : mb.transact(coreIdx, 0x8000001cu, 0u, true, false);
    if (rd.error != 0) return rd.error;
    const std::uint32_t payload = isNvl
        ? static_cast<std::uint32_t>(ratio)
        : ((rd.data & ~0xffu) | static_cast<std::uint32_t>(ratio));
    const OcmbResult wr = isNvl
        ? mb.transactNvlCore(0u, physId, 0x8000001du, payload, true, true)
        : mb.transact(coreIdx, 0x8000001du, payload, true, false);
    return wr.error;
}

int rdFusedPcRatio(R8LowLevelBus &bus,
                   const R8CoreTopology &topo,
                   unsigned coreIdx,
                   bool isNvl,
                   std::uint8_t &outRatio,
                   unsigned maxOcmbPolls) {
    // Exact ELF rd_fused_pcratio (0x3858f0): OCMB 0x8000001c (GET) returning byte 1 (data >> 8) & 0xff.
    // On NVL: route via physId << 13 on CPU 0; on ARL/non-NVL: per-core WrmsrTx/RdmsrTx on coreIdx.
    outRatio = 0u;
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) return cpuRc;
    R8OcmbMailbox mb(bus, maxOcmbPolls);
    const std::uint32_t physId = physIdForCore(topo, coreIdx);
    const OcmbResult rd = isNvl
        ? mb.transactNvlCore(0u, physId, 0x8000001cu, 0u, true, true)
        : mb.transact(coreIdx, 0x8000001cu, 0u, true, false);
    if (rd.error != 0) return rd.error;
    outRatio = static_cast<std::uint8_t>((rd.data >> 8) & 0xffu);
    return 0;
}

int setPercoreNvlGlobalOffset(R8LowLevelBus &bus,
                              const R8CoreTopology &topo,
                              unsigned coreIdx,
                              int offsetMv,
                              unsigned maxOcmbPolls) {
    const std::uint32_t physId = physIdForCore(topo, coreIdx);
    const std::uint32_t cmd = 0x80000033u | ((physId & 0x1fffu) << 13);
    return writeOcmbNvlGlobalOffsetRaw(bus, cmd, offsetMv, maxOcmbPolls);
}

int setPercoreNvlGlobalOffsetDomain(R8LowLevelBus &bus,
                                    const R8CoreTopology &topo,
                                    int offsetMv,
                                    unsigned hwDomain,
                                    unsigned ccd,
                                    unsigned maxOcmbPolls) {
    const unsigned repCore = representativeCpuForCcd(topo, ccd);
    const std::uint32_t physId = physIdForCore(topo, repCore);
    const std::uint32_t cmd = 0x80000033u | ((hwDomain & 0x1fu) << 8) | ((physId & 0x1fffu) << 13);
    return writeOcmbNvlGlobalOffsetRaw(bus, cmd, offsetMv, maxOcmbPolls);
}

SetNguResult setNguRatio(R8LowLevelBus &bus,
                         bool isNvl,
                         std::uint64_t mchbarBase,
                         int ratio,
                         R84S04aMode mode,
                         unsigned maxOcmbPolls) {
    SetNguResult res;
    res.requestedRatio = ratio;
    int eff = ratio;
    if (eff > 0xff) {
        eff = 0xff;
        res.clampedHigh = true;
    }
    if (eff < 0) {
        if (mode == R84S04aMode::SafeHardwareWrite) {
            eff = 0;
            res.clampedLow = true;
        } else {
            // Q10: original set_ngu_ratio omits lower <0 clamp -> negative signed int wraps!
            res.q10NegativeWrapWitnessed = true;
        }
    }
    res.effectiveRatio = eff;
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) {
        res.error = cpuRc;
        return res;
    }

    R8OcmbMailbox mb(bus, maxOcmbPolls);
    const OcmbResult rd = mb.transact(0u, 0x80000710u, 0u, true, true);
    if (rd.error != 0) {
        res.error = rd.error;
        return res;
    }
    const std::uint32_t patched = (rd.data & ~0xffu) | static_cast<std::uint32_t>(eff & 0xff);
    const OcmbResult wr = mb.transact(0u, 0x80000711u, patched, true, false);
    if (wr.error != 0) {
        res.error = wr.error;
        return res;
    }

    if (isNvl) {
        int rc = bus.msrWrite(0u, 0x607u, 0x80001222ULL);
        if (rc != 0) { res.error = rc; return res; }
        rc = bus.clock().delayUs(1000u);
        if (rc != 0) { res.error = rc; return res; }
        std::uint64_t r608 = 0u;
        rc = bus.msrRead(0u, 0x608u, r608);
        if (rc != 0) { res.error = rc; return res; }

        const std::uint64_t next607 = (r608 & 0xffffffff00000000ULL) | 0x80001322ULL;
        rc = bus.msrWrite(0u, 0x607u, next607);
        if (rc != 0) { res.error = rc; return res; }
        rc = bus.clock().delayUs(1000u);
        if (rc != 0) { res.error = rc; return res; }
        rc = bus.msrRead(0u, 0x608u, r608);
        if (rc != 0) { res.error = rc; return res; }

        rc = writeBiosMailboxData(bus, mchbarBase, 0x80001322u,
                                  static_cast<std::uint32_t>(eff), mode, res);
        res.error = rc;
        return res;
    }

    // ARL / non-NVL path: Rd_SAGV_CONFIG_POLICY_Tuner (0x38f520) sends PCode READ 0x80000022
    // to MSR 0x607 + usleep(1000) + Rdmsr(0x608) -> patch byte1 & bit16 -> double MMIO write (0x80000122)
    int rc = bus.msrWrite(0u, 0x607u, 0x80000022ULL);
    if (rc != 0) { res.error = rc; return res; }
    rc = bus.clock().delayUs(1000u);
    if (rc != 0) { res.error = rc; return res; }
    std::uint64_t sagv = 0u;
    rc = bus.msrRead(0u, 0x608u, sagv);
    if (rc != 0) { res.error = rc; return res; }

    std::uint32_t policy = static_cast<std::uint32_t>(sagv & 0xffffffffu);
    policy = (policy & ~0xff00u) | (static_cast<std::uint32_t>(eff & 0xff) << 8) | 0x10000u;

    for (unsigned pass = 0u; pass < 2u; ++pass) {
        if (mode == R84S04aMode::SafeHardwareWrite) {
            res.mmioWriteAddresses.push_back(mchbarBase + 0x5da0u);
            rc = r8MmioWrite(bus, mchbarBase, 0x5da0u, 4, policy);
            if (rc != 0) { res.error = rc; return res; }
            res.mmioWriteAddresses.push_back(mchbarBase + 0x5da4u);
            rc = r8MmioWrite(bus, mchbarBase, 0x5da4u, 4, 0x80000122u);
            if (rc != 0) { res.error = rc; return res; }
        } else {
            res.q10BaseOmissionWitnessed = true;
            res.mmioWriteAddresses.push_back(0x5da0u);
            rc = bus.memWrite(0x5da0u, 4, policy);
            if (rc != 0) { res.error = rc; return res; }
            res.mmioWriteAddresses.push_back(0x5da4u);
            rc = bus.memWrite(0x5da4u, 4, 0x80000122u);
            if (rc != 0) { res.error = rc; return res; }
        }
    }
    return res;
}

// ============================================================================
// 3.6 OCTVB_NVL & 3.7 OCTVB_ARL
// ============================================================================

int OctvbNvl::getPercore(R8LowLevelBus &bus,
                         const R8CoreTopology &topo,
                         OctvbNvlData &data,
                         unsigned maxOcmbPolls) const {
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) return cpuRc;
    R8OcmbMailbox mb(bus, maxOcmbPolls);
    const unsigned n = topo.physicalCores;
    data.perCore.assign(n, OctvbPointPair{});
    for (unsigned i = 0u; i < n; ++i) {
        const std::uint32_t physId = physIdForCore(topo, i);
        const OcmbResult p0 = mb.transactNvlCore(0u, physId, 0x80000024u, 0u, true, true);
        if (p0.error != 0) return p0.error;
        data.perCore[i].temp0C = static_cast<int>(p0.data & 0xffu);
        data.perCore[i].ratio0 = static_cast<int>((p0.data >> 8) & 0xffu);

        const OcmbResult p1 = mb.transactNvlCore(0u, physId, 0x90000024u, 0u, true, true);
        if (p1.error != 0) return p1.error;
        data.perCore[i].temp1C = static_cast<int>(p1.data & 0xffu);
        data.perCore[i].ratio1 = static_cast<int>((p1.data >> 8) & 0xffu);
    }
    return 0;
}

int OctvbNvl::setPercore(R8LowLevelBus &bus,
                         const R8CoreTopology &topo,
                         OctvbNvlData &data,
                         unsigned maxOcmbPolls) const {
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) return cpuRc;
    R8OcmbMailbox mb(bus, maxOcmbPolls);
    for (std::size_t i = 0u; i < data.perCore.size(); ++i) {
        auto &pt = data.perCore[i];
        if (pt.temp0C > kPoint0MaxTempC) pt.temp0C = kPoint0MaxTempC;
        if (pt.temp0C < 0) pt.temp0C = 0;
        if (pt.temp1C > kPoint1MaxTempC) pt.temp1C = kPoint1MaxTempC;
        if (pt.temp1C < 0) pt.temp1C = 0;

        const std::uint32_t physId = physIdForCore(topo, static_cast<unsigned>(i));
        const std::uint32_t eax0 = static_cast<std::uint32_t>(pt.temp0C & 0xff) |
                                   (static_cast<std::uint32_t>(pt.ratio0 & 0xff) << 8);
        const OcmbResult r0 = mb.transactNvlCore(0u, physId, 0x80000025u, eax0, true, true);
        if (r0.error != 0) return r0.error;

        const std::uint32_t eax1 = static_cast<std::uint32_t>(pt.temp1C & 0xff) |
                                   (static_cast<std::uint32_t>(pt.ratio1 & 0xff) << 8);
        const OcmbResult r1 = mb.transactNvlCore(0u, physId, 0x90000025u, eax1, true, true);
        if (r1.error != 0) return r1.error;
    }
    return 0;
}

int OctvbNvl::getTrl(R8LowLevelBus &bus,
                     unsigned pTrlCount,
                     unsigned eTrlCount,
                     OctvbNvlData &data,
                     unsigned maxOcmbPolls) const {
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) return cpuRc;
    R8OcmbMailbox mb(bus, maxOcmbPolls);
    data.pCoreTrl.assign(pTrlCount, OctvbPointPair{});
    for (unsigned idx = 0u; idx < pTrlCount; ++idx) {
        const std::uint32_t cmd0 = 0x84000024u | ((idx & 0x1fu) << 8);
        const OcmbResult r0 = mb.transact(0u, cmd0, 0u, true, true);
        if (r0.error != 0) return r0.error;
        data.pCoreTrl[idx].temp0C = static_cast<int>(r0.data & 0xffu);
        data.pCoreTrl[idx].ratio0 = static_cast<int>((r0.data >> 8) & 0xffu);

        const OcmbResult r1 = mb.transact(0u, cmd0 | 0x10000000u, 0u, true, true);
        if (r1.error != 0) return r1.error;
        data.pCoreTrl[idx].temp1C = static_cast<int>(r1.data & 0xffu);
        data.pCoreTrl[idx].ratio1 = static_cast<int>((r1.data >> 8) & 0xffu);
    }

    data.eCoreTrl.assign(eTrlCount, OctvbPointPair{});
    for (unsigned idx = 0u; idx < eTrlCount; ++idx) {
        const std::uint32_t cmd0 = 0x84200024u | ((idx & 0x1fu) << 8);
        const OcmbResult r0 = mb.transact(0u, cmd0, 0u, true, true);
        if (r0.error != 0) return r0.error;
        data.eCoreTrl[idx].temp0C = static_cast<int>(r0.data & 0xffu);
        data.eCoreTrl[idx].ratio0 = static_cast<int>((r0.data >> 8) & 0xffu);

        const OcmbResult r1 = mb.transact(0u, cmd0 | 0x10000000u, 0u, true, true);
        if (r1.error != 0) return r1.error;
        data.eCoreTrl[idx].temp1C = static_cast<int>(r1.data & 0xffu);
        data.eCoreTrl[idx].ratio1 = static_cast<int>((r1.data >> 8) & 0xffu);
    }
    return 0;
}

int OctvbNvl::setTrl(R8LowLevelBus &bus,
                     OctvbNvlData &data,
                     unsigned maxOcmbPolls) const {
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) return cpuRc;
    R8OcmbMailbox mb(bus, maxOcmbPolls);
    for (std::size_t idx = 0u; idx < data.pCoreTrl.size(); ++idx) {
        auto &pt = data.pCoreTrl[idx];
        if (pt.temp0C > kPoint0MaxTempC) pt.temp0C = kPoint0MaxTempC;
        if (pt.temp0C < 0) pt.temp0C = 0;
        if (pt.temp1C > kPoint1MaxTempC) pt.temp1C = kPoint1MaxTempC;
        if (pt.temp1C < 0) pt.temp1C = 0;

        const std::uint32_t cmd0 = 0x84000025u | ((static_cast<std::uint32_t>(idx) & 0x1fu) << 8);
        const std::uint32_t eax0 = static_cast<std::uint32_t>(pt.temp0C & 0xff) |
                                   (static_cast<std::uint32_t>(pt.ratio0 & 0xff) << 8);
        const OcmbResult r0 = mb.transact(0u, cmd0, eax0, true, true);
        if (r0.error != 0) return r0.error;

        const std::uint32_t eax1 = static_cast<std::uint32_t>(pt.temp1C & 0xff) |
                                   (static_cast<std::uint32_t>(pt.ratio1 & 0xff) << 8);
        const OcmbResult r1 = mb.transact(0u, cmd0 | 0x10000000u, eax1, true, true);
        if (r1.error != 0) return r1.error;
    }

    for (std::size_t idx = 0u; idx < data.eCoreTrl.size(); ++idx) {
        auto &pt = data.eCoreTrl[idx];
        if (pt.temp0C > kPoint0MaxTempC) pt.temp0C = kPoint0MaxTempC;
        if (pt.temp0C < 0) pt.temp0C = 0;
        if (pt.temp1C > kPoint1MaxTempC) pt.temp1C = kPoint1MaxTempC;
        if (pt.temp1C < 0) pt.temp1C = 0;

        const std::uint32_t cmd0 = 0x84200025u | ((static_cast<std::uint32_t>(idx) & 0x1fu) << 8);
        const std::uint32_t eax0 = static_cast<std::uint32_t>(pt.temp0C & 0xff) |
                                   (static_cast<std::uint32_t>(pt.ratio0 & 0xff) << 8);
        const OcmbResult r0 = mb.transact(0u, cmd0, eax0, true, true);
        if (r0.error != 0) return r0.error;

        const std::uint32_t eax1 = static_cast<std::uint32_t>(pt.temp1C & 0xff) |
                                   (static_cast<std::uint32_t>(pt.ratio1 & 0xff) << 8);
        const OcmbResult r1 = mb.transact(0u, cmd0 | 0x10000000u, eax1, true, true);
        if (r1.error != 0) return r1.error;
    }
    return 0;
}

int OctvbArl::getPercore2(R8LowLevelBus &bus,
                          unsigned coreCount,
                          OctvbNvlData &data,
                          unsigned maxOcmbPolls) const {
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) return cpuRc;
    // Raw ELF OCTVB_ARL::get_percore2 (0x393680):
    // Core ID shifted << 16; Pt0 GET = 0x80000024, Pt1 GET = 0x80001024 (bit 12).
    R8OcmbMailbox mb(bus, maxOcmbPolls);
    data.perCore.assign(coreCount, OctvbPointPair{});
    for (unsigned i = 0u; i < coreCount; ++i) {
        const std::uint32_t idShift = (i & 0xffu) << 16;
        const OcmbResult r0 = mb.transact(0u, 0x80000024u | idShift, 0u, true, true);
        if (r0.error != 0) return r0.error;
        data.perCore[i].temp0C = static_cast<int>(r0.data & 0xffu);
        data.perCore[i].ratio0 = static_cast<int>((r0.data >> 8) & 0xffu);

        const OcmbResult r1 = mb.transact(0u, 0x80001024u | idShift, 0u, true, true);
        if (r1.error != 0) return r1.error;
        data.perCore[i].temp1C = static_cast<int>(r1.data & 0xffu);
        data.perCore[i].ratio1 = static_cast<int>((r1.data >> 8) & 0xffu);
    }
    return 0;
}

int OctvbArl::setPercore2(R8LowLevelBus &bus,
                          OctvbNvlData &data,
                          unsigned maxOcmbPolls) const {
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) return cpuRc;
    // Raw ELF OCTVB_ARL::set_percore2 (0x393870):
    // Core ID shifted << 16; Pt0 SET = 0x80000025, Pt1 SET = 0x80001025 (bit 12).
    R8OcmbMailbox mb(bus, maxOcmbPolls);
    for (std::size_t i = 0u; i < data.perCore.size(); ++i) {
        auto &pt = data.perCore[i];
        if (pt.temp0C > OctvbNvl::kPoint0MaxTempC) pt.temp0C = OctvbNvl::kPoint0MaxTempC;
        if (pt.temp0C < 0) pt.temp0C = 0;
        if (pt.temp1C > OctvbNvl::kPoint1MaxTempC) pt.temp1C = OctvbNvl::kPoint1MaxTempC;
        if (pt.temp1C < 0) pt.temp1C = 0;

        const std::uint32_t idShift = (static_cast<std::uint32_t>(i) & 0xffu) << 16;
        const std::uint32_t eax0 = static_cast<std::uint32_t>(pt.temp0C & 0xff) |
                                   (static_cast<std::uint32_t>(pt.ratio0 & 0xff) << 8);
        const OcmbResult r0 = mb.transact(0u, 0x80000025u | idShift, eax0, true, true);
        if (r0.error != 0) return r0.error;

        const std::uint32_t eax1 = static_cast<std::uint32_t>(pt.temp1C & 0xff) |
                                   (static_cast<std::uint32_t>(pt.ratio1 & 0xff) << 8);
        const OcmbResult r1 = mb.transact(0u, 0x80001025u | idShift, eax1, true, true);
        if (r1.error != 0) return r1.error;
    }
    return 0;
}

int OctvbArl::getTrl2(R8LowLevelBus &bus,
                      unsigned pTrlCount,
                      unsigned eTrlCount,
                      OctvbNvlData &data,
                      unsigned maxOcmbPolls) const {
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) return cpuRc;
    // Raw ELF OCTVB_ARL::get_trl2 (0x393a50):
    // Index shifted << 16; Pt0 GET = 0x80000124, Pt1 GET = 0x80001124 (bit 12).
    R8OcmbMailbox mb(bus, maxOcmbPolls);
    data.pCoreTrl.assign(pTrlCount, OctvbPointPair{});
    for (unsigned idx = 0u; idx < pTrlCount; ++idx) {
        const std::uint32_t idxShift = (idx & 0xffu) << 16;
        const OcmbResult r0 = mb.transact(0u, 0x80000124u | idxShift, 0u, true, true);
        if (r0.error != 0) return r0.error;
        data.pCoreTrl[idx].temp0C = static_cast<int>(r0.data & 0xffu);
        data.pCoreTrl[idx].ratio0 = static_cast<int>((r0.data >> 8) & 0xffu);

        const OcmbResult r1 = mb.transact(0u, 0x80001124u | idxShift, 0u, true, true);
        if (r1.error != 0) return r1.error;
        data.pCoreTrl[idx].temp1C = static_cast<int>(r1.data & 0xffu);
        data.pCoreTrl[idx].ratio1 = static_cast<int>((r1.data >> 8) & 0xffu);
    }

    data.eCoreTrl.assign(eTrlCount, OctvbPointPair{});
    for (unsigned idx = 0u; idx < eTrlCount; ++idx) {
        const std::uint32_t idxShift = ((pTrlCount + idx) & 0xffu) << 16;
        const OcmbResult r0 = mb.transact(0u, 0x80000124u | idxShift, 0u, true, true);
        if (r0.error != 0) return r0.error;
        data.eCoreTrl[idx].temp0C = static_cast<int>(r0.data & 0xffu);
        data.eCoreTrl[idx].ratio0 = static_cast<int>((r0.data >> 8) & 0xffu);

        const OcmbResult r1 = mb.transact(0u, 0x80001124u | idxShift, 0u, true, true);
        if (r1.error != 0) return r1.error;
        data.eCoreTrl[idx].temp1C = static_cast<int>(r1.data & 0xffu);
        data.eCoreTrl[idx].ratio1 = static_cast<int>((r1.data >> 8) & 0xffu);
    }
    return 0;
}

int OctvbArl::setTrl2(R8LowLevelBus &bus,
                      OctvbNvlData &data,
                      unsigned maxOcmbPolls) const {
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) return cpuRc;
    // Raw ELF OCTVB_ARL::set_trl2 (0x393bc0):
    // Index shifted << 16; Pt0 SET = 0x80000125, Pt1 SET = 0x80001125 (bit 12).
    R8OcmbMailbox mb(bus, maxOcmbPolls);
    for (std::size_t idx = 0u; idx < data.pCoreTrl.size(); ++idx) {
        auto &pt = data.pCoreTrl[idx];
        if (pt.temp0C > OctvbNvl::kPoint0MaxTempC) pt.temp0C = OctvbNvl::kPoint0MaxTempC;
        if (pt.temp0C < 0) pt.temp0C = 0;
        if (pt.temp1C > OctvbNvl::kPoint1MaxTempC) pt.temp1C = OctvbNvl::kPoint1MaxTempC;
        if (pt.temp1C < 0) pt.temp1C = 0;

        const std::uint32_t idxShift = (static_cast<std::uint32_t>(idx) & 0xffu) << 16;
        const std::uint32_t eax0 = static_cast<std::uint32_t>(pt.temp0C & 0xff) |
                                   (static_cast<std::uint32_t>(pt.ratio0 & 0xff) << 8);
        const OcmbResult r0 = mb.transact(0u, 0x80000125u | idxShift, eax0, true, true);
        if (r0.error != 0) return r0.error;

        const std::uint32_t eax1 = static_cast<std::uint32_t>(pt.temp1C & 0xff) |
                                   (static_cast<std::uint32_t>(pt.ratio1 & 0xff) << 8);
        const OcmbResult r1 = mb.transact(0u, 0x80001125u | idxShift, eax1, true, true);
        if (r1.error != 0) return r1.error;
    }

    const std::size_t pCount = data.pCoreTrl.size();
    for (std::size_t idx = 0u; idx < data.eCoreTrl.size(); ++idx) {
        auto &pt = data.eCoreTrl[idx];
        if (pt.temp0C > OctvbNvl::kPoint0MaxTempC) pt.temp0C = OctvbNvl::kPoint0MaxTempC;
        if (pt.temp0C < 0) pt.temp0C = 0;
        if (pt.temp1C > OctvbNvl::kPoint1MaxTempC) pt.temp1C = OctvbNvl::kPoint1MaxTempC;
        if (pt.temp1C < 0) pt.temp1C = 0;

        const std::uint32_t idxShift = (static_cast<std::uint32_t>(pCount + idx) & 0xffu) << 16;
        const std::uint32_t eax0 = static_cast<std::uint32_t>(pt.temp0C & 0xff) |
                                   (static_cast<std::uint32_t>(pt.ratio0 & 0xff) << 8);
        const OcmbResult r0 = mb.transact(0u, 0x80000125u | idxShift, eax0, true, true);
        if (r0.error != 0) return r0.error;

        const std::uint32_t eax1 = static_cast<std::uint32_t>(pt.temp1C & 0xff) |
                                   (static_cast<std::uint32_t>(pt.ratio1 & 0xff) << 8);
        const OcmbResult r1 = mb.transact(0u, 0x80001125u | idxShift, eax1, true, true);
        if (r1.error != 0) return r1.error;
    }
    return 0;
}

// ============================================================================
// 4. Shared Worker Model (Q16)
// ============================================================================

IntelCtlWorkerResult runIntelCtlWorkingThread1(IntelCtlWorkerFamily family,
                                               R8PrimeStressControl &primer) {
    (void)family;
    IntelCtlWorkerResult res;
    res.error = primer.stressitCmdStop();
    res.stressStopInvoked = true;
    return res;
}

IntelCtlWorkerResult runIntelCtlWorkingThread2(IntelCtlWorkerFamily family,
                                               const std::string &coreList,
                                               const std::string &groupArg,
                                               const R8PlatformEnv *env,
                                               R84S04aMode mode) {
    IntelCtlWorkerResult res;
    if (family == IntelCtlWorkerFamily::IntelCtl3) {
        // intel_ctl3_Working_Thread2::run (0x5ce140) is 5B endbr64; ret
        res.formattedCommand.clear();
    } else if (family == IntelCtlWorkerFamily::IntelCtl2) {
        if (env) (void)env->isProcessRunning("StressAVX512Win.exe");
        res.formattedCommand = coreList + " 1";
    } else {
        // intel_ctl5 / intel_ctl6 format corenumbers + " " + group then discard
        res.formattedCommand = coreList + " " + groupArg;
    }

    if (mode == R84S04aMode::SafeHardwareWrite) {
        res.notSupportedOnLinux = true;
        res.error = -ENOTSUP;
    } else {
        res.linuxNoOpStub = true;
        res.error = 0;
    }
    return res;
}

// ============================================================================
// 5. Group B -- intel_ctl6 Catalogs, Binary .pro Codec & Controller
// ============================================================================

const std::vector<const char *> &intelCtl6VoltageDomains() {
    static const std::vector<const char *> kDomains = {
        "0 IA PCore [CU0/CU1]",
        "0 IA ECore [CU0/CU1]",
        "1 GT",
        "2 Ring [CU0/CU1]",
        "3 GT Media",
        "4 System Agent",
        "5 IA ATOM",
        "6 MemSS",
        "7 Compute SAF",
        "8 NPU"
    };
    return kDomains;
}

const std::vector<IntelCtl6Domain2Entry> &intelCtl6Domain2Catalog() {
    static const std::vector<IntelCtl6Domain2Entry> kCatalog = {
        // 19 Base settings (exact ELF intel_ctl6::on_pushButton_4_clicked @ 0x6257a0)
        {0u,  "PL1", 0x610u, 0u, 0u, 0u, 14u},
        {1u,  "PL2", 0x610u, 0u, 0u, 32u, 46u},
        {2u,  "TAU", 0x610u, 0u, 0u, 17u, 23u},
        {3u,  "IA ICCMAX", 0u, 0x80000016u, 0x80000017u, 0u, 9u},
        {4u,  "ICCMAX Unlimit", 0u, 0x80000016u, 0x80000017u, 31u, 31u},
        {5u,  "OCMB Max Core Ratio", 0u, 0x80000010u, 0x80000011u, 0u, 7u},
        {6u,  "OCMB Max Per Core Ratio", 0u, 0x8000001cu, 0x8000001du, 0u, 7u},
        {7u,  "OCMB Max Ring Ratio", 0u, 0x80000210u, 0x80000211u, 0u, 7u},
        {8u,  "OCMB Max Atom Ratio", 0u, 0x80000510u, 0x80000511u, 0u, 7u},
        {9u,  "Min Ring Ratio", 0x620u, 0u, 0u, 8u, 14u},
        {10u, "Max Ring Ratio", 0x620u, 0u, 0u, 0u, 6u},
        {11u, "OS Max Ratio", 0x199u, 0u, 0u, 8u, 15u},
        {12u, "HWP Min Ratio", 0x774u, 0u, 0u, 0u, 7u},
        {13u, "HWP Max Ratio", 0x774u, 0u, 0u, 8u, 15u},
        {14u, "BCLK Aware", 0u, 0x80000014u, 0x80000015u, 2u, 2u},
        {15u, "Disable Ring DownBin", 0u, 0x80000018u, 0x80000019u, 1u, 1u},
        {16u, "Disable TVB Clipping", 0u, 0x80000018u, 0x80000019u, 3u, 3u},
        {17u, "Disable TVB V Opt", 0u, 0x80000018u, 0x80000019u, 4u, 4u},
        {18u, "Disable TVB Vmax Stress", 0u, 0x80000018u, 0x80000019u, 5u, 5u},
        // 16 NVL POWER_CTL_* (MSR 0x1fc)
        {19u, "POWER_CTL_PCH_NEG_DISABLE", 0x1fcu, 0u, 0u, 35u, 35u},
        {20u, "POWER_CTL_LTR_IIO_DISABLE", 0x1fcu, 0u, 0u, 29u, 29u},
        {21u, "POWER_CTL_PWR_PERF_TUNING_CFG_MODE", 0x1fcu, 0u, 0u, 25u, 25u},
        {22u, "POWER_CTL_PWR_PERF_TUNING_ENABLE_DYN_SWITCHING", 0x1fcu, 0u, 0u, 24u, 24u},
        {23u, "POWER_CTL_CSTATE_PREWAKE_DISABLE", 0x1fcu, 0u, 0u, 30u, 30u},
        {24u, "POWER_CTL_DISABLE_AUTONOMOUS", 0x1fcu, 0u, 0u, 28u, 28u},
        {25u, "POWER_CTL_DISABLE_OOK", 0x1fcu, 0u, 0u, 27u, 27u},
        {26u, "POWER_CTL_DISABLE_SA_OPTIMIZATION", 0x1fcu, 0u, 0u, 26u, 26u},
        {27u, "POWER_CTL_DISABLE_RING_EE", 0x1fcu, 0u, 0u, 23u, 23u},
        {28u, "POWER_CTL_VR_THERM_ALERT_DISABLE", 0x1fcu, 0u, 0u, 22u, 22u},
        {29u, "POWER_CTL_VR_THERM_ALERT_DISABLE_LOCK", 0x1fcu, 0u, 0u, 21u, 21u},
        {30u, "POWER_CTL_RTH_DISABLE", 0x1fcu, 0u, 0u, 20u, 20u},
        {31u, "POWER_CTL_EE_TURBO_DISABLE", 0x1fcu, 0u, 0u, 19u, 19u},
        {32u, "POWER_CTL_PWR_PERF_PLTFRM_OVR", 0x1fcu, 0u, 0u, 18u, 18u},
        {33u, "POWER_CTL_SAPM_IMC_C2_POLICY", 0x1fcu, 0u, 0u, 2u, 2u},
        {34u, "POWER_CTL_C1E_ENABLE", 0x1fcu, 0u, 0u, 1u, 1u},
        // 10 NVL VR_MISC_CONFIG_* (MSR 0x603)
        {35u, "VR_MISC_CONFIG_MIN_VID", 0x603u, 0u, 0u, 0u, 7u},
        {36u, "VR_MISC_CONFIG_LEAK_LOAD_LINE_R", 0x603u, 0u, 0u, 8u, 15u},
        {37u, "VR_MISC_CONFIG_IDLE_LOAD_LINE_R", 0x603u, 0u, 0u, 16u, 23u},
        {38u, "VR_MISC_CONFIG_DYNAMIC_LOAD_LINE_R", 0x603u, 0u, 0u, 24u, 31u},
        {39u, "VR_MISC_CONFIG_SLOW_SLEW_RATE_CONFIG", 0x603u, 0u, 0u, 32u, 33u},
        {40u, "VR_MISC_CONFIG_IDLE_ENTRY_DECAY_ENABLE", 0x603u, 0u, 0u, 34u, 34u},
        {41u, "VR_MISC_CONFIG_IDLE_ENTRY_RAMP_RATE", 0x603u, 0u, 0u, 35u, 38u},
        {42u, "VR_MISC_CONFIG_IDLE_EXIT_RAMP_RATE", 0x603u, 0u, 0u, 39u, 42u},
        {43u, "VR_MISC_CONFIG_IOUT_SLOPE", 0x603u, 0u, 0u, 43u, 52u},
        {44u, "VR_MISC_CONFIG_IOUT_OFFSET", 0x603u, 0u, 0u, 53u, 60u}
    };
    return kCatalog;
}

std::vector<std::uint8_t> serializeIntelCtl6Profile(const IntelCtl6BinaryProfile &p) {
    // Exact 0x18f2-byte wire layout verified from ELF intel_ctl6::PB11/PB12 (0x62aa80 / 0x62d720).
    std::vector<std::uint8_t> buf(kIntelCtl6ProfileBytes, 0u);
    auto encodeBclkU16 = [](float mhz) -> std::uint16_t {
        if (!std::isfinite(mhz) || mhz <= 0.0f) return 0u;
        const double scaled = std::floor(static_cast<double>(mhz) * 100.0 + 0.5);
        if (scaled < 0.0) return 0u;
        if (scaled > 65535.0) return 65535u;
        return static_cast<std::uint16_t>(scaled);
    };

    // +0x0000..+0x001f: 32-byte reserved header
    for (std::size_t i = 0u; i < 32u; ++i) {
        buf[i] = p.reservedHeader[i];
    }
    // +0x0020..+0x0025: 3x u16 BCLK * 100 (local_1918, local_1916, local_1914)
    writeLe16(buf, 0x0020u, encodeBclkU16(p.cpuBclkMhz));
    writeLe16(buf, 0x0022u, encodeBclkU16(p.socBclkMhz));
    writeLe16(buf, 0x0024u, encodeBclkU16(p.pcieBclkMhz));
    // +0x0026..+0x00a5: 128 per-core ratio bytes
    for (std::size_t i = 0u; i < kMaxProfileCores; ++i) {
        buf[0x0026u + i] = p.perCoreRatios[i];
    }
    // +0x00a6..+0x02a5: 128 x uint32 per-core OCMB 0x80000010/11
    for (std::size_t i = 0u; i < kMaxProfileCores; ++i) {
        writeLe32(buf, 0x00a6u + i * 4u, p.perCoreOcmb0010[i]);
    }
    // +0x02a6..+0x04a5: 128 x uint32 per-core OCMB 0x80000026/27
    for (std::size_t i = 0u; i < kMaxProfileCores; ++i) {
        writeLe32(buf, 0x02a6u + i * 4u, p.perCoreOcmb0026[i]);
    }
    // +0x04a6..+0x06a5: 128 x uint32 per-core OCMB 0x80000210/11
    for (std::size_t i = 0u; i < kMaxProfileCores; ++i) {
        writeLe32(buf, 0x04a6u + i * 4u, p.perCoreOcmb0210[i]);
    }
    // +0x06a6..+0x15a5: 128 x 15 x int16 per-core VF offsets
    for (std::size_t i = 0u; i < kMaxProfileCores; ++i) {
        for (std::size_t pt = 0u; pt < kMaxVfPointsPerCore; ++pt) {
            const std::size_t off = 0x06a6u + (i * kMaxVfPointsPerCore + pt) * 2u;
            writeLe16(buf, off, static_cast<std::uint16_t>(p.perCoreVfOffsets[i][pt]));
        }
    }
    // +0x15a6..+0x1625: 128 per-core VF counts
    for (std::size_t i = 0u; i < kMaxProfileCores; ++i) {
        buf[0x15a6u + i] = p.perCoreVfCounts[i];
    }
    // +0x1626..+0x1635: 4x uint32 global domain OCMB words (GT 0x110, MemSS 0x610, SAF 0x710, NPU 0x810)
    const std::uint32_t gtWord = (p.gtOcmb110 != 0u) ? p.gtOcmb110 : static_cast<std::uint32_t>(p.gtRatio);
    const std::uint32_t memssWord = (p.memssOcmb610 != 0u) ? p.memssOcmb610 : static_cast<std::uint32_t>(p.memssRatio);
    const std::uint32_t safWord = p.safOcmb710;
    const std::uint32_t npuWord = (p.npuOcmb810 != 0u) ? p.npuOcmb810 : static_cast<std::uint32_t>(p.npuRatio);
    writeLe32(buf, 0x1626u, gtWord);
    writeLe32(buf, 0x162au, memssWord);
    writeLe32(buf, 0x162eu, safWord);
    writeLe32(buf, 0x1632u, npuWord);
    // +0x1636 reserved, +0x1637 NGU ratio
    buf[0x1636u] = p.reserved1636;
    buf[0x1637u] = p.nguRatio;
    // +0x1638..+0x1677: 8x8B TRL arrays (P CCD0 rat/cnt, P CCD1 rat/cnt, E CCD0 rat/cnt, E CCD1 rat/cnt)
    for (std::size_t i = 0u; i < 8u; ++i) {
        buf[0x1638u + i] = p.ccd0PTrl[i];
        buf[0x1640u + i] = p.ccd0PCounts[i];
        buf[0x1648u + i] = p.ccd1PTrl[i];
        buf[0x1650u + i] = p.ccd1PCounts[i];
        buf[0x1658u + i] = p.ccd0ETrl[i];
        buf[0x1660u + i] = p.ccd0ECounts[i];
        buf[0x1668u + i] = p.ccd1ETrl[i];
        buf[0x1670u + i] = p.ccd1ECounts[i];
    }
    // +0x1678..+0x168b: 5x uint32 OCMB flag words (0x14, 0x18, 0x16, 0x1a, 0x20 exact wire order)
    writeLe32(buf, 0x1678u, p.ocmb0014);
    writeLe32(buf, 0x167cu, p.ocmb0018);
    writeLe32(buf, 0x1680u, p.ocmb0016);
    writeLe32(buf, 0x1684u, p.ocmb001a);
    writeLe32(buf, 0x1688u, p.ocmb0020);
    // +0x168c..+0x168d: coreCount
    writeLe16(buf, 0x168cu, p.coreCount);
    // +0x168e..+0x1692: UFS CCD0/1 max/min & checkbox flags (exact local_2aa..local_2a6 order)
    buf[0x168eu] = p.ufsCcd0Max;
    buf[0x168fu] = p.ufsCcd1Max;
    buf[0x1690u] = p.ufsCcd0Min;
    buf[0x1691u] = p.ufsCcd1Min;
    buf[0x1692u] = p.flags;
    // +0x1693 / +0x1694..+0x16b1: ring VF count & offsets
    buf[0x1693u] = p.ringVfCount;
    for (std::size_t pt = 0u; pt < kMaxVfPointsPerCore; ++pt) {
        writeLe16(buf, 0x1694u + pt * 2u, static_cast<std::uint16_t>(p.ringVfOffsets[pt]));
    }
    // +0x16b2..+0x16d1: planar SoA OCTVB P-TRL (4x8B: t0[8], r0[8], t1[8], r1[8])
    for (std::size_t i = 0u; i < 8u; ++i) {
        buf[0x16b2u + i] = static_cast<std::uint8_t>(p.octvbPTrl[i].temp0C & 0xff);
        buf[0x16bau + i] = static_cast<std::uint8_t>(p.octvbPTrl[i].ratio0 & 0xff);
        buf[0x16c2u + i] = static_cast<std::uint8_t>(p.octvbPTrl[i].temp1C & 0xff);
        buf[0x16cau + i] = static_cast<std::uint8_t>(p.octvbPTrl[i].ratio1 & 0xff);
    }
    // +0x16d2..+0x17d1: planar SoA OCTVB P-Percore (4x64B)
    for (std::size_t i = 0u; i < 64u; ++i) {
        buf[0x16d2u + i] = static_cast<std::uint8_t>(p.octvbPerCore[i].temp0C & 0xff);
        buf[0x1712u + i] = static_cast<std::uint8_t>(p.octvbPerCore[i].ratio0 & 0xff);
        buf[0x1752u + i] = static_cast<std::uint8_t>(p.octvbPerCore[i].temp1C & 0xff);
        buf[0x1792u + i] = static_cast<std::uint8_t>(p.octvbPerCore[i].ratio1 & 0xff);
    }
    // +0x17d2..+0x17f1: planar SoA OCTVB E-TRL (4x8B)
    for (std::size_t i = 0u; i < 8u; ++i) {
        buf[0x17d2u + i] = static_cast<std::uint8_t>(p.octvbETrl[i].temp0C & 0xff);
        buf[0x17dau + i] = static_cast<std::uint8_t>(p.octvbETrl[i].ratio0 & 0xff);
        buf[0x17e2u + i] = static_cast<std::uint8_t>(p.octvbETrl[i].temp1C & 0xff);
        buf[0x17eau + i] = static_cast<std::uint8_t>(p.octvbETrl[i].ratio1 & 0xff);
    }
    // +0x17f2..+0x18f1: planar SoA OCTVB E-Percore (4x64B)
    for (std::size_t i = 0u; i < 64u; ++i) {
        buf[0x17f2u + i] = static_cast<std::uint8_t>(p.octvbEPerCore[i].temp0C & 0xff);
        buf[0x1832u + i] = static_cast<std::uint8_t>(p.octvbEPerCore[i].ratio0 & 0xff);
        buf[0x1872u + i] = static_cast<std::uint8_t>(p.octvbEPerCore[i].temp1C & 0xff);
        buf[0x18b2u + i] = static_cast<std::uint8_t>(p.octvbEPerCore[i].ratio1 & 0xff);
    }
    return buf;
}

ProfileDecodeResult deserializeIntelCtl6Profile(const std::vector<std::uint8_t> &bytes,
                                                IntelCtl6BinaryProfile &out,
                                                R84S04aMode mode) {
    ProfileDecodeResult res;
    res.actualBytes = bytes.size();
    res.expectedBytes = kIntelCtl6ProfileBytes;
    out = IntelCtl6BinaryProfile{};

    if (bytes.size() < kIntelCtl6ProfileBytes) {
        res.error = -EINVAL;
        res.undersizedRejected = true;
        res.dialogTitle = "Error";
        res.dialogBody = "File wrong size!";
        return res;
    }
    if (bytes.size() > kIntelCtl6ProfileBytes) {
        // Q18 CRITICAL GUARD: original ELF only checks `file_size > 0x18f1`,
        // causing a stack buffer overflow into rbp-0x38 canary on oversized files!
        if (mode == R84S04aMode::SafeHardwareWrite) {
            res.error = -EINVAL;
            res.oversizedRejected = true;
            res.dialogTitle = "Error";
            res.dialogBody = "File wrong size!";
            return res;
        }
        // Even in FaithfulElfReplay, NEVER overflow the stack!
        res.error = -EOVERFLOW;
        res.wouldOverflowStack = true;
        res.dialogTitle = "Error";
        res.dialogBody = "Q18 stack overflow prevented";
        return res;
    }

    for (std::size_t i = 0u; i < 32u; ++i) {
        out.reservedHeader[i] = bytes[i];
    }
    out.cpuBclkMhz = static_cast<float>(static_cast<double>(readLe16(bytes, 0x0020u)) / 100.0);
    out.socBclkMhz = static_cast<float>(static_cast<double>(readLe16(bytes, 0x0022u)) / 100.0);
    out.pcieBclkMhz = static_cast<float>(static_cast<double>(readLe16(bytes, 0x0024u)) / 100.0);

    for (std::size_t i = 0u; i < kMaxProfileCores; ++i) {
        out.perCoreRatios[i] = bytes[0x0026u + i];
        out.perCoreOcmb0010[i] = readLe32(bytes, 0x00a6u + i * 4u);
        out.perCoreOcmb0026[i] = readLe32(bytes, 0x02a6u + i * 4u);
        out.perCoreOcmb0210[i] = readLe32(bytes, 0x04a6u + i * 4u);
        for (std::size_t pt = 0u; pt < kMaxVfPointsPerCore; ++pt) {
            const std::size_t off = 0x06a6u + (i * kMaxVfPointsPerCore + pt) * 2u;
            out.perCoreVfOffsets[i][pt] = static_cast<std::int16_t>(readLe16(bytes, off));
        }
        out.perCoreVfCounts[i] = bytes[0x15a6u + i];
    }
    out.gtOcmb110 = readLe32(bytes, 0x1626u);
    out.memssOcmb610 = readLe32(bytes, 0x162au);
    out.safOcmb710 = readLe32(bytes, 0x162eu);
    out.npuOcmb810 = readLe32(bytes, 0x1632u);
    out.gtRatio = static_cast<std::uint8_t>(out.gtOcmb110 & 0xffu);
    out.memssRatio = static_cast<std::uint8_t>(out.memssOcmb610 & 0xffu);
    out.npuRatio = static_cast<std::uint8_t>(out.npuOcmb810 & 0xffu);
    out.reserved1636 = bytes[0x1636u];
    out.nguRatio = bytes[0x1637u];
    for (std::size_t i = 0u; i < 8u; ++i) {
        out.ccd0PTrl[i] = bytes[0x1638u + i];
        out.ccd0PCounts[i] = bytes[0x1640u + i];
        out.ccd1PTrl[i] = bytes[0x1648u + i];
        out.ccd1PCounts[i] = bytes[0x1650u + i];
        out.ccd0ETrl[i] = bytes[0x1658u + i];
        out.ccd0ECounts[i] = bytes[0x1660u + i];
        out.ccd1ETrl[i] = bytes[0x1668u + i];
        out.ccd1ECounts[i] = bytes[0x1670u + i];
    }
    out.ocmb0014 = readLe32(bytes, 0x1678u);
    out.ocmb0018 = readLe32(bytes, 0x167cu);
    out.ocmb0016 = readLe32(bytes, 0x1680u);
    out.ocmb001a = readLe32(bytes, 0x1684u);
    out.ocmb0020 = readLe32(bytes, 0x1688u);
    out.coreCount = readLe16(bytes, 0x168cu);
    out.ufsCcd0Max = bytes[0x168eu];
    out.ufsCcd1Max = bytes[0x168fu];
    out.ufsCcd0Min = bytes[0x1690u];
    out.ufsCcd1Min = bytes[0x1691u];
    out.flags = bytes[0x1692u];
    out.ringVfCount = bytes[0x1693u];
    for (std::size_t pt = 0u; pt < kMaxVfPointsPerCore; ++pt) {
        out.ringVfOffsets[pt] = static_cast<std::int16_t>(readLe16(bytes, 0x1694u + pt * 2u));
    }
    for (std::size_t i = 0u; i < 8u; ++i) {
        out.octvbPTrl[i].temp0C = static_cast<int>(bytes[0x16b2u + i]);
        out.octvbPTrl[i].ratio0 = static_cast<int>(bytes[0x16bau + i]);
        out.octvbPTrl[i].temp1C = static_cast<int>(bytes[0x16c2u + i]);
        out.octvbPTrl[i].ratio1 = static_cast<int>(bytes[0x16cau + i]);

        out.octvbETrl[i].temp0C = static_cast<int>(bytes[0x17d2u + i]);
        out.octvbETrl[i].ratio0 = static_cast<int>(bytes[0x17dau + i]);
        out.octvbETrl[i].temp1C = static_cast<int>(bytes[0x17e2u + i]);
        out.octvbETrl[i].ratio1 = static_cast<int>(bytes[0x17eau + i]);
    }
    for (std::size_t i = 0u; i < 64u; ++i) {
        out.octvbPerCore[i].temp0C = static_cast<int>(bytes[0x16d2u + i]);
        out.octvbPerCore[i].ratio0 = static_cast<int>(bytes[0x1712u + i]);
        out.octvbPerCore[i].temp1C = static_cast<int>(bytes[0x1752u + i]);
        out.octvbPerCore[i].ratio1 = static_cast<int>(bytes[0x1792u + i]);

        out.octvbEPerCore[i].temp0C = static_cast<int>(bytes[0x17f2u + i]);
        out.octvbEPerCore[i].ratio0 = static_cast<int>(bytes[0x1832u + i]);
        out.octvbEPerCore[i].temp1C = static_cast<int>(bytes[0x1872u + i]);
        out.octvbEPerCore[i].ratio1 = static_cast<int>(bytes[0x18b2u + i]);
    }
    return res;
}

// ---------------------------------------------------------------------------
// IntelCtl6Controller implementation
// ---------------------------------------------------------------------------

IntelCtl6Controller::IntelCtl6Controller(const R8CoreTopology &topo,
                                         std::uint64_t mchbarBase,
                                         bool restrictedReadOnly,
                                         unsigned maxOcmbPolls)
    : topo_(topo),
      nvlCpu_(mchbarBase),
      restrictedReadOnly_(restrictedReadOnly),
      maxOcmbPolls_(maxOcmbPolls == 0u ? kDefaultOcmbMaxPolls : maxOcmbPolls) {
    coresWidget_.initialize(topo_.physicalCores, 0, &topo_);
    left_.spLabel = "Overall SP: " + std::to_string(topo_.overallSp);
}

S04aStatus IntelCtl6Controller::init(const IntelCtl6Deps &deps, R84S04aMode mode) {
    S04aStatus st;
    if (!deps.bus) {
        st.error = -EINVAL;
        return st;
    }
    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) {
        st.error = cpuRc;
        return st;
    }

    hasExtClkgen_ = false;
    usedMbSmbFallback_ = false;
    xocConnectCount_ = 1u; // R8 removed duplicate pushButton_14 connection

    if (deps.env) {
        const std::string mobo = deps.env->motherboardName();
        isMaximusOrVzedc_ = (mobo.find("MAXIMUS") != std::string::npos ||
                             mobo.find("VZEDC") != std::string::npos);
    }

    // External clockgen 0xd2 probe: ASUS EC SMBus first, then NEW R8 MB_SMB fallback!
    std::uint8_t probeByte = 0u;
    bool found0xd2 = false;
    if (deps.ec) {
        if (deps.ec->readEcI2c(0xd2u, 0u, &probeByte, 1u) == 0) {
            found0xd2 = true;
            st.opsLog.push_back("clkgen_probe_ec_0xd2=hit");
        }
    }
    if (!found0xd2 && deps.mbSmb) {
        if (deps.mbSmb->readByte(0xd2u, 0u, probeByte) == 0) {
            found0xd2 = true;
            usedMbSmbFallback_ = true;
            st.opsLog.push_back("clkgen_probe_mbsmb_0xd2=hit");
        }
    }
    if (found0xd2) {
        hasExtClkgen_ = true;
        if (deps.clkgen) {
            if (deps.clkgen->getButtonStep() == 0.0f) {
                deps.clkgen->setButtonStep(0.1f);
                st.opsLog.push_back("clkgen_9595_button_step=0.1");
            }
        }
    }

    const S04aStatus ref = refresh(deps, mode);
    if (ref.error != 0) {
        st.error = ref.error;
    }
    for (const auto &op : ref.opsLog) st.opsLog.push_back(op);
    return st;
}

S04aStatus IntelCtl6Controller::onDynamicClicked(const IntelCtl6Deps &deps, R84S04aMode mode) {
    S04aStatus st;
    if (!deps.bus || !deps.dynFreq) {
        st.error = -EINVAL;
        return st;
    }
    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) {
        st.error = cpuRc;
        return st;
    }

    const bool enabling = !dynamicMemOn_;
    const int dynArg = enabling ? 1 : 2;
    const std::uint32_t ocmbCmd = enabling ? 0x8040001eu : 0x8020001eu;

    int rc = deps.dynFreq->setDynamicFreq(dynArg);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    st.opsLog.push_back("set_dynamic_freq=" + std::to_string(dynArg));

    rc = deps.bus->clock().delayUs(100000u); // usleep(0x186a0) = 100 ms
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    st.opsLog.push_back("delay_us=100000");

    R8OcmbMailbox mb(*deps.bus, kDynamicOcmbMaxPolls);
    const OcmbResult r = mb.transact(0u, ocmbCmd, 0u, true, true, kDynamicOcmbMaxPolls);
    lastDynamicPolls_ = r.polls;
    st.opsLog.push_back("ocmb_cmd=" + std::to_string(ocmbCmd) + " polls=" + std::to_string(r.polls));

    if (r.error != 0) {
        if (mode == R84S04aMode::SafeHardwareWrite) {
            st.error = r.error;
            return st; // Do NOT flip dynamicMemOn_ on timeout/bus failure!
        }
        // FaithfulElfReplay flips dynamicMemOn_ even after poll cap exhausted
        if (r.error != -ETIMEDOUT) {
            st.error = r.error;
            return st;
        }
    }

    dynamicMemOn_ = enabling;
    left_.dynamicMemOn = dynamicMemOn_;
    return st;
}

S04aStatus IntelCtl6Controller::refresh(const IntelCtl6Deps &deps, R84S04aMode mode) {
    (void)mode;
    S04aStatus st;
    if (!deps.bus) {
        st.error = -EINVAL;
        return st;
    }
    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) {
        st.error = cpuRc;
        return st;
    }

    // R8 #3 (ELF 0x610110): SA_PLL_STATUS (0x5848) byte 7 (>> 56, 0 -> 48) is SAF ratio;
    // byte 3 ((uint32_t)saPll >> 24) is SA ratio.
    std::uint64_t saPll = 0u;
    int rc = nvlCpu_.getSaPllStatus(*deps.bus, saPll);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    lastSaPllStatus_ = saPll;
    const unsigned safByte = static_cast<unsigned>((saPll >> 56) & 0xffu);
    const unsigned safRatio = (safByte == 0u) ? 48u : safByte;
    const unsigned saByte = static_cast<unsigned>((static_cast<std::uint32_t>(saPll) >> 24) & 0xffu);
    left_.safRatio = std::to_string(safRatio);
    st.opsLog.push_back("sa_pll_status=" + std::to_string(saPll) +
                        " saf=" + std::to_string(safRatio) +
                        " sa=" + std::to_string(saByte));

    // Read TRLs 0x1ad, 0x1ae, 0x650, 0x651
    std::uint64_t msr1ad = 0u, msr1ae = 0u, msr650 = 0u, msr651 = 0u;
    rc = deps.bus->msrRead(0u, 0x1adu, msr1ad);
    if (rc != 0) { st.error = rc; return st; }
    rc = deps.bus->msrRead(0u, 0x1aeu, msr1ae);
    if (rc != 0) { st.error = rc; return st; }
    rc = deps.bus->msrRead(0u, 0x650u, msr650);
    if (rc != 0) { st.error = rc; return st; }
    rc = deps.bus->msrRead(0u, 0x651u, msr651);
    if (rc != 0) { st.error = rc; return st; }

    for (std::size_t i = 0u; i < 8u; ++i) {
        left_.d0PTrl[i] = std::to_string(static_cast<unsigned>((msr1ad >> (i * 8u)) & 0xffu));
        left_.d0PAct[i] = std::to_string(static_cast<unsigned>((msr1ae >> (i * 8u)) & 0xffu));
        left_.d0ETrl[i] = std::to_string(static_cast<unsigned>((msr650 >> (i * 8u)) & 0xffu));
        left_.d0EAct[i] = std::to_string(static_cast<unsigned>((msr651 >> (i * 8u)) & 0xffu));
    }

    if (hasExtClkgen_ && deps.clkgen) {
        double pcie = 0.0;
        if (deps.clkgen->getPcieMhz(pcie) == 0) {
            left_.pcieBclk = boardQtNumber(pcie);
        }
    }
    return st;
}

S04aStatus IntelCtl6Controller::onApplySpecificCores(const IntelCtl6Deps &deps,
                                                     bool voltageRuleChecked,
                                                     bool prioritizeCcd0,
                                                     R84S04aMode mode) {
    S04aStatus st;
    if (!deps.bus) {
        st.error = -EINVAL;
        return st;
    }
    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) {
        st.error = cpuRc;
        return st;
    }

    int rc = perCoreOverrideEnable(*deps.bus, maxOcmbPolls_);
    if (rc != 0) { st.error = rc; return st; }

    // ELF 0x61f120: pre-drop TRLs to 0x23 when Voltage Rule is active
    if (voltageRuleChecked) {
        rc = writeUniformTrlMsr(*deps.bus, 0u, 0x1adu, 0x23u);
        if (rc != 0) { st.error = rc; return st; }
    }

    const auto &rows = coresWidget_.rows();
    std::uint8_t maxPRatio = 0u;
    std::uint8_t maxERatio = 0u;
    std::array<std::uint8_t, 8> pTrlCcd0{}, pTrlCcd1{}, eTrlCcd0{}, eTrlCcd1{};
    const std::array<std::uint8_t, 8> defaultCounts{{1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u}};

    for (std::size_t i = 0u; i < rows.size(); ++i) {
        const auto &row = rows[i];
        if (row.ratioText.empty()) continue;

        const GranularSuffixParseResult parsed = parseIntelCtl6RatioInput(row.ratioText, mode);
        if (parsed.error != 0) {
            st.error = parsed.error;
            return st;
        }
        if (parsed.hasSecretSuffix) {
            st.addQuirk("Q17");
            st.opsLog.push_back("pb8_secret_12345_core=" + std::to_string(row.coreIndex) +
                                " delta_mhz=" + boardQtNumber(parsed.granularDeltaMhz));
        }

        const int targetRatioInt =
            parsed.targetIntegerRatio < 0 ? 0 : (parsed.targetIntegerRatio > 255 ? 255 : parsed.targetIntegerRatio);
        const std::uint8_t targetRatio = static_cast<std::uint8_t>(targetRatioInt);
        if (parsed.granularDeltaMhz > 0.0) {
            const GranularMinusResult gr = setGranularFrequencyMinus(
                *deps.bus, topo_, row.coreIndex, parsed.granularDeltaMhz, true, mode, maxOcmbPolls_);
            if (gr.error != 0) {
                st.error = gr.error;
                return st;
            }
            if (gr.q12NoPollWitnessed) st.addQuirk("Q12");
        }
        rc = wrRatio(*deps.bus, topo_, row.coreIndex, targetRatio, true, maxOcmbPolls_);
        if (rc != 0) { st.error = rc; return st; }

        // Exact ELF 0x61f120 voltage & offset routing
        const int ratioFloorInt = (targetRatioInt <= row.fusedRatio) ? (row.fusedRatio + 1) : targetRatioInt;
        const std::uint8_t ocmbRatioByte = static_cast<std::uint8_t>(
            ratioFloorInt < 0 ? 0 : (ratioFloorInt > 255 ? 255 : ratioFloorInt));

        R8OcmbMailbox mb(*deps.bus, maxOcmbPolls_);
        const std::uint32_t physId = physIdForCore(topo_, row.coreIndex);

        if (voltageRuleChecked) {
            const double dVar20 = static_cast<double>((targetRatioInt - row.fusedRatio) * 100);
            const double dVar21 = dVar20 * 0.243361436 - 86.7264035;
            const double dVar22 = static_cast<double>(static_cast<int>(std::round(static_cast<double>(row.fusedVidMv))));
            int mvInt = 0;
            if (targetRatioInt * 100 < 6000) {
                mvInt = static_cast<int>(dVar21 + dVar22);
            } else {
                const double hiSlope = dVar20 * 0.482749456 - 121.6181811;
                mvInt = static_cast<int>(((hiSlope + dVar21) * 0.5) + dVar22) - 30;
            }
            int offsetMv = 0;
            if (!row.overrideChecked) {
                mvInt += 20;
                offsetMv = -20;
            }
            if (mvInt < 700) mvInt = 700;
            if (mvInt > 1250) mvInt = 1250; // 0x4e2 hardware ceiling

            const std::uint32_t vidStep = encodeOcmbVoltageStepTrunc(static_cast<double>(mvInt));
            const std::uint32_t payload = static_cast<std::uint32_t>(ocmbRatioByte) |
                                          ((vidStep & 0xfffu) << 8) |
                                          (row.overrideChecked ? 0x100000u : 0u);
            const OcmbResult wrv = mb.transactNvlCore(0u, physId, 0x80000011u, payload, true, false);
            if (wrv.error != 0) { st.error = wrv.error; return st; }

            rc = setPercoreNvlGlobalOffset(*deps.bus, topo_, row.coreIndex, offsetMv, maxOcmbPolls_);
            if (rc != 0) { st.error = rc; return st; }
        } else {
            // Manual branch (!voltageRuleChecked): honor voltageMvText & offsetMvText
            const std::string vTrim = trimAscii(row.voltageMvText);
            const std::string oTrim = trimAscii(row.offsetMvText);
            if (!vTrim.empty() || !oTrim.empty()) {
                int mvInt = 0;
                bool effOverride = false;
                if (!vTrim.empty()) {
                    if (!parseStrictInt(vTrim, mvInt) || mvInt < 0 || mvInt > 4000) {
                        st.error = -EINVAL;
                        return st;
                    }
                    effOverride = row.overrideChecked;
                }
                int offsetMv = 0;
                if (!oTrim.empty()) {
                    if (!parseStrictInt(oTrim, offsetMv) || offsetMv < -1000 || offsetMv > 1000) {
                        st.error = -EINVAL;
                        return st;
                    }
                }
                const std::uint32_t vidStep = encodeOcmbVoltageStepTrunc(static_cast<double>(mvInt));
                const std::uint32_t payload = static_cast<std::uint32_t>(ocmbRatioByte) |
                                              ((vidStep & 0xfffu) << 8) |
                                              (effOverride ? 0x100000u : 0u);
                const OcmbResult wrv = mb.transactNvlCore(0u, physId, 0x80000011u, payload, true, false);
                if (wrv.error != 0) { st.error = wrv.error; return st; }

                rc = setPercoreNvlGlobalOffset(*deps.bus, topo_, row.coreIndex, offsetMv, maxOcmbPolls_);
                if (rc != 0) { st.error = rc; return st; }
            }
        }

        if (row.isECore) {
            if (targetRatio > maxERatio) maxERatio = targetRatio;
            auto &trl = (row.ccdIndex == 0u) ? eTrlCcd0 : eTrlCcd1;
            for (std::size_t s = 0u; s < 8u; ++s) {
                if (targetRatio > trl[s]) trl[s] = targetRatio;
            }
        } else {
            if (targetRatio > maxPRatio) maxPRatio = targetRatio;
            auto &trl = (row.ccdIndex == 0u) ? pTrlCcd0 : pTrlCcd1;
            for (std::size_t s = 0u; s < 8u; ++s) {
                if (targetRatio > trl[s]) trl[s] = targetRatio;
            }
        }
    }

    if (maxPRatio > 0u) {
        if (pTrlCcd0[0] > 0u) {
            rc = nvlSetOcTurboRatioLimits(*deps.bus, false, 0u, pTrlCcd0, defaultCounts, maxOcmbPolls_);
            if (rc != 0) { st.error = rc; return st; }
        }
        if (topo_.ccdCount > 1u && pTrlCcd1[0] > 0u) {
            rc = nvlSetOcTurboRatioLimits(*deps.bus, false, 1u, pTrlCcd1, defaultCounts, maxOcmbPolls_);
            if (rc != 0) { st.error = rc; return st; }
        }
        rc = writeUniformTrlMsr(*deps.bus, 0u, 0x1adu, maxPRatio);
        if (rc != 0) { st.error = rc; return st; }
    }
    if (maxERatio > 0u) {
        if (eTrlCcd0[0] > 0u) {
            rc = nvlSetOcTurboRatioLimits(*deps.bus, true, 0u, eTrlCcd0, defaultCounts, maxOcmbPolls_);
            if (rc != 0) { st.error = rc; return st; }
        }
        if (topo_.ccdCount > 1u && eTrlCcd1[0] > 0u) {
            rc = nvlSetOcTurboRatioLimits(*deps.bus, true, 1u, eTrlCcd1, defaultCounts, maxOcmbPolls_);
            if (rc != 0) { st.error = rc; return st; }
        }
        rc = writeUniformTrlMsr(*deps.bus, 0u, 0x650u, maxERatio);
        if (rc != 0) { st.error = rc; return st; }
    }
    const std::uint8_t topRatio = maxPRatio >= maxERatio ? maxPRatio : maxERatio;
    if (topRatio > 0u) {
        rc = wr199AllCores(*deps.bus, topo_.logicalCores, topRatio);
        if (rc != 0) { st.error = rc; return st; }
    }
    if (prioritizeCcd0) {
        st.opsLog.push_back("prioritize_ccd0=1");
    }
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

S04aStatus IntelCtl6Controller::onSynchAllP(const IntelCtl6Deps &deps,
                                            const std::string &ratioText,
                                            R84S04aMode mode) {
    S04aStatus st;
    if (!deps.bus) { st.error = -EINVAL; return st; }
    if (trimAscii(ratioText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }

    double val = 0.0;
    if (mode == R84S04aMode::SafeHardwareWrite) {
        if (!parseStrictDouble(ratioText, val) || val <= 0.0 || val > 255.0) {
            st.error = -EINVAL;
            return st;
        }
    } else {
        const double rawVal = boardQtToDouble(ratioText);
        val = std::isfinite(rawVal) ? clampDouble(rawVal, 0.0, 255.0) : 0.0;
    }

    const double floored = std::floor(val);
    const bool isFrac = (val > floored);
    const int targetInt = isFrac ? static_cast<int>(floored) + 1 : static_cast<int>(floored);
    const double deltaMhz = isFrac ? (static_cast<double>(targetInt) - val) * 100.0 : 0.0;
    const std::uint8_t ratioByte = static_cast<std::uint8_t>(targetInt < 0 ? 0 : (targetInt > 255 ? 255 : targetInt));

    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    for (unsigned i = 0u; i < topo_.physicalCores; ++i) {
        const bool isP = (i >= topo_.coreTypes.size()) || (topo_.coreTypes[i] == 1u);
        if (!isP) continue;
        if (deltaMhz > 0.0) {
            const GranularMinusResult gr = setGranularFrequencyMinus(
                *deps.bus, topo_, i, deltaMhz, true, mode, maxOcmbPolls_);
            if (gr.error != 0) { st.error = gr.error; return st; }
        }
        const int rc = wrRatio(*deps.bus, topo_, i, ratioByte, true, maxOcmbPolls_);
        if (rc != 0) { st.error = rc; return st; }
    }
    int rc = writeUniformTrlMsr(*deps.bus, 0u, 0x1adu, ratioByte);
    if (rc != 0) { st.error = rc; return st; }
    rc = wr199AllCores(*deps.bus, topo_.logicalCores, ratioByte);
    if (rc != 0) { st.error = rc; return st; }

    st.opsLog.push_back("synch_all_p=" + boardQtNumber(val));
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

S04aStatus IntelCtl6Controller::onSynchAllE(const IntelCtl6Deps &deps,
                                            const std::string &ratioText,
                                            R84S04aMode mode) {
    S04aStatus st;
    if (!deps.bus) { st.error = -EINVAL; return st; }
    if (trimAscii(ratioText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }

    double val = 0.0;
    if (mode == R84S04aMode::SafeHardwareWrite) {
        if (!parseStrictDouble(ratioText, val) || val <= 0.0 || val > 255.0) {
            st.error = -EINVAL;
            return st;
        }
    } else {
        const double rawVal = boardQtToDouble(ratioText);
        val = std::isfinite(rawVal) ? clampDouble(rawVal, 0.0, 255.0) : 0.0;
    }

    const double floored = std::floor(val);
    const bool isFrac = (val > floored);
    const int targetInt = isFrac ? static_cast<int>(floored) + 1 : static_cast<int>(floored);
    const double deltaMhz = isFrac ? (static_cast<double>(targetInt) - val) * 100.0 : 0.0;
    const std::uint8_t ratioByte = static_cast<std::uint8_t>(targetInt < 0 ? 0 : (targetInt > 255 ? 255 : targetInt));

    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    for (unsigned i = 0u; i < topo_.physicalCores; ++i) {
        const bool isE = (i < topo_.coreTypes.size()) && (topo_.coreTypes[i] == 0u);
        if (!isE) continue;
        if (deltaMhz > 0.0) {
            const GranularMinusResult gr = setGranularFrequencyMinus(
                *deps.bus, topo_, i, deltaMhz, true, mode, maxOcmbPolls_);
            if (gr.error != 0) { st.error = gr.error; return st; }
        }
        const int rc = wrRatio(*deps.bus, topo_, i, ratioByte, true, maxOcmbPolls_);
        if (rc != 0) { st.error = rc; return st; }
    }
    int rc = writeUniformTrlMsr(*deps.bus, 0u, 0x650u, ratioByte);
    if (rc != 0) { st.error = rc; return st; }
    rc = wr199AllCores(*deps.bus, topo_.logicalCores, ratioByte);
    if (rc != 0) { st.error = rc; return st; }

    st.opsLog.push_back("synch_all_e=" + boardQtNumber(val));
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

S04aStatus IntelCtl6Controller::onApplyVoltage(const IntelCtl6Deps &deps,
                                               unsigned domainIndex,
                                               IntelVoltageMode vmode,
                                               const std::string &voltageMvText,
                                               R84S04aMode mode) {
    S04aStatus st;
    if (!deps.bus) { st.error = -EINVAL; return st; }
    if (domainIndex >= intelCtl6VoltageDomains().size()) {
        st.error = -EINVAL;
        return st;
    }
    if (trimAscii(voltageMvText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }

    double mv = 0.0;
    if (mode == R84S04aMode::SafeHardwareWrite) {
        if (!parseStrictDouble(voltageMvText, mv)) {
            st.error = -EINVAL;
            return st;
        }
        if (vmode == IntelVoltageMode::Offset) {
            const double steps = mv / kOcmbVidScaleMv;
            const double rounded = steps >= 0.0 ? std::floor(steps + 0.5) : std::ceil(steps - 0.5);
            if (rounded < -1024.0 || rounded > 1023.0) {
                st.error = -EINVAL;
                return st;
            }
        } else if (mv < 0.0 || mv > 4000.0) {
            st.error = -EINVAL;
            return st;
        }
    } else {
        const double rawMv = boardQtToDouble(voltageMvText);
        mv = std::isfinite(rawMv) ? rawMv : 0.0;
    }

    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    int rc = perCoreOverrideEnable(*deps.bus, maxOcmbPolls_);
    if (rc != 0) { st.error = rc; return st; }

    // Map 10 combo indices to OCMB domain nibble (bits[11:8]):
    // 0->0 (IA P-Core per-core), 1->0 (IA E-Core per-core), 2->1 (GT), 3->2 (Ring [CU0/CU1]),
    // 4->3 (GT Media), 5->4 (SA), 6->5 (IA ATOM), 7->6 (MemSS), 8->7 (SAF), 9->8 (NPU)
    const std::uint32_t hwDomain = (domainIndex <= 1u) ? 0u : (domainIndex - 1u);
    const int offsetMvInt = static_cast<int>(clampDouble(mv, -1000.0, 999.0));
    R8OcmbMailbox mb(*deps.bus, maxOcmbPolls_);

    // Helper for Manual/Adaptive OCMB 0x10/0x11 RMW with bounded status 0x04/0x12 -10 stepdown retry.
    // ELF 0x622190: non-core global domains ALWAYS clear bit 20 (& 0xffe000ffu); per-core domains set bit 20 in Manual.
    const auto applyOcmbVoltageRmw = [&](std::uint32_t getCmd,
                                         std::uint32_t setCmd,
                                         std::uint8_t zeroRatioFallback,
                                         bool applyZeroFallback,
                                         bool allowManualOverrideBit) -> int {
        const OcmbResult rd = mb.transact(0u, getCmd, 0u, true, true);
        if (rd.error != 0) return rd.error;

        int vid = static_cast<int>(encodeOcmbVoltageStepTrunc(mv));
        std::uint32_t eax = 0u;
        if (allowManualOverrideBit) {
            eax = (rd.data & 0xfff000ffu) | ((static_cast<std::uint32_t>(vid) & 0xfffu) << 8);
            if (vmode == IntelVoltageMode::Manual) eax |= 0x100000u;
            else eax &= ~0x100000u;
        } else {
            // ELF 0x622190 non-core domains: ALWAYS mask with 0xffe000ffu (clears bit 20 even in Manual!)
            eax = (rd.data & 0xffe000ffu) | ((static_cast<std::uint32_t>(vid) & 0xfffu) << 8);
        }
        if (applyZeroFallback && (eax & 0xffu) == 0u && zeroRatioFallback != 0u) {
            eax |= static_cast<std::uint32_t>(zeroRatioFallback);
        }

        OcmbResult wr = mb.transact(0u, setCmd, eax, true, true);
        if (wr.error != 0) return wr.error;
        for (unsigned attempt = 0u; attempt < 64u; ++attempt) {
            if ((wr.statusByte != 0x04u && wr.statusByte != 0x12u) || vid <= 0) {
                break;
            }
            vid -= 10;
            if (vid < 0) vid = 0;
            eax = (eax & 0xfff000ffu) | ((static_cast<std::uint32_t>(vid) & 0xfffu) << 8);
            wr = mb.transact(0u, setCmd, eax, true, true);
            if (wr.error != 0) return wr.error;
        }
        if (wr.statusByte == 0x04u || wr.statusByte == 0x12u) return -EIO;
        return 0;
    };

    if (domainIndex <= 1u) {
        // Exact ELF intel_ctl6::on_pushButton_clicked (0x622190, Delta-46 #42):
        // Per-core loop with R8 P-core/E-core filter (`0x622324` skips coreTypes[i]==1 for E-cores;
        // `0x622689` skips coreTypes[i]==0 for P-cores), routing Offset via
        // set_percore_nvl_global_offset (0x80000033) and Manual/Adaptive via per-core 0x80000010/11.
        const bool isPcoreMode = (domainIndex == 0u);
        unsigned appliedCount = 0u;
        for (unsigned i = 0u; i < topo_.physicalCores; ++i) {
            const std::uint8_t coreType = (i < topo_.coreTypes.size()) ? topo_.coreTypes[i] : 1u;
            if (isPcoreMode) {
                if (coreType == 0u) continue; // 0x622689: skip E-cores in P-core mode
            } else {
                if (coreType == 1u) continue; // 0x622324: skip P-cores in E-core mode
            }

            if (vmode == IntelVoltageMode::Offset) {
                rc = setPercoreNvlGlobalOffset(*deps.bus, topo_, i, offsetMvInt, maxOcmbPolls_);
                if (rc != 0) { st.error = rc; return st; }
            } else {
                const std::uint32_t physId = physIdForCore(topo_, i);
                const std::uint32_t tileShift = (physId & 0x1fffu) << 13;
                const std::uint8_t fbRatio =
                    (i < topo_.fusedRatios.size() && topo_.fusedRatios[i] > 0)
                        ? static_cast<std::uint8_t>(
                              topo_.fusedRatios[i] < 255 ? (topo_.fusedRatios[i] + 1) : 255)
                        : 0u;
                rc = applyOcmbVoltageRmw(0x80000010u | tileShift,
                                         0x80000011u | tileShift,
                                         fbRatio, true, true);
                if (rc != 0) { st.error = rc; return st; }
            }
            ++appliedCount;
        }
        st.opsLog.push_back(std::string(isPcoreMode ? "apply_voltage_pcore_count="
                                                    : "apply_voltage_ecore_count=") +
                            std::to_string(appliedCount));
    } else if (domainIndex == 3u) {
        // Ring [CU0/CU1] (hwDomain = 2): per-CCD tile-routed offset (0x80000233) or 0x80000210/11 RMW
        // with UFS MSR 0x620 zero-ratio fallback + UFS max restore per ELF 0x622190.
        const unsigned ccdLoops = (topo_.ccdCount > 1u) ? 2u : 1u;
        for (unsigned ccd = 0u; ccd < ccdLoops; ++ccd) {
            if (vmode == IntelVoltageMode::Offset) {
                rc = setPercoreNvlGlobalOffsetDomain(*deps.bus, topo_, offsetMvInt, 2u, ccd, maxOcmbPolls_);
                if (rc != 0) { st.error = rc; return st; }
            } else {
                const unsigned repCore = representativeCpuForCcd(topo_, ccd);
                std::uint64_t msr620 = 0u;
                const bool haveUfs = (deps.bus->msrRead(repCore, 0x620u, msr620) == 0);
                const unsigned ufsMax = static_cast<unsigned>(msr620 & 0xffu);
                const unsigned ufsMin = static_cast<unsigned>((msr620 >> 8) & 0xffu);
                const std::uint8_t ringFallback = static_cast<std::uint8_t>(
                    (ufsMax > 23u) ? ufsMax : ((ufsMin > 23u) ? ufsMin : 23u));
                const std::uint32_t physId = physIdForCore(topo_, repCore);
                const std::uint32_t tileShift = (physId & 0x1fffu) << 13;
                rc = applyOcmbVoltageRmw(0x80000210u | tileShift,
                                         0x80000211u | tileShift,
                                         ringFallback, true, true);
                if (rc != 0) { st.error = rc; return st; }
                if (haveUfs && ufsMax > 0u) {
                    rc = nvlSetUfsMinMaxRatio(*deps.bus, topo_, ccd, ufsMin, ufsMax);
                    if (rc != 0) { st.error = rc; return st; }
                }
            }
        }
    } else {
        // Other global domains (GT=1, GT Media=3, SA=4, IA ATOM=5, MemSS=6, Compute SAF=7, NPU=8):
        // ELF 0x622190 ALWAYS masks with 0xffe000ffu (no forced bit 20).
        if (vmode == IntelVoltageMode::Offset) {
            rc = setPercoreNvlGlobalOffsetDomain(*deps.bus, topo_, offsetMvInt, hwDomain, 0u, maxOcmbPolls_);
            if (rc != 0) { st.error = rc; return st; }
        } else {
            const std::uint32_t domShift = (hwDomain & 0xfu) << 8;
            rc = applyOcmbVoltageRmw(0x80000010u | domShift,
                                     0x80000011u | domShift,
                                     0u, false, false);
            if (rc != 0) { st.error = rc; return st; }
        }
    }

    st.opsLog.push_back("apply_voltage_domain=" + std::to_string(hwDomain));
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

S04aStatus IntelCtl6Controller::onApplyFabric(const IntelCtl6Deps &deps,
                                              unsigned ccd0Min, unsigned ccd0Max,
                                              unsigned ccd1Min, unsigned ccd1Max,
                                              double fabricFreqMhz,
                                              R84S04aMode mode,
                                              bool applyVoltageRule) {
    (void)mode;
    S04aStatus st;
    if (!deps.bus) { st.error = -EINVAL; return st; }
    if (!std::isfinite(fabricFreqMhz) || fabricFreqMhz < 0.0 || ccd0Min > ccd0Max ||
        (topo_.ccdCount > 1u && ccd1Min > ccd1Max)) {
        st.error = -EINVAL;
        return st;
    }
    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    // Exact ELF intel_ctl6::apply_fabric_clicked (0x61e4a0):
    // Per-CCD tile-routed OCMB 0x80000210/0x80000211 (CCD0 and CCD1 when ccdCount > 1),
    // ratio floor >= ringFused + 1 (23), exact truncation (mv * 1024.0) / 1000.0 clamped
    // [0x2cc, 0x499], mask & 0x1000ffu (clears offset bits [31:21]), and bounded 0x04/0x12 -10 retry.
    const unsigned ringFusedPlus1 = 23u;
    const unsigned freqRatio = static_cast<unsigned>(
        clampDouble(std::floor(fabricFreqMhz / 100.0 + 0.5), 0.0, 255.0));
    const unsigned targetRatio = (freqRatio < ringFusedPlus1) ? ringFusedPlus1 : freqRatio;
    const double curveMv = fabricFreqMhz * 0.433523281072739 - 327.2098889;
    const double clampedMv = clampDouble(curveMv, 700.0, 1150.0);

    std::uint32_t baseVid = 0u;
    if (curveMv < 700.0) {
        baseVid = 0x2ccu;
    } else if (curveMv > 1150.0) {
        baseVid = 0x499u;
    } else {
        baseVid = static_cast<std::uint32_t>((curveMv * 1024.0) / 1000.0);
    }

    R8OcmbMailbox mb(*deps.bus, maxOcmbPolls_);
    const unsigned ccdLoops = (topo_.ccdCount > 1u) ? 2u : 1u;
    for (unsigned ccd = 0u; ccd < ccdLoops; ++ccd) {
        const unsigned repCore = representativeCpuForCcd(topo_, ccd);
        const std::uint32_t physId = physIdForCore(topo_, repCore);
        const OcmbResult rd = mb.transactNvlCore(0u, physId, 0x80000210u, 0u, true, true);
        if (rd.error != 0) { st.error = rd.error; return st; }

        int vid = static_cast<int>(baseVid);
        std::uint32_t next = rd.data;
        if (applyVoltageRule) {
            // ELF 0x61e4a0: clears offset bits [31:21] and preserves bit 20 & [7:0] via & 0x1000ffu
            next = (next & 0x001000ffu) | ((static_cast<std::uint32_t>(vid) & 0xfffu) << 8);
        }
        const unsigned ccdMax = (ccd == 0u) ? ccd0Max : ccd1Max;
        const unsigned effRatio = (ccdMax >= ringFusedPlus1) ? ccdMax : targetRatio;
        next = (next & 0xffffff00u) | (effRatio & 0xffu);

        OcmbResult wr = mb.transactNvlCore(0u, physId, 0x80000211u, next, true, true);
        if (wr.error != 0) { st.error = wr.error; return st; }
        for (unsigned attempt = 0u; attempt < 64u; ++attempt) {
            if ((wr.statusByte != 0x04u && wr.statusByte != 0x12u) || vid <= 0) {
                break;
            }
            vid -= 10;
            if (vid < 0) vid = 0;
            next = (next & 0xfff000ffu) | ((static_cast<std::uint32_t>(vid) & 0xfffu) << 8);
            wr = mb.transactNvlCore(0u, physId, 0x80000211u, next, true, true);
            if (wr.error != 0) { st.error = wr.error; return st; }
        }
        if (wr.statusByte == 0x04u || wr.statusByte == 0x12u) {
            st.error = -EIO;
            return st;
        }
    }

    // Raw ELF NVL_MEM_CFG::set_ufs_min_max_ratio (0x24d580): per-CCD MSR 0x620 RMW
    int rc = nvlSetUfsMinMaxRatio(*deps.bus, topo_, 0u, ccd0Min, ccd0Max);
    if (rc != 0) { st.error = rc; return st; }

    if (topo_.ccdCount > 1u) {
        rc = nvlSetUfsMinMaxRatio(*deps.bus, topo_, 1u, ccd1Min, ccd1Max);
        if (rc != 0) { st.error = rc; return st; }
    }

    st.opsLog.push_back("apply_fabric_mv=" + boardQtNumber(clampedMv));
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

S04aStatus IntelCtl6Controller::onApplyNpu(const IntelCtl6Deps &deps,
                                           const std::string &ratioText,
                                           R84S04aMode mode) {
    S04aStatus st;
    if (!deps.bus) { st.error = -EINVAL; return st; }
    if (trimAscii(ratioText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }

    int ratio = 0;
    if (mode == R84S04aMode::SafeHardwareWrite) {
        if (!parseStrictInt(ratioText, ratio) || ratio < 0 || ratio > 255) {
            st.error = -EINVAL;
            return st;
        }
    } else {
        ratio = static_cast<int>(boardQtEditNumber(ratioText, false));
    }

    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    // Step 1: disable PCI 0x8086:0xd71d
    if (deps.pciSysfs) {
        bool q06Hit = false;
        const bool matched = matchPciSysfsIds("0x8086", "0xd71d", 0x8086u, 0xd71du, mode, &q06Hit);
        if (q06Hit) st.addQuirk("Q06");
        if (matched) {
            const int rc = deps.pciSysfs->setDeviceEnabled(0x8086u, 0xd71du, false);
            if (rc != 0) { st.error = rc; return st; }
            st.opsLog.push_back("pci_disable=0x8086:0xd71d");
        } else {
            st.opsLog.push_back("pci_disable=skipped_q06_mismatch");
        }
    }

    // Step 2: OCMB 0x80000810 GET (bounded poll in Safe, Q11) -> patch byte0 -> 0x80000811 SET
    R8OcmbMailbox mb(*deps.bus, maxOcmbPolls_);
    const OcmbResult rd = mb.transact(0u, 0x80000810u, 0u, true, false);
    if (rd.error != 0) {
        // Re-enable PCI device before returning error in Safe mode
        if (deps.pciSysfs && mode == R84S04aMode::SafeHardwareWrite) {
            (void)deps.pciSysfs->setDeviceEnabled(0x8086u, 0xd71du, true);
        }
        st.error = rd.error;
        return st;
    }

    // ELF 0x62a700: when upper bits [31:8] are 0, inject 0x26600 zero-VID floor template
    const std::uint32_t upper = rd.data & 0xffffff00u;
    std::uint32_t patched = upper | static_cast<std::uint32_t>(ratio & 0xff);
    if (upper == 0u) {
        patched |= 0x00026600u;
    }
    const bool pollAfterWrite = (mode == R84S04aMode::SafeHardwareWrite);
    const OcmbResult wr = mb.transact(0u, 0x80000811u, patched, pollAfterWrite, false);
    if (!pollAfterWrite) {
        st.addQuirk("Q06");
        st.opsLog.push_back("ocmb_0x80000811=no_poll_replay");
    } else {
        st.opsLog.push_back("ocmb_0x80000811=polled");
    }

    // Step 3: re-enable PCI 0x8086:0xd71d
    if (deps.pciSysfs) {
        bool q06Hit = false;
        const bool matched = matchPciSysfsIds("0x8086", "0xd71d", 0x8086u, 0xd71du, mode, &q06Hit);
        if (q06Hit) st.addQuirk("Q06");
        if (matched) {
            const int rc = deps.pciSysfs->setDeviceEnabled(0x8086u, 0xd71du, true);
            if (rc != 0 && wr.error == 0) { st.error = rc; return st; }
            st.opsLog.push_back("pci_enable=0x8086:0xd71d");
        } else {
            st.opsLog.push_back("pci_enable=skipped_q06_mismatch");
        }
    }

    if (wr.error != 0) {
        st.error = wr.error;
        return st;
    }
    if (pollAfterWrite && wr.statusByte != 0u) {
        st.error = -EIO;
        return st;
    }

    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

S04aStatus IntelCtl6Controller::onSaveProfile(const IntelCtl6Deps &deps,
                                              const std::string &path,
                                              const IntelCtl6BinaryProfile &profile) {
    S04aStatus st;
    if (!deps.profileStore || path.empty()) {
        st.error = -EINVAL;
        return st;
    }
    const std::vector<std::uint8_t> bytes = serializeIntelCtl6Profile(profile);
    const int rc = deps.profileStore->writeBytes(path, bytes);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    st.opsLog.push_back("save_profile_bytes=" + std::to_string(bytes.size()));
    return st;
}

S04aStatus IntelCtl6Controller::onLoadProfile(const IntelCtl6Deps &deps,
                                              const std::string &path,
                                              IntelCtl6BinaryProfile &loadedOut,
                                              R84S04aMode mode) {
    S04aStatus st;
    loadedOut = IntelCtl6BinaryProfile{};
    if (!deps.bus || !deps.profileStore || path.empty()) {
        st.error = -EINVAL;
        return st;
    }

    std::vector<std::uint8_t> raw;
    int rc = deps.profileStore->readBytes(path, raw);
    if (rc != 0) {
        st.error = rc;
        return st;
    }

    const ProfileDecodeResult dec = deserializeIntelCtl6Profile(raw, loadedOut, mode);
    if (dec.error != 0) {
        st.error = dec.error;
        st.dialogShown = true;
        st.dialogTitle = dec.dialogTitle;
        st.dialogBody = dec.dialogBody;
        if (dec.oversizedRejected || dec.wouldOverflowStack) {
            st.addQuirk("Q18");
        }
        return st; // ZERO hardware writes on invalid/oversized profile!
    }

    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    rc = perCoreOverrideEnable(*deps.bus, maxOcmbPolls_);
    if (rc != 0) { st.error = rc; return st; }

    // ELF 0x62d720: pre-drop TRLs to 0x23 before per-core ratio/voltage restore
    rc = writeUniformTrlMsr(*deps.bus, 0u, 0x1adu, 0x23u);
    if (rc != 0) { st.error = rc; return st; }
    rc = writeUniformTrlMsr(*deps.bus, 0u, 0x650u, 0x23u);
    if (rc != 0) { st.error = rc; return st; }

    // R8 #8: per-core wrratio(i, buf[0x26+i]) + OCMB 0x80000011/211/27 + per-core VF offsets
    R8OcmbMailbox mb(*deps.bus, maxOcmbPolls_);
    const unsigned nCores = topo_.physicalCores > kMaxProfileCores ? static_cast<unsigned>(kMaxProfileCores)
                                                                    : topo_.physicalCores;
    for (unsigned i = 0u; i < nCores; ++i) {
        if (loadedOut.perCoreRatios[i] > 0u) {
            rc = wrRatio(*deps.bus, topo_, i, loadedOut.perCoreRatios[i], true, maxOcmbPolls_);
            if (rc != 0) { st.error = rc; return st; }
        }
        const std::uint32_t physId = physIdForCore(topo_, i);
        if (loadedOut.perCoreOcmb0010[i] != 0u) {
            const OcmbResult r = mb.transactNvlCore(0u, physId, 0x80000011u,
                                                    loadedOut.perCoreOcmb0010[i], true, false);
            if (r.error != 0) { st.error = r.error; return st; }
        }
        if (loadedOut.perCoreOcmb0210[i] != 0u) {
            const OcmbResult r = mb.transactNvlCore(0u, physId, 0x80000211u,
                                                    loadedOut.perCoreOcmb0210[i], true, false);
            if (r.error != 0) { st.error = r.error; return st; }
        }
        if (loadedOut.perCoreOcmb0026[i] != 0u) {
            const OcmbResult r = mb.transactNvlCore(0u, physId, 0x80000027u,
                                                    loadedOut.perCoreOcmb0026[i], true, false);
            if (r.error != 0) { st.error = r.error; return st; }
        }
        const unsigned vfCnt = loadedOut.perCoreVfCounts[i] > kMaxVfPointsPerCore
                                   ? static_cast<unsigned>(kMaxVfPointsPerCore)
                                   : static_cast<unsigned>(loadedOut.perCoreVfCounts[i]);
        for (unsigned pt = 0u; pt < vfCnt; ++pt) {
            const int offMv = static_cast<int>(loadedOut.perCoreVfOffsets[i][pt]);
            const int code = static_cast<int>(static_cast<double>(offMv) * 1.024);
            const std::uint32_t offBits = static_cast<std::uint32_t>(code & 0x7ff) << 21;
            const std::uint32_t vfCmd = 0x80000011u | ((pt + 1u) << 16);
            const OcmbResult r = mb.transactNvlCore(0u, physId, vfCmd, offBits, true, false);
            if (r.error != 0) { st.error = r.error; return st; }
        }
    }

    // CCD0/CCD1 P & E TRLs via NVL_MEM_CFG::Set_OcTurboRatioLimits (saved counts w/ fallback) + MSR 0x1ad/0x650
    auto resolveCounts = [](const std::array<std::uint8_t, 8> &saved) {
        bool anyNonZero = false;
        for (std::uint8_t b : saved) {
            if (b != 0u) { anyNonZero = true; break; }
        }
        if (anyNonZero) return saved;
        return std::array<std::uint8_t, 8>{{1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u}};
    };
    const auto p0Cnt = resolveCounts(loadedOut.ccd0PCounts);
    const auto p1Cnt = resolveCounts(loadedOut.ccd1PCounts);
    const auto e0Cnt = resolveCounts(loadedOut.ccd0ECounts);
    const auto e1Cnt = resolveCounts(loadedOut.ccd1ECounts);
    rc = nvlSetOcTurboRatioLimits(*deps.bus, false, 0u, loadedOut.ccd0PTrl, p0Cnt, maxOcmbPolls_);
    if (rc != 0) { st.error = rc; return st; }
    rc = nvlSetOcTurboRatioLimits(*deps.bus, true, 0u, loadedOut.ccd0ETrl, e0Cnt, maxOcmbPolls_);
    if (rc != 0) { st.error = rc; return st; }
    rc = writePacked8BytesMsr(*deps.bus, 0u, 0x1adu, loadedOut.ccd0PTrl);
    if (rc != 0) { st.error = rc; return st; }
    rc = writePacked8BytesMsr(*deps.bus, 0u, 0x650u, loadedOut.ccd0ETrl);
    if (rc != 0) { st.error = rc; return st; }
    if (topo_.ccdCount > 1u) {
        rc = nvlSetOcTurboRatioLimits(*deps.bus, false, 1u, loadedOut.ccd1PTrl, p1Cnt, maxOcmbPolls_);
        if (rc != 0) { st.error = rc; return st; }
        rc = nvlSetOcTurboRatioLimits(*deps.bus, true, 1u, loadedOut.ccd1ETrl, e1Cnt, maxOcmbPolls_);
        if (rc != 0) { st.error = rc; return st; }
    }
    if (loadedOut.ufsCcd0Max > 0u) {
        rc = nvlSetUfsMinMaxRatio(*deps.bus, topo_, 0u, loadedOut.ufsCcd0Min, loadedOut.ufsCcd0Max);
        if (rc != 0) { st.error = rc; return st; }
    }
    if (topo_.ccdCount > 1u && loadedOut.ufsCcd1Max > 0u) {
        rc = nvlSetUfsMinMaxRatio(*deps.bus, topo_, 1u, loadedOut.ufsCcd1Min, loadedOut.ufsCcd1Max);
        if (rc != 0) { st.error = rc; return st; }
    }

    // Non-destructive global domain writes (0x80000111 GT, 0x80000611 MemSS, 0x80000711 SAF, 0x80000811 NPU):
    // When full 32-bit OCMB word has bits [31:8], write verbatim; when only low byte [7:0] is populated,
    // RMW the live register so VID/offset bits [31:8] are NEVER wiped to 0!
    const auto restoreGlobalOcmb = [&](std::uint32_t getCmd, std::uint32_t setCmd, std::uint32_t savedWord) -> int {
        if (savedWord == 0u) return 0;
        std::uint32_t payload = savedWord;
        if ((savedWord & 0xffffff00u) == 0u) {
            const OcmbResult rd = mb.transact(0u, getCmd, 0u, true, false);
            if (rd.error != 0) return rd.error;
            payload = (rd.data & 0xffffff00u) | (savedWord & 0xffu);
        }
        const OcmbResult wr = mb.transact(0u, setCmd, payload, true, false);
        return wr.error;
    };
    rc = restoreGlobalOcmb(0x80000110u, 0x80000111u, loadedOut.gtOcmb110);
    if (rc != 0) { st.error = rc; return st; }
    rc = restoreGlobalOcmb(0x80000610u, 0x80000611u, loadedOut.memssOcmb610);
    if (rc != 0) { st.error = rc; return st; }
    rc = restoreGlobalOcmb(0x80000710u, 0x80000711u, loadedOut.safOcmb710);
    if (rc != 0) { st.error = rc; return st; }
    rc = restoreGlobalOcmb(0x80000810u, 0x80000811u, loadedOut.npuOcmb810);
    if (rc != 0) { st.error = rc; return st; }

    if (loadedOut.nguRatio > 0u) {
        const SetNguResult nguRes = setNguRatio(*deps.bus, true, nvlCpu_.mchbarBase(),
                                                static_cast<int>(loadedOut.nguRatio), mode, maxOcmbPolls_);
        if (nguRes.error != 0) { st.error = nguRes.error; return st; }
    }

    // 5 OCMB flag registers in exact ELF 0x62d720 order: 0x15, 0x17, 0x19, 0x1b, 0x21
    const std::array<std::pair<std::uint32_t, std::uint32_t>, 5> kFlagWrites{{
        {0x80000015u, loadedOut.ocmb0014},
        {0x80000017u, loadedOut.ocmb0016},
        {0x80000019u, loadedOut.ocmb0018},
        {0x8000001bu, loadedOut.ocmb001a},
        {0x80000021u, loadedOut.ocmb0020}
    }};
    for (const auto &fw : kFlagWrites) {
        if (fw.second == 0u) continue;
        const OcmbResult r = mb.transact(0u, fw.first, fw.second, true, false);
        if (r.error != 0) { st.error = r.error; return st; }
    }

    // Ring VF offsets (Wr_VFPoint_offset_nvl domain 2)
    const unsigned ringVfCnt = loadedOut.ringVfCount > kMaxVfPointsPerCore
                                   ? static_cast<unsigned>(kMaxVfPointsPerCore)
                                   : static_cast<unsigned>(loadedOut.ringVfCount);
    for (unsigned pt = 0u; pt < ringVfCnt; ++pt) {
        const int offMv = static_cast<int>(loadedOut.ringVfOffsets[pt]);
        const int code = static_cast<int>(static_cast<double>(offMv) * 1.024);
        const std::uint32_t offBits = static_cast<std::uint32_t>(code & 0x7ff) << 21;
        const OcmbResult r = mb.transact(0u, 0x80000211u | ((pt + 1u) << 16), offBits, true, false);
        if (r.error != 0) { st.error = r.error; return st; }
    }

    // R8 #8: full OCTVB_NVL apply (set_trl -> set_percore -> Wr199)
    OctvbNvlData octvb;
    octvb.pCoreTrl.assign(loadedOut.octvbPTrl.begin(), loadedOut.octvbPTrl.end());
    octvb.eCoreTrl.assign(loadedOut.octvbETrl.begin(), loadedOut.octvbETrl.end());
    const std::size_t octCores = nCores < 64u ? nCores : 64u;
    octvb.perCore.assign(loadedOut.octvbPerCore.begin(),
                         loadedOut.octvbPerCore.begin() + static_cast<std::ptrdiff_t>(octCores));

    OctvbNvl octvbMgr;
    rc = octvbMgr.setTrl(*deps.bus, octvb, maxOcmbPolls_);
    if (rc != 0) { st.error = rc; return st; }
    rc = octvbMgr.setPercore(*deps.bus, topo_, octvb, maxOcmbPolls_);
    if (rc != 0) { st.error = rc; return st; }

    const std::uint8_t topRatio = loadedOut.perCoreRatios[0] > 0u ? loadedOut.perCoreRatios[0] : 50u;
    rc = wr199AllCores(*deps.bus, topo_.logicalCores, topRatio);
    if (rc != 0) { st.error = rc; return st; }

    // Apply BCLK: external clkgen_9595 when hasExtClkgen_ (Q03 guard), or internal Wr_ARL_Bclk (OCMB 0x22/0x23)
    if (loadedOut.cpuBclkMhz > 0.0f) {
        if (hasExtClkgen_ && deps.clkgen) {
            rc = deps.clkgen->applyCpuMhz(static_cast<double>(loadedOut.cpuBclkMhz));
            if (rc != 0) { st.error = rc; return st; }
        } else if (!hasExtClkgen_) {
            const std::uint32_t khz = static_cast<std::uint32_t>(
                clampDouble(std::floor(static_cast<double>(loadedOut.cpuBclkMhz) * 1000.0 + 0.5),
                            0.0, 2097151.0));
            const OcmbResult rB = mb.transact(0u, 0x80000022u, 0u, true, false);
            if (rB.error != 0) { st.error = rB.error; return st; }
            const std::uint32_t nextB = (rB.data & ~0x001fffffu) | (khz & 0x001fffffu);
            const OcmbResult wB = mb.transact(0u, 0x80000023u, nextB, true, false);
            if (wB.error != 0) { st.error = wB.error; return st; }
        }
    }
    if (hasExtClkgen_ && deps.clkgen && loadedOut.pcieBclkMhz > 0.0f) {
        rc = deps.clkgen->applyPcieMhz(static_cast<double>(loadedOut.pcieBclkMhz));
        if (rc != 0) { st.error = rc; return st; }
    }

    st.opsLog.push_back("load_profile_nvl=applied_octvb_wrratio");
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

S04aStatus IntelCtl6Controller::onApplyBclk(const IntelCtl6Deps &deps,
                                            const std::string &cpuBclkText,
                                            const std::string &pcieBclkText,
                                            R84S04aMode mode) {
    S04aStatus st;
    if (!deps.bus) { st.error = -EINVAL; return st; }

    double cpuMhz = 0.0;
    double pcieMhz = 0.0;
    const bool hasCpu = !trimAscii(cpuBclkText).empty();
    const bool hasPcie = !trimAscii(pcieBclkText).empty();
    if (hasCpu) {
        if (mode == R84S04aMode::SafeHardwareWrite) {
            if (!parseStrictDouble(cpuBclkText, cpuMhz) || cpuMhz < 0.0 || cpuMhz > 1000.0) {
                st.error = -EINVAL;
                return st;
            }
        } else {
            const double rawCpu = boardQtToDouble(cpuBclkText);
            cpuMhz = std::isfinite(rawCpu) ? clampDouble(rawCpu, 0.0, 1000.0) : 0.0;
        }
    }
    if (hasPcie) {
        if (mode == R84S04aMode::SafeHardwareWrite) {
            if (!parseStrictDouble(pcieBclkText, pcieMhz) || pcieMhz < 0.0 || pcieMhz > 1000.0) {
                st.error = -EINVAL;
                return st;
            }
        } else {
            const double rawPcie = boardQtToDouble(pcieBclkText);
            pcieMhz = std::isfinite(rawPcie) ? clampDouble(rawPcie, 0.0, 1000.0) : 0.0;
        }
    }

    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    if (hasExtClkgen_ && deps.clkgen != nullptr) {
        if (cpuMhz > 0.0) {
            int rc = deps.clkgen->applyCpuMhz(cpuMhz);
            if (rc != 0) { st.error = rc; return st; }
            st.opsLog.push_back("clkgen_apply_cpu=" + boardQtNumber(cpuMhz));
        }
        int rc = deps.bus->clock().delayUs(10000u);
        if (rc != 0) { st.error = rc; return st; }
        if (pcieMhz > 0.0) {
            rc = deps.clkgen->applyPcieMhz(pcieMhz);
            if (rc != 0) { st.error = rc; return st; }
            st.opsLog.push_back("clkgen_apply_pcie=" + boardQtNumber(pcieMhz));
        }
        st.dialogShown = true;
        st.dialogTitle = "Write";
        st.dialogBody = "Applied!";
        return st;
    }

    // Internal BCLK path (hasExtClkgen == false OR clkgen == nullptr)
    // Q03 CRITICAL GUARD: reject non-zero PCIe BCLK BEFORE touching hardware or dereferencing nullptr!
    if (pcieMhz != 0.0) {
        st.addQuirk("Q03");
        if (mode == R84S04aMode::SafeHardwareWrite) {
            st.error = -ENODEV;
            st.dialogShown = true;
            st.dialogTitle = "Error";
            st.dialogBody = "External clockgen not present for PCIe BCLK!";
            st.opsLog.push_back("q03_guarded_null_clkgen_pcie");
            return st;
        }
        // FaithfulElfReplay records the exact fault cleanly without dereferencing nullptr
        st.error = -EFAULT;
        st.opsLog.push_back("q03_null_clkgen_pcie_deref_witnessed");
        return st;
    }

    if (cpuMhz > 0.0) {
        // Internal Wr_ARL_Bclk via OCMB 0x80000005 / 0x80000006 (freq in kHz)
        const std::uint32_t khz = static_cast<std::uint32_t>(std::floor(cpuMhz * 1000.0 + 0.5));
        R8OcmbMailbox mb(*deps.bus, maxOcmbPolls_);
        const OcmbResult r = mb.transact(0u, 0x80000006u, khz, true, false);
        if (r.error != 0) { st.error = r.error; return st; }
        st.opsLog.push_back("internal_bclk_khz=" + std::to_string(khz));
    }

    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    return st;
}

S04aStatus IntelCtl6Controller::onApplyRing(const IntelCtl6Deps &deps,
                                            const std::string &ringRatioText,
                                            R84S04aMode mode) {
    S04aStatus st;
    if (!deps.bus) { st.error = -EINVAL; return st; }
    if (trimAscii(ringRatioText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }

    int ratio = 0;
    if (mode == R84S04aMode::SafeHardwareWrite) {
        if (!parseStrictInt(ringRatioText, ratio) || ratio < 0 || ratio > 255) {
            st.error = -EINVAL;
            return st;
        }
    } else {
        ratio = static_cast<int>(boardQtEditNumber(ringRatioText, false));
    }

    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    // Exact ELF intel_ctl6::on_pushButton_6_clicked (0x6251c0):
    // Per-CCD tile-routed OCMB 0x80000210/11 RMW pairs (with 0x28a00 VID fallback when bits[19:8]==0)
    // interleaved with NVL_MEM_CFG::set_ufs_min_max_ratio (MSR 0x620 on representative CCD CPU).
    // Q07: original ELF passes uninitialized stack dword into CCD0 GET 0x80000210 & writes CCD1 unconditionally.
    const std::uint32_t getEax0 = (mode == R84S04aMode::SafeHardwareWrite) ? 0u : 0xdeadbeefu;
    if (mode == R84S04aMode::FaithfulElfReplay) {
        st.addQuirk("Q07");
    }

    const unsigned ratioU = static_cast<unsigned>(ratio & 0xff);
    R8OcmbMailbox mb(*deps.bus, maxOcmbPolls_);

    // CCD 0: tile-routed 0x80000210/11 + set_ufs_min_max_ratio(ccd=0)
    const unsigned cpu0 = representativeCpuForCcd(topo_, 0u);
    const std::uint32_t physId0 = physIdForCore(topo_, cpu0);
    const OcmbResult rd0 = mb.transactNvlCore(0u, physId0, 0x80000210u, getEax0, true, false);
    if (rd0.error != 0) { st.error = rd0.error; return st; }

    std::uint32_t next0 = rd0.data;
    if ((next0 & 0x000fff00u) == 0u) {
        next0 = (next0 & 0xfff000ffu) | 0x00028a00u;
    }
    next0 = (next0 & ~0xffu) | static_cast<std::uint32_t>(ratioU);
    const OcmbResult wr0 = mb.transactNvlCore(0u, physId0, 0x80000211u, next0, true, false);
    if (wr0.error != 0) { st.error = wr0.error; return st; }

    int rc = nvlSetUfsMinMaxRatio(*deps.bus, topo_, 0u, ratioU, ratioU);
    if (rc != 0) { st.error = rc; return st; }
    st.opsLog.push_back("ufs_ccd0=" + std::to_string(ratio));

    // CCD 1: tile-routed 0x80000210/11 + set_ufs_min_max_ratio(ccd=1)
    if (topo_.ccdCount > 1u || mode == R84S04aMode::FaithfulElfReplay) {
        if (topo_.ccdCount <= 1u) st.addQuirk("Q07");
        const unsigned cpu1 = representativeCpuForCcd(topo_, 1u);
        const std::uint32_t physId1 = physIdForCore(topo_, cpu1);
        const std::uint32_t getEax1 = (mode == R84S04aMode::SafeHardwareWrite) ? 0u : next0;
        const OcmbResult rd1 = mb.transactNvlCore(0u, physId1, 0x80000210u, getEax1, true, false);
        if (rd1.error != 0) { st.error = rd1.error; return st; }

        std::uint32_t next1 = rd1.data;
        if ((next1 & 0x000fff00u) == 0u) {
            next1 = (next1 & 0xfff000ffu) | 0x00028a00u;
        }
        next1 = (next1 & ~0xffu) | static_cast<std::uint32_t>(ratioU);
        const OcmbResult wr1 = mb.transactNvlCore(0u, physId1, 0x80000211u, next1, true, false);
        if (wr1.error != 0) { st.error = wr1.error; return st; }

        rc = nvlSetUfsMinMaxRatio(*deps.bus, topo_, 1u, ratioU, ratioU);
        if (rc != 0) { st.error = rc; return st; }
        st.opsLog.push_back("ufs_ccd1=" + std::to_string(ratio));
    }

    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    return st;
}

IntelCtl6WaterPresetResult IntelCtl6Controller::onWaterPreset(const IntelCtl6Deps &deps,
                                                              R84S04aMode mode) {
    IntelCtl6WaterPresetResult res;
    if (!deps.bus || !deps.env) {
        res.error = -EINVAL;
        res.status.error = -EINVAL;
        return res;
    }
    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) {
        res.error = cpuRc;
        res.status.error = cpuRc;
        return res;
    }

    const std::string brand = deps.env->cpuBrandString();
    int baseSp = 0;
    if (brand.find("698") != std::string::npos) {
        baseSp = 128; // 0x80
    } else if (brand.find("696") != std::string::npos ||
               brand.find("674") != std::string::npos ||
               brand.find("676") != std::string::npos ||
               brand.find("678") != std::string::npos) {
        baseSp = 116; // 0x74 (verified at 0x61d274 & 0x61e37d..0x61e3df)
    } else if (mode == R84S04aMode::SafeHardwareWrite) {
        res.error = -ENOTSUP;
        res.status.error = -ENOTSUP;
        return res;
    } else {
        baseSp = 116;
    }

    res.baseSp = baseSp;
    res.deltaSpMhz = static_cast<double>(topo_.overallSp - baseSp) * 10.0;
    const double cores = static_cast<double>(topo_.physicalCores);

    res.target2CoreMhz = (std::min)(5400.0, 5300.0 + res.deltaSpMhz);
    res.target4CoreMhz = (std::min)(5300.0, 5200.0 + res.deltaSpMhz);
    res.targetAllCoreMhz = (std::min)(5000.0, 5444.498429 - 14.58701735 * cores + res.deltaSpMhz);

    const double refFusedMhz = topo_.fusedRatios.empty() ? 3500.0 : static_cast<double>(topo_.fusedRatios[0]) * 100.0;
    res.voltage2CoreMv = clampDouble(0.482749456 * (res.target2CoreMhz - refFusedMhz) - 121.6181811, 1150.0, 1250.0);
    res.voltage4CoreMv = clampDouble(0.450536278 * (res.target4CoreMhz - refFusedMhz) - 160.9143063, 1150.0, 1250.0);
    res.voltageAllCoreMv = clampDouble(0.243361436 * (res.targetAllCoreMhz - refFusedMhz) - 0.265486417 * cores - 91.7264035, 700.0, 1150.0);

    int rc = perCoreOverrideEnable(*deps.bus, maxOcmbPolls_);
    if (rc != 0) { res.error = rc; res.status.error = rc; return res; }

    // Initial safe base Wr1AD(35 x 8)
    rc = writeUniformTrlMsr(*deps.bus, 0u, 0x1adu, 35u);
    if (rc != 0) { res.error = rc; res.status.error = rc; return res; }

    const std::uint8_t allCoreRatio = static_cast<std::uint8_t>(
        clampDouble(std::floor(res.targetAllCoreMhz / 100.0 + 0.5), 1.0, 120.0));
    for (unsigned i = 0u; i < topo_.physicalCores; ++i) {
        rc = wrRatio(*deps.bus, topo_, i, allCoreRatio, true, maxOcmbPolls_);
        if (rc != 0) { res.error = rc; res.status.error = rc; return res; }
    }

    rc = writeUniformTrlMsr(*deps.bus, 0u, 0x1adu, allCoreRatio);
    if (rc != 0) { res.error = rc; res.status.error = rc; return res; }
    rc = wr199AllCores(*deps.bus, topo_.logicalCores, allCoreRatio);
    if (rc != 0) { res.error = rc; res.status.error = rc; return res; }

    // MSR 0x610 PL1/PL2 = 600W (0x258)
    std::uint64_t msr610 = 0u;
    rc = deps.bus->msrRead(0u, 0x610u, msr610);
    if (rc != 0) { res.error = rc; res.status.error = rc; return res; }
    msr610 = insertBits64(msr610, 0u, 14u, 0x258u);
    msr610 = insertBits64(msr610, 32u, 46u, 0x258u);
    rc = deps.bus->msrWrite(0u, 0x610u, msr610);
    if (rc != 0) { res.error = rc; res.status.error = rc; return res; }

    res.pl1Pl2Watts = 600u;
    res.status.dialogShown = true;
    res.status.dialogTitle = "Write";
    res.status.dialogBody = "Applied!";
    res.status.refreshRequested = true;
    return res;
}

S04aStatus IntelCtl6Controller::onApplyRatioLimits(const IntelCtl6Deps &deps,
                                                   const std::array<std::uint8_t, 8> &ccd0PRatios,
                                                   const std::array<std::uint8_t, 8> &ccd0PCounts,
                                                   const std::array<std::uint8_t, 8> &ccd0ERatios,
                                                   const std::array<std::uint8_t, 8> &ccd0ECounts,
                                                   const std::array<std::uint8_t, 8> &ccd1PRatios,
                                                   const std::array<std::uint8_t, 8> &ccd1ERatios) {
    S04aStatus st;
    if (!deps.bus) { st.error = -EINVAL; return st; }
    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    // Raw ELF intel_ctl6::on_pushButton_2_clicked (0x6205d0):
    // Programs CCD0/CCD1 P & E TRLs via NVL_MEM_CFG::Set_OcTurboRatioLimits (OCMB 0x8000002b)
    int rc = nvlSetOcTurboRatioLimits(*deps.bus, false, 0u, ccd0PRatios, ccd0PCounts, maxOcmbPolls_);
    if (rc != 0) { st.error = rc; return st; }
    rc = nvlSetOcTurboRatioLimits(*deps.bus, true, 0u, ccd0ERatios, ccd0ECounts, maxOcmbPolls_);
    if (rc != 0) { st.error = rc; return st; }

    rc = writePacked8BytesMsr(*deps.bus, 0u, 0x1adu, ccd0PRatios);
    if (rc != 0) { st.error = rc; return st; }
    rc = writePacked8BytesMsr(*deps.bus, 0u, 0x1aeu, ccd0PCounts);
    if (rc != 0) { st.error = rc; return st; }
    rc = writePacked8BytesMsr(*deps.bus, 0u, 0x650u, ccd0ERatios);
    if (rc != 0) { st.error = rc; return st; }
    rc = writePacked8BytesMsr(*deps.bus, 0u, 0x651u, ccd0ECounts);
    if (rc != 0) { st.error = rc; return st; }

    if (topo_.ccdCount > 1u) {
        rc = nvlSetOcTurboRatioLimits(*deps.bus, false, 1u, ccd1PRatios, ccd0PCounts, maxOcmbPolls_);
        if (rc != 0) { st.error = rc; return st; }
        rc = nvlSetOcTurboRatioLimits(*deps.bus, true, 1u, ccd1ERatios, ccd0ECounts, maxOcmbPolls_);
        if (rc != 0) { st.error = rc; return st; }
    }

    const std::uint8_t topRatio = ccd0PRatios[0] >= ccd0ERatios[0] ? ccd0PRatios[0] : ccd0ERatios[0];
    if (topRatio > 0u) {
        rc = wr199AllCores(*deps.bus, topo_.logicalCores, topRatio);
        if (rc != 0) { st.error = rc; return st; }
    }

    st.opsLog.push_back("apply_ratio_limits=applied");
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

S04aStatus IntelCtl6Controller::onAddBinModules(const IntelCtl6Deps &deps,
                                                bool isECore,
                                                unsigned topModulesPerCu,
                                                R84S04aMode mode) {
    S04aStatus st;
    if (!deps.bus || topModulesPerCu == 0u) { st.error = -EINVAL; return st; }
    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    unsigned updated = 0u;
    for (unsigned ccd = 0u; ccd < topo_.ccdCount; ++ccd) {
        std::vector<unsigned> candidates;
        for (unsigned i = 0u; i < topo_.physicalCores; ++i) {
            const unsigned coreCcd = (i < topo_.ccdOfCore.size()) ? topo_.ccdOfCore[i] : 0u;
            const bool coreIsE = (i < topo_.coreTypes.size()) && (topo_.coreTypes[i] == 0u);
            if (coreCcd == ccd && coreIsE == isECore) {
                candidates.push_back(i);
            }
        }
        // Rank by lowest fusedVidMv (best silicon first)
        std::stable_sort(candidates.begin(), candidates.end(), [this](unsigned a, unsigned b) {
            const int va = (a < topo_.fusedVidsMv.size()) ? topo_.fusedVidsMv[a] : 1200;
            const int vb = (b < topo_.fusedVidsMv.size()) ? topo_.fusedVidsMv[b] : 1200;
            return va < vb;
        });
        const std::size_t take = candidates.size() < topModulesPerCu ? candidates.size() : topModulesPerCu;
        for (std::size_t k = 0u; k < take; ++k) {
            const unsigned coreIdx = candidates[k];
            const int baseRatio = (coreIdx < topo_.fusedRatios.size()) ? topo_.fusedRatios[coreIdx] : 50;
            const std::uint8_t nextRatio = static_cast<std::uint8_t>(baseRatio < 254 ? (baseRatio + 1) : 255);
            const int rc = wrRatio(*deps.bus, topo_, coreIdx, nextRatio, true, maxOcmbPolls_);
            if (rc != 0) { st.error = rc; return st; }
            const GranularMinusResult gr = setGranularFrequencyMinus(
                *deps.bus, topo_, coreIdx, 0.0, true, mode, maxOcmbPolls_);
            if (gr.error != 0) { st.error = gr.error; return st; }
            ++updated;
        }
    }

    st.opsLog.push_back(std::string(isECore ? "addbin_e_cores=" : "addbin_p_cores=") +
                        std::to_string(updated));
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

S04aStatus IntelCtl6Controller::onLoopBoostCurve(const IntelCtl6Deps &deps,
                                                 unsigned maxGroups,
                                                 R84S04aMode mode) {
    S04aStatus st;
    if (!deps.bus || !deps.primer) { st.error = -EINVAL; return st; }
    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    const bool stressRunning = deps.env ? deps.env->isProcessRunning("Stress_by_Group.exe") : false;
    st.opsLog.push_back(stressRunning ? "stress_by_group=running" : "stress_by_group=absent");

    const unsigned groups = maxGroups == 0u ? 1u : maxGroups;
    for (unsigned g = 0u; g < groups; ++g) {
        const IntelCtlWorkerResult w1 = runIntelCtlWorkingThread1(IntelCtlWorkerFamily::IntelCtl6, *deps.primer);
        if (w1.error != 0) { st.error = w1.error; return st; }
        const IntelCtlWorkerResult w2 = runIntelCtlWorkingThread2(
            IntelCtlWorkerFamily::IntelCtl6,
            std::to_string(topo_.physicalCores),
            std::to_string(g),
            deps.env,
            mode);
        if (w2.notSupportedOnLinux) {
            st.addQuirk("Q16");
            st.error = w2.error;
            return st;
        }
        const int rc = deps.bus->clock().delayUs(200000u); // 0xc8 ms = 200 ms
        if (rc != 0) { st.error = rc; return st; }
        st.opsLog.push_back("loop_boost_group=" + std::to_string(g));
    }
    return st;
}

S04aStatus IntelCtl6Controller::onMaxoutAllLimits(const IntelCtl6Deps &deps) {
    S04aStatus st;
    if (!deps.bus) { st.error = -EINVAL; return st; }
    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    R8OcmbMailbox mb(*deps.bus, maxOcmbPolls_);
    // Wr_150maxratio(0x78) & Wr_150max_ring_ratio(0x53)
    const OcmbResult rCore = mb.transact(0u, 0x80000011u, 0x78u, true, false);
    if (rCore.error != 0) { st.error = rCore.error; return st; }
    const OcmbResult rRing = mb.transact(0u, 0x80000211u, 0x53u, true, false);
    if (rRing.error != 0) { st.error = rRing.error; return st; }

    // Unlimit MSR 0x601 & 0x610
    int rc = deps.bus->msrWrite(0u, 0x601u, 0x7ffULL);
    if (rc != 0) { st.error = rc; return st; }
    rc = deps.bus->msrWrite(0u, 0x610u, (0x7fffULL << 32) | 0x7fffULL);
    if (rc != 0) { st.error = rc; return st; }
    rc = wr199AllCores(*deps.bus, topo_.logicalCores, 0x78u);
    if (rc != 0) { st.error = rc; return st; }

    st.opsLog.push_back("maxout_all_limits=applied");
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    return st;
}

S04aStatus IntelCtl6Controller::onWriteSetting(const IntelCtl6Deps &deps,
                                               unsigned settingIndex,
                                               const std::string &valueText) {
    S04aStatus st;
    if (!deps.bus) { st.error = -EINVAL; return st; }
    const auto &catalog = intelCtl6Domain2Catalog();
    if (settingIndex >= catalog.size()) {
        st.error = -EINVAL;
        return st;
    }
    if (trimAscii(valueText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }

    std::uint64_t val = 0u;
    if (!parseStrictUInt64(valueText, val)) {
        st.error = -EINVAL;
        return st;
    }

    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    const auto &entry = catalog[settingIndex];
    if (entry.msr != 0u) {
        std::uint64_t cur = 0u;
        int rc = deps.bus->msrRead(0u, entry.msr, cur);
        if (rc != 0) { st.error = rc; return st; }
        const std::uint64_t next = insertBits64(cur, entry.bitLo, entry.bitHi, val);
        rc = deps.bus->msrWrite(0u, entry.msr, next);
        if (rc != 0) { st.error = rc; return st; }
    } else if (settingIndex == 6u) {
        // OCMB Max Per Core Ratio -> wrRatio(core, ratio, isNvl=true) across all physical cores
        const std::uint8_t ratio = static_cast<std::uint8_t>(val & 0xffu);
        for (unsigned c = 0u; c < topo_.physicalCores; ++c) {
            const int rc = wrRatio(*deps.bus, topo_, c, ratio, true, maxOcmbPolls_);
            if (rc != 0) { st.error = rc; return st; }
        }
    } else if (settingIndex == 7u) {
        // OCMB Max Ring Ratio -> per-CCD tile-routed 0x80000210/0x80000211
        R8OcmbMailbox mb(*deps.bus, maxOcmbPolls_);
        const unsigned ccdLoops = (topo_.ccdCount > 1u) ? 2u : 1u;
        for (unsigned ccd = 0u; ccd < ccdLoops; ++ccd) {
            const std::uint32_t physId = physIdForCore(topo_, representativeCpuForCcd(topo_, ccd));
            const OcmbResult rd = mb.transactNvlCore(0u, physId, entry.ocmbGetCmd, 0u, true, false);
            if (rd.error != 0) { st.error = rd.error; return st; }
            const std::uint32_t next = static_cast<std::uint32_t>(
                insertBits64(rd.data, entry.bitLo, entry.bitHi, val));
            const OcmbResult wr = mb.transactNvlCore(0u, physId, entry.ocmbSetCmd, next, true, false);
            if (wr.error != 0) { st.error = wr.error; return st; }
        }
    } else {
        // Exact OCMB opcode routing per ELF 0x6257a0 (never clobbering bit 0 of 0x80000018/19!):
        // idx 3: 0x16/17 [9:0], idx 4: 0x16/17 [31], idx 5: 0x10/11 [7:0], idx 8: 0x510/511 [7:0],
        // idx 14: 0x14/15 [2], idx 15: 0x18/19 [1], idx 16: 0x18/19 [3] inverted,
        // idx 17: 0x18/19 [4], idx 18: 0x18/19 [5].
        R8OcmbMailbox mb(*deps.bus, maxOcmbPolls_);
        const OcmbResult rd = mb.transact(0u, entry.ocmbGetCmd, 0u, true, false);
        if (rd.error != 0) { st.error = rd.error; return st; }
        std::uint64_t fieldVal = val;
        if (settingIndex == 4u || settingIndex == 14u || settingIndex == 15u ||
            settingIndex == 17u || settingIndex == 18u) {
            fieldVal = (val != 0u) ? 1u : 0u;
        } else if (settingIndex == 16u) {
            // ELF set_tvb_clip(val == 0): bit 3 = 1 when input == 0, bit 3 = 0 when input != 0
            fieldVal = (val == 0u) ? 1u : 0u;
        }
        const std::uint32_t next = static_cast<std::uint32_t>(
            insertBits64(rd.data, entry.bitLo, entry.bitHi, fieldVal));
        const OcmbResult wr = mb.transact(0u, entry.ocmbSetCmd, next, true, false);
        if (wr.error != 0) { st.error = wr.error; return st; }
    }

    st.opsLog.push_back(std::string("setting=") + entry.name);
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    return st;
}

S04aStatus IntelCtl6Controller::onApplyNgu(const IntelCtl6Deps &deps,
                                           const std::string &ratioText,
                                           R84S04aMode mode) {
    S04aStatus st;
    if (!deps.bus) { st.error = -EINVAL; return st; }
    if (trimAscii(ratioText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }

    int ratio = 0;
    if (mode == R84S04aMode::SafeHardwareWrite) {
        if (!parseStrictInt(ratioText, ratio)) {
            st.error = -EINVAL;
            return st;
        }
    } else {
        ratio = static_cast<int>(static_cast<std::uint32_t>(boardQtEditNumber(ratioText, false)));
    }

    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    const SetNguResult r = setNguRatio(*deps.bus, true, nvlCpu_.mchbarBase(), ratio, mode, maxOcmbPolls_);
    if (r.q10NegativeWrapWitnessed || r.q10BaseOmissionWitnessed) st.addQuirk("Q10");
    if (r.error != 0) {
        st.error = r.error;
        return st;
    }
    st.opsLog.push_back("ngu_ratio=" + std::to_string(r.effectiveRatio));
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    return st;
}

S04aStatus IntelCtl6Controller::onApplyGt(const IntelCtl6Deps &deps,
                                          const std::string &ratioText,
                                          R84S04aMode mode) {
    S04aStatus st;
    if (!deps.bus) { st.error = -EINVAL; return st; }
    if (trimAscii(ratioText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }

    int ratio = 0;
    if (mode == R84S04aMode::SafeHardwareWrite) {
        if (!parseStrictInt(ratioText, ratio) || ratio < 0 || ratio > 255) {
            st.error = -EINVAL;
            return st;
        }
    } else {
        ratio = static_cast<int>(boardQtEditNumber(ratioText, false));
    }

    const int cpuRc = r8RequireIntelCpu(*deps.bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    R8OcmbMailbox mb(*deps.bus, maxOcmbPolls_);
    const OcmbResult rd = mb.transact(0u, 0x80000110u, 0u, true, false);
    if (rd.error != 0) { st.error = rd.error; return st; }
    const std::uint32_t next = (rd.data & ~0xffu) | static_cast<std::uint32_t>(ratio & 0xff);
    const OcmbResult wr = mb.transact(0u, 0x80000111u, next, true, false);
    if (wr.error != 0) { st.error = wr.error; return st; }

    st.opsLog.push_back("gt_ratio=" + std::to_string(ratio));
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    return st;
}

S04aStatus IntelCtl6Controller::onXocClicked() const {
    S04aStatus st;
    st.spawnedWindow = "nvl_xoc";
    st.quitOnClose = true;
    st.deleteOnClose = true;
    return st;
}

GnrVidTableModel IntelCtl6Controller::buildVidTable() const {
    std::vector<double> coreVids;
    std::vector<int> coreRatios;
    coreVids.reserve(topo_.fusedVidsMv.size());
    for (int v : topo_.fusedVidsMv) coreVids.push_back(static_cast<double>(v));
    coreRatios = topo_.fusedRatios;
    if (coreVids.size() != coreRatios.size()) {
        const std::size_t n = (std::min)(coreVids.size(), coreRatios.size());
        coreVids.resize(n);
        coreRatios.resize(n);
    }
    const std::vector<double> ringVids = {950.0};
    const std::vector<int> ringRatios = {40};
    return buildGnrVidTable(coreVids, coreRatios, ringVids, ringRatios, topo_.favoredIndices);
}

// ============================================================================
// 6.1 Group C -- intel_ctl2
// ============================================================================

const std::vector<const char *> &intelCtl2VoltageDomains(bool additionalFivrRails) {
    static const std::vector<const char *> kDefault6 = {
        "0 IA Core", "1 GT", "2 Ring", "3 GT Media", "4 System Agent", "5 L2 Atom"
    };
    static const std::vector<const char *> kFivr10 = {
        "0 IA Core", "1 GT", "2 Ring", "3 GT Media",
        "4 VCCCFN", "5 VCCIO", "6 VCCMDFIA", "7 VCCMDFI", "8 VCCDDRD", "9 VCCDDRA"
    };
    return additionalFivrRails ? kFivr10 : kDefault6;
}

const std::vector<const char *> &intelCtl2Domain2Names() {
    static const std::vector<const char *> kNames = {
        "PL1", "PL2", "TAU", "ICCMAX", "ICCMAX Unlimit",
        "OCMB Max Core Ratio", "OCMB Max Per Core Ratio",
        "OCMB Max Ring Ratio", "OCMB Max Atom Ratio",
        "Min Ring Ratio", "Max Ring Ratio", "OS Max Ratio",
        "HWP Min Ratio", "HWP Max Ratio", "BCLK Aware",
        "Disable Ring DownBin", "Disable TVB Clipping",
        "Disable TVB V Opt", "Disable TVB Vmax Stress",
        "FIVR Spread", "FIVR FSW", "IVR Faults Dis", "IVR Eff Dis",
        "PWR_PERF_PLTFRM_OVR", "EE_TURBO_DIS", "RTH_DIS",
        "VR_THERM_ALERT_DIS", "DIS_RING_EE", "HW_Guide_Sch"
    };
    return kNames;
}

std::string serializeIntelCtl2CsvProfile(const IntelCtl2CsvProfile &p) {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    appendCsvArrayRow(os, p.pCoreRatios);
    appendCsvArrayRow(os, p.pCoreCounts);
    appendCsvArrayRow(os, p.eCoreRatios);
    appendCsvArrayRow(os, p.eCoreCounts);
    os << formatDoubleCsv(p.bclkMhz) << ',' << formatDoubleCsv(p.pcieMhz) << '\n';
    appendCsvRow(os, p.perCoreRatios);
    appendCsvRow(os, p.perCoreVoltagesMv);
    appendCsvRow(os, p.perCoreOverrides);
    appendCsvRow(os, p.perCoreOffsetsMv);
    os << formatDoubleCsv(p.syncLockFlag) << '\n';
    appendCsvArrayRow(os, p.cacheRatio620);
    appendCsvArrayRow(os, p.ringOcmb210);
    appendCsvArrayRow(os, p.tvbOcmb018);
    appendCsvRow(os, p.coreVfOffsetsMv);
    appendCsvRow(os, p.ringVfOffsetsMv);
    std::vector<double> flatOctvb;
    for (const auto &t : p.octvb2Tuples) {
        for (double v : t) flatOctvb.push_back(v);
    }
    appendCsvRow(os, flatOctvb);
    return os.str();
}

int parseIntelCtl2CsvProfile(const std::string &csv, IntelCtl2CsvProfile &out) {
    out = IntelCtl2CsvProfile{};
    const auto lines = splitCsvLines(csv);
    if (lines.size() < 16u) return -EINVAL;

    std::vector<double> row;
    auto parseFixed = [&](std::size_t idx, double *dst, std::size_t count) -> bool {
        if (!parseCsvDoubleRow(lines[idx], row) || row.size() != count) return false;
        for (std::size_t i = 0u; i < count; ++i) dst[i] = row[i];
        return true;
    };

    if (!parseFixed(0u, out.pCoreRatios.data(), 8u)) return -EINVAL;
    if (!parseFixed(1u, out.pCoreCounts.data(), 8u)) return -EINVAL;
    if (!parseFixed(2u, out.eCoreRatios.data(), 8u)) return -EINVAL;
    if (!parseFixed(3u, out.eCoreCounts.data(), 8u)) return -EINVAL;

    if (!parseCsvDoubleRow(lines[4], row) || row.size() < 2u) return -EINVAL;
    out.bclkMhz = row[0];
    out.pcieMhz = row[1];

    if (!parseCsvDoubleRow(lines[5], out.perCoreRatios)) return -EINVAL;
    if (!parseCsvDoubleRow(lines[6], out.perCoreVoltagesMv)) return -EINVAL;
    if (!parseCsvDoubleRow(lines[7], out.perCoreOverrides)) return -EINVAL;
    if (!parseCsvDoubleRow(lines[8], out.perCoreOffsetsMv)) return -EINVAL;

    if (!parseCsvDoubleRow(lines[9], row) || row.empty()) return -EINVAL;
    out.syncLockFlag = row[0];

    if (!parseFixed(10u, out.cacheRatio620.data(), 2u)) return -EINVAL;
    if (!parseFixed(11u, out.ringOcmb210.data(), 2u)) return -EINVAL;
    if (!parseFixed(12u, out.tvbOcmb018.data(), 2u)) return -EINVAL;
    if (!parseCsvDoubleRow(lines[13], out.coreVfOffsetsMv)) return -EINVAL;
    if (!parseCsvDoubleRow(lines[14], out.ringVfOffsetsMv)) return -EINVAL;

    if (!parseCsvDoubleRow(lines[15], row) || (row.size() % 5u) != 0u) return -EINVAL;
    for (std::size_t i = 0u; i < row.size(); i += 5u) {
        std::array<double, 5> tup{{row[i], row[i + 1u], row[i + 2u], row[i + 3u], row[i + 4u]}};
        out.octvb2Tuples.push_back(tup);
    }
    return 0;
}

IntelCtl2Controller::IntelCtl2Controller(const R8CoreTopology &topo,
                                         bool additionalFivrRails,
                                         bool isMaximus,
                                         bool isRkl,
                                         unsigned maxOcmbPolls)
    : topo_(topo),
      additionalFivrRails_(additionalFivrRails),
      isMaximus_(isMaximus),
      isRkl_(isRkl),
      maxOcmbPolls_(maxOcmbPolls == 0u ? kDefaultOcmbMaxPolls : maxOcmbPolls) {}

S04aStatus IntelCtl2Controller::onApplyVoltage(R8LowLevelBus &bus,
                                               unsigned domainIndex,
                                               IntelVoltageMode vmode,
                                               const std::string &voltageMvText) {
    S04aStatus st;
    if (domainIndex >= intelCtl2VoltageDomains(additionalFivrRails_).size()) {
        st.error = -EINVAL;
        return st;
    }
    if (trimAscii(voltageMvText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }
    double mv = 0.0;
    if (!parseStrictDouble(voltageMvText, mv)) {
        st.error = -EINVAL;
        return st;
    }
    if (vmode == IntelVoltageMode::Offset) {
        const double steps = mv / kOcmbVidScaleMv;
        const double rounded = steps >= 0.0 ? std::floor(steps + 0.5) : std::ceil(steps - 0.5);
        if (rounded < -1024.0 || rounded > 1023.0) {
            st.error = -EINVAL;
            return st;
        }
    } else if (mv < 0.0 || mv > 4000.0) {
        st.error = -EINVAL;
        return st;
    }

    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    int rc = perCoreOverrideDisable(bus, maxOcmbPolls_);
    if (rc != 0) { st.error = rc; return st; }

    R8OcmbMailbox mb(bus, maxOcmbPolls_);
    const std::uint32_t getCmd = 0x80000010u | ((domainIndex & 0xfu) << 8);
    const OcmbResult rd = mb.transact(0u, getCmd, 0u, true, false);
    if (rd.error != 0) { st.error = rd.error; return st; }

    std::uint32_t eax = rd.data;
    if (vmode == IntelVoltageMode::Offset) {
        const double steps = clampDouble(mv / kOcmbVidScaleMv, -1024.0, 1023.0);
        const int off = static_cast<int>(steps >= 0.0 ? std::floor(steps + 0.5) : std::ceil(steps - 0.5));
        eax = (eax & ~0xffe00000u) | (static_cast<std::uint32_t>(off & 0x7ff) << 21);
    } else {
        const std::uint32_t vid = encodeOcmbVoltageStep(mv);
        eax = (eax & ~0x000fff00u) | ((vid & 0xfffu) << 8);
        if (vmode == IntelVoltageMode::Manual) eax |= 0x100000u;
        else eax &= ~0x100000u;
    }
    const std::uint32_t setCmd = 0x80000011u | ((domainIndex & 0xfu) << 8);
    const OcmbResult wr = mb.transact(0u, setCmd, eax, true, false);
    if (wr.error != 0) { st.error = wr.error; return st; }
    rc = bus.clock().delayUs(1000u);
    if (rc != 0) { st.error = rc; return st; }

    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

S04aStatus IntelCtl2Controller::onApplyRing(R8LowLevelBus &bus,
                                            R8VrmController *vrm,
                                            bool manualVcoreMode,
                                            std::uint32_t currentVcoreMv,
                                            const std::string &ringRatioText) {
    S04aStatus st;
    if (trimAscii(ringRatioText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }
    int ratio = 0;
    if (!parseStrictInt(ringRatioText, ratio) || ratio < 0 || ratio > 127) {
        st.error = -EINVAL;
        return st;
    }

    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    bool bumped = false;
    if (isMaximus_ && isRkl_ && manualVcoreMode && vrm != nullptr) {
        // MAXIMUS + RKL + manual VCore temporary bump (0x6d6 = 1750 mV or 0x73a = 1850 mV)
        const std::uint16_t bumpMv = currentVcoreMv < 1750u ? 0x6d6u : 0x73au;
        const R8VrmTransferResult vr = vrm->writeWord(0x21u, bumpMv);
        if (vr.error != 0) { st.error = vr.error; return st; }
        bumped = true;
        st.opsLog.push_back("vrm_ring_bump_mv=" + std::to_string(bumpMv));
    }

    const std::uint64_t msr620 = (static_cast<std::uint64_t>(ratio & 0x7f) << 8) |
                                 static_cast<std::uint64_t>(ratio & 0x7f);
    const int rc = bus.msrWrite(0u, 0x620u, msr620);

    if (bumped && vrm != nullptr) {
        const R8VrmTransferResult vr = vrm->writeWord(0x21u, static_cast<std::uint16_t>(currentVcoreMv));
        st.opsLog.push_back("vrm_ring_restore_mv=" + std::to_string(currentVcoreMv));
        if (rc == 0 && vr.error != 0) {
            st.error = vr.error;
            return st;
        }
    }
    if (rc != 0) { st.error = rc; return st; }

    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    return st;
}

S04aStatus IntelCtl2Controller::onSaveProfile(R8ProfileStore &store,
                                              const std::string &path,
                                              const IntelCtl2CsvProfile &profile) {
    S04aStatus st;
    if (path.empty()) { st.error = -EINVAL; return st; }
    const std::string csv = serializeIntelCtl2CsvProfile(profile);
    const std::vector<std::uint8_t> bytes(csv.begin(), csv.end());
    st.error = store.writeBytes(path, bytes);
    return st;
}

S04aStatus IntelCtl2Controller::onLoadProfile(R8LowLevelBus &bus,
                                              R8ProfileStore &store,
                                              const std::string &path,
                                              IntelCtl2CsvProfile &loadedOut) {
    S04aStatus st;
    loadedOut = IntelCtl2CsvProfile{};
    if (path.empty()) { st.error = -EINVAL; return st; }
    std::vector<std::uint8_t> bytes;
    int rc = store.readBytes(path, bytes);
    if (rc != 0) { st.error = rc; return st; }

    const std::string csv(bytes.begin(), bytes.end());
    rc = parseIntelCtl2CsvProfile(csv, loadedOut);
    if (rc != 0) { st.error = rc; return st; }

    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    // Apply TRLs 0x1ad/0x1ae/0x650/0x651 and MSR 0x620 + OCMB 0x80000211 / 0x80000019
    std::array<std::uint8_t, 8> pRat{}, pCnt{}, eRat{}, eCnt{};
    for (std::size_t i = 0u; i < 8u; ++i) {
        pRat[i] = static_cast<std::uint8_t>(clampDouble(loadedOut.pCoreRatios[i], 0.0, 255.0));
        pCnt[i] = static_cast<std::uint8_t>(clampDouble(loadedOut.pCoreCounts[i], 0.0, 255.0));
        eRat[i] = static_cast<std::uint8_t>(clampDouble(loadedOut.eCoreRatios[i], 0.0, 255.0));
        eCnt[i] = static_cast<std::uint8_t>(clampDouble(loadedOut.eCoreCounts[i], 0.0, 255.0));
    }
    rc = writePacked8BytesMsr(bus, 0u, 0x1adu, pRat);
    if (rc != 0) { st.error = rc; return st; }
    rc = writePacked8BytesMsr(bus, 0u, 0x1aeu, pCnt);
    if (rc != 0) { st.error = rc; return st; }
    rc = writePacked8BytesMsr(bus, 0u, 0x650u, eRat);
    if (rc != 0) { st.error = rc; return st; }
    rc = writePacked8BytesMsr(bus, 0u, 0x651u, eCnt);
    if (rc != 0) { st.error = rc; return st; }

    const std::uint64_t msr620 =
        (static_cast<std::uint64_t>(static_cast<unsigned>(clampDouble(loadedOut.cacheRatio620[1], 0.0, 127.0)) & 0x7fu) << 8) |
        static_cast<std::uint64_t>(static_cast<unsigned>(clampDouble(loadedOut.cacheRatio620[0], 0.0, 127.0)) & 0x7fu);
    rc = bus.msrWrite(0u, 0x620u, msr620);
    if (rc != 0) { st.error = rc; return st; }

    R8OcmbMailbox mb(bus, maxOcmbPolls_);
    const std::uint32_t ringEax =
        (static_cast<std::uint32_t>(clampDouble(loadedOut.ringOcmb210[0], 0.0, 65535.0)) & 0xffffu) |
        ((static_cast<std::uint32_t>(clampDouble(loadedOut.ringOcmb210[1], 0.0, 65535.0)) & 0xffffu) << 16);
    const OcmbResult rRing = mb.transact(0u, 0x80000211u, ringEax, true, false);
    if (rRing.error != 0) { st.error = rRing.error; return st; }

    const std::uint32_t tvbEax =
        (static_cast<std::uint32_t>(clampDouble(loadedOut.tvbOcmb018[0], 0.0, 65535.0)) & 0xffffu) |
        ((static_cast<std::uint32_t>(clampDouble(loadedOut.tvbOcmb018[1], 0.0, 65535.0)) & 0xffffu) << 16);
    const OcmbResult rTvb = mb.transact(0u, 0x80000019u, tvbEax, true, false);
    if (rTvb.error != 0) { st.error = rTvb.error; return st; }

    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

// ============================================================================
// 6.2 Group C -- intel_ctl3 (Arrow Lake, CSV .pro + OCTVB_ARL + Q05 fix)
// ============================================================================

const std::vector<const char *> &intelCtl3VoltageDomains(R84S04aMode mode) {
    static const std::vector<const char *> kSafe = {
        "0 IA P-Core", "0 IA E-Core", "1 GT", "2 Ring", "3 GT Media",
        "4 System Agent", "5 Atom PLL", "6 Mem SS", "7 NGU", "8 CPU_SA"
    };
    static const std::vector<const char *> kReplay = {
        "0 IA P-Core", "0 IA E-Core", "1 GT", "2 Ring", "3 GT Media",
        "4 System Agent", "5 Atom PLL", "6 Mem SS", "7 NUG", "8 CPU_SA" // Q14 literal ELF typo
    };
    return (mode == R84S04aMode::SafeHardwareWrite) ? kSafe : kReplay;
}

std::string serializeIntelCtl3CsvProfile(const IntelCtl3CsvProfile &p) {
    // Exact ELF intel_ctl3::on_pushButton_11_clicked (0x5e6930):
    // 4-byte MSB-first rows for 0x80000210 (row 11), 0x80000018 (row 12), and domains 4..8 (rows 18..22);
    // 99999.0 sentinel prefix on Ring VF row (row 14).
    std::ostringstream os;
    os.imbue(std::locale::classic());
    auto appendMsb4Row = [&](std::uint32_t w) {
        os << static_cast<unsigned>((w >> 24) & 0xffu) << ','
           << static_cast<unsigned>((w >> 16) & 0xffu) << ','
           << static_cast<unsigned>((w >> 8) & 0xffu) << ','
           << static_cast<unsigned>(w & 0xffu) << '\n';
    };

    appendCsvArrayRow(os, p.base.pCoreRatios);
    appendCsvArrayRow(os, p.base.pCoreCounts);
    appendCsvArrayRow(os, p.base.eCoreRatios);
    appendCsvArrayRow(os, p.base.eCoreCounts);
    os << formatDoubleCsv(p.base.bclkMhz) << ',' << formatDoubleCsv(p.base.pcieMhz) << '\n';
    appendCsvRow(os, p.base.perCoreRatios);
    appendCsvRow(os, p.base.perCoreVoltagesMv);
    appendCsvRow(os, p.base.perCoreOverrides);
    appendCsvRow(os, p.base.perCoreOffsetsMv);
    os << formatDoubleCsv(p.base.syncLockFlag) << '\n';
    appendCsvArrayRow(os, p.base.cacheRatio620);

    const std::uint32_t ringWord =
        (p.ringOcmb210Dword != 0u)
            ? p.ringOcmb210Dword
            : ((static_cast<std::uint32_t>(clampDouble(p.base.ringOcmb210[0], 0.0, 65535.0)) & 0xffffu) |
               ((static_cast<std::uint32_t>(clampDouble(p.base.ringOcmb210[1], 0.0, 65535.0)) & 0xffffu) << 16));
    const std::uint32_t tvbWord =
        (p.tvbOcmb018Dword != 0u)
            ? p.tvbOcmb018Dword
            : ((static_cast<std::uint32_t>(clampDouble(p.base.tvbOcmb018[0], 0.0, 65535.0)) & 0xffffu) |
               ((static_cast<std::uint32_t>(clampDouble(p.base.tvbOcmb018[1], 0.0, 65535.0)) & 0xffffu) << 16));
    appendMsb4Row(ringWord); // Row 11: 4 MSB-first bytes of 0x80000210
    appendMsb4Row(tvbWord);  // Row 12: 4 MSB-first bytes of 0x80000018

    appendCsvRow(os, p.base.coreVfOffsetsMv); // Row 13
    // Row 14: Ring VF offsets prefixed with ELF 99999.0 sentinel (0x40f869f000000000)
    std::vector<double> ringVfRow;
    ringVfRow.reserve(1u + p.base.ringVfOffsetsMv.size());
    ringVfRow.push_back(99999.0);
    for (double v : p.base.ringVfOffsetsMv) ringVfRow.push_back(v);
    appendCsvRow(os, ringVfRow);

    std::vector<double> flatOctvb;
    for (const auto &t : p.base.octvb2Tuples) {
        for (double v : t) flatOctvb.push_back(v);
    }
    appendCsvRow(os, flatOctvb);              // Row 15
    appendCsvRow(os, p.perCoreGranularMinusMhz); // Row 16
    appendCsvArrayRow(os, p.vLimitsMv);       // Row 17

    // Rows 18..22: 5 separate 4-byte MSB-first OCMB rows for ARL domains 4..8 (0x410..0x810)
    for (std::size_t i = 0u; i < 5u; ++i) {
        const std::uint32_t dw =
            (p.subDomainOcmbDwords[i] != 0u)
                ? p.subDomainOcmbDwords[i]
                : static_cast<std::uint32_t>(p.subDomainRatios[i]);
        appendMsb4Row(dw);
    }

    // Rows 23..25: OCTVB_ARL per-core, P-TRL, E-TRL
    auto packPairs = [](const std::vector<OctvbPointPair> &vec) {
        std::vector<double> flat;
        flat.reserve(vec.size() * 4u);
        for (const auto &pt : vec) {
            flat.push_back(static_cast<double>(pt.temp0C));
            flat.push_back(static_cast<double>(pt.ratio0));
            flat.push_back(static_cast<double>(pt.temp1C));
            flat.push_back(static_cast<double>(pt.ratio1));
        }
        return flat;
    };
    appendCsvRow(os, packPairs(p.octvbArl.perCore));
    appendCsvRow(os, packPairs(p.octvbArl.pCoreTrl));
    appendCsvRow(os, packPairs(p.octvbArl.eCoreTrl));
    return os.str();
}

int parseIntelCtl3CsvProfile(const std::string &csv, IntelCtl3CsvProfile &out) {
    out = IntelCtl3CsvProfile{};
    const auto lines = splitCsvLines(csv);
    if (lines.size() < 26u) return -EINVAL;

    std::vector<double> row;
    auto parseFixed = [&](std::size_t idx, double *dst, std::size_t count) -> bool {
        if (!parseCsvDoubleRow(lines[idx], row) || row.size() != count) return false;
        for (std::size_t i = 0u; i < count; ++i) dst[i] = row[i];
        return true;
    };
    auto parseMsb4 = [&](std::size_t idx, std::uint32_t &dwordOut) -> bool {
        if (!parseCsvDoubleRow(lines[idx], row) || row.size() != 4u) return false;
        std::uint32_t w = 0u;
        for (std::size_t i = 0u; i < 4u; ++i) {
            if (!std::isfinite(row[i]) || row[i] < 0.0 || row[i] > 255.0) return false;
            w |= (static_cast<std::uint32_t>(row[i]) & 0xffu) << ((3u - i) * 8u);
        }
        dwordOut = w;
        return true;
    };

    if (!parseFixed(0u, out.base.pCoreRatios.data(), 8u)) return -EINVAL;
    if (!parseFixed(1u, out.base.pCoreCounts.data(), 8u)) return -EINVAL;
    if (!parseFixed(2u, out.base.eCoreRatios.data(), 8u)) return -EINVAL;
    if (!parseFixed(3u, out.base.eCoreCounts.data(), 8u)) return -EINVAL;

    if (!parseCsvDoubleRow(lines[4], row) || row.size() < 2u) return -EINVAL;
    out.base.bclkMhz = row[0];
    out.base.pcieMhz = row[1];

    if (!parseCsvDoubleRow(lines[5], out.base.perCoreRatios)) return -EINVAL;
    if (!parseCsvDoubleRow(lines[6], out.base.perCoreVoltagesMv)) return -EINVAL;
    if (!parseCsvDoubleRow(lines[7], out.base.perCoreOverrides)) return -EINVAL;
    if (!parseCsvDoubleRow(lines[8], out.base.perCoreOffsetsMv)) return -EINVAL;

    if (!parseCsvDoubleRow(lines[9], row) || row.empty()) return -EINVAL;
    out.base.syncLockFlag = row[0];

    if (!parseFixed(10u, out.base.cacheRatio620.data(), 2u)) return -EINVAL;
    if (!parseMsb4(11u, out.ringOcmb210Dword)) return -EINVAL;
    out.base.ringOcmb210[0] = static_cast<double>(out.ringOcmb210Dword & 0xffffu);
    out.base.ringOcmb210[1] = static_cast<double>((out.ringOcmb210Dword >> 16) & 0xffffu);

    if (!parseMsb4(12u, out.tvbOcmb018Dword)) return -EINVAL;
    out.base.tvbOcmb018[0] = static_cast<double>(out.tvbOcmb018Dword & 0xffffu);
    out.base.tvbOcmb018[1] = static_cast<double>((out.tvbOcmb018Dword >> 16) & 0xffffu);

    if (!parseCsvDoubleRow(lines[13], out.base.coreVfOffsetsMv)) return -EINVAL;
    if (!parseCsvDoubleRow(lines[14], row) || row.empty() || row[0] != 99999.0) return -EINVAL;
    out.base.ringVfOffsetsMv.assign(row.begin() + 1, row.end());

    if (!parseCsvDoubleRow(lines[15], row) || (row.size() % 5u) != 0u) return -EINVAL;
    for (std::size_t i = 0u; i < row.size(); i += 5u) {
        std::array<double, 5> tup{{row[i], row[i + 1u], row[i + 2u], row[i + 3u], row[i + 4u]}};
        out.base.octvb2Tuples.push_back(tup);
    }

    if (!parseCsvDoubleRow(lines[16], out.perCoreGranularMinusMhz)) return -EINVAL;
    if (!parseCsvDoubleRow(lines[17], row) || row.size() != 7u) return -EINVAL;
    for (std::size_t i = 0u; i < 7u; ++i) out.vLimitsMv[i] = row[i];

    for (std::size_t i = 0u; i < 5u; ++i) {
        if (!parseMsb4(18u + i, out.subDomainOcmbDwords[i])) return -EINVAL;
        out.subDomainRatios[i] = static_cast<std::uint8_t>(out.subDomainOcmbDwords[i] & 0xffu);
    }

    auto unpackPairs = [&](std::size_t idx, std::vector<OctvbPointPair> &dst) -> bool {
        if (!parseCsvDoubleRow(lines[idx], row) || (row.size() % 4u) != 0u) return false;
        dst.clear();
        for (std::size_t i = 0u; i < row.size(); i += 4u) {
            for (std::size_t k = 0u; k < 4u; ++k) {
                if (!std::isfinite(row[i + k]) || row[i + k] < 0.0 || row[i + k] > 255.0) {
                    return false;
                }
            }
            OctvbPointPair pt;
            pt.temp0C = static_cast<int>(row[i]);
            pt.ratio0 = static_cast<int>(row[i + 1u]);
            pt.temp1C = static_cast<int>(row[i + 2u]);
            pt.ratio1 = static_cast<int>(row[i + 3u]);
            dst.push_back(pt);
        }
        return true;
    };
    if (!unpackPairs(23u, out.octvbArl.perCore)) return -EINVAL;
    if (!unpackPairs(24u, out.octvbArl.pCoreTrl)) return -EINVAL;
    if (!unpackPairs(25u, out.octvbArl.eCoreTrl)) return -EINVAL;
    return 0;
}

IntelCtl3Controller::IntelCtl3Controller(const R8CoreTopology &topo,
                                         std::uint64_t mchbarBase,
                                         unsigned maxOcmbPolls)
    : topo_(topo),
      mchbarBase_(mchbarBase),
      maxOcmbPolls_(maxOcmbPolls == 0u ? kDefaultOcmbMaxPolls : maxOcmbPolls) {}

S04aStatus IntelCtl3Controller::onApplyVoltage(R8LowLevelBus &bus,
                                               unsigned domainIndex,
                                               IntelVoltageMode vmode,
                                               const std::string &voltageMvText,
                                               R84S04aMode mode) {
    // Exact ELF intel_ctl3::on_pushButton_clicked (0x5e2d80):
    // ARL uses standard OCMB 0x80000X10/0x80000X11 with per-core WrmsrTx/RdmsrTx on P/E cores
    // (NEVER NVL's 0x80000033 global offset opcode!).
    S04aStatus st;
    if (domainIndex >= intelCtl3VoltageDomains(mode).size()) {
        st.error = -EINVAL;
        return st;
    }
    if (trimAscii(voltageMvText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }

    double mv = 0.0;
    if (mode == R84S04aMode::SafeHardwareWrite) {
        if (!parseStrictDouble(voltageMvText, mv)) { st.error = -EINVAL; return st; }
        if (vmode == IntelVoltageMode::Offset) {
            const double steps = mv / kOcmbVidScaleMv;
            const double rounded = steps >= 0.0 ? std::floor(steps + 0.5) : std::ceil(steps - 0.5);
            if (rounded < -1024.0 || rounded > 1023.0) { st.error = -EINVAL; return st; }
        } else if (mv < 0.0 || mv > 4000.0) {
            st.error = -EINVAL;
            return st;
        }
    } else {
        const double rawMv = boardQtToDouble(voltageMvText);
        mv = std::isfinite(rawMv) ? rawMv : 0.0;
    }

    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    R8OcmbMailbox mb(bus, maxOcmbPolls_);
    const auto patchAndWrite = [&](unsigned cpu, std::uint32_t getCmd, std::uint32_t setCmd) -> int {
        const OcmbResult rd = mb.transact(cpu, getCmd, 0u, true, false);
        if (rd.error != 0) return rd.error;
        std::uint32_t eax = rd.data;
        if (vmode == IntelVoltageMode::Offset) {
            const double steps = clampDouble(mv / kOcmbVidScaleMv, -1024.0, 1023.0);
            const int off = static_cast<int>(steps >= 0.0 ? std::floor(steps + 0.5) : std::ceil(steps - 0.5));
            eax = (eax & ~0xffe00000u) | (static_cast<std::uint32_t>(off & 0x7ff) << 21);
        } else {
            const std::uint32_t vid = encodeOcmbVoltageStepTrunc(mv);
            eax = (eax & 0xfff000ffu) | ((vid & 0xfffu) << 8);
            if (vmode == IntelVoltageMode::Manual) eax |= 0x100000u;
            else eax &= ~0x100000u;
        }
        const OcmbResult wr = mb.transact(cpu, setCmd, eax, true, false);
        return wr.error;
    };

    const std::uint32_t hwDomain = (domainIndex <= 1u) ? 0u : (domainIndex - 1u);
    if (domainIndex <= 1u) {
        const int rc = perCoreOverrideEnable(bus, maxOcmbPolls_);
        if (rc != 0) { st.error = rc; return st; }
        const bool isPcoreMode = (domainIndex == 0u);
        unsigned count = 0u;
        for (unsigned c = 0u; c < topo_.physicalCores; ++c) {
            const std::uint8_t coreType = (c < topo_.coreTypes.size()) ? topo_.coreTypes[c] : 1u;
            if (isPcoreMode ? (coreType == 0u) : (coreType == 1u)) continue;
            const int wrc = patchAndWrite(c, 0x80000010u, 0x80000011u);
            if (wrc != 0) { st.error = wrc; return st; }
            ++count;
        }
        st.opsLog.push_back("arl_voltage_percore=" + std::to_string(count));
    } else {
        const int rc = perCoreOverrideDisable(bus, maxOcmbPolls_);
        if (rc != 0) { st.error = rc; return st; }
        const std::uint32_t domShift = (hwDomain & 0xfu) << 8;
        const int wrc = patchAndWrite(0u, 0x80000010u | domShift, 0x80000011u | domShift);
        if (wrc != 0) { st.error = wrc; return st; }
        st.opsLog.push_back("arl_voltage_domain=" + std::to_string(hwDomain));
    }

    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

S04aStatus IntelCtl3Controller::onToggleDynamicMem(R8DynamicFreqControl &dynFreq) {
    S04aStatus st;
    const bool enabling = !dynamicMemOn_;
    const int rc = dynFreq.setDynamicFreq(enabling ? 1 : 2);
    if (rc != 0) { st.error = rc; return st; }
    dynamicMemOn_ = enabling;
    return st;
}

S04aStatus IntelCtl3Controller::onXocClicked() const {
    S04aStatus st;
    st.spawnedWindow = "arl_xoc";
    st.quitOnClose = true;
    st.deleteOnClose = true;
    return st;
}

S04aStatus IntelCtl3Controller::onApplyVLimits(R8LowLevelBus &bus,
                                               const std::array<std::uint32_t, 7> &vLimitsMv) {
    S04aStatus st;
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }
    R8OcmbMailbox mb(bus, maxOcmbPolls_);
    // Exact ELF intel_ctl3::on_pushButton_15_clicked (0x5e60d0) & Load (0x5ec449):
    // ARL hardware VLimit domains are {0 (per-core), 1 (GT), 2 (Ring), 4 (SA), 6 (MemSS), 7 (NGU)} —
    // NEVER dense 0..6 (domains 3 and 5 are NOT valid ARL VLimit targets!).
    // vLimitsMv layout: [0]=PCore, [1]=GT, [2]=Ring, [3]=SA, [4]=MemSS, [5]=NGU, [6]=ECore.
    const auto writeVLimit = [&](unsigned cpu, unsigned hwDom, std::uint32_t mv) -> int {
        const std::uint32_t getCmd = 0x80000028u | ((hwDom & 0xffu) << 8);
        const OcmbResult rd = mb.transact(cpu, getCmd, 0u, true, false);
        if (rd.error != 0) return rd.error;
        const std::uint32_t encoded = encodeOcmbVLimitTrunc(mv);
        const std::uint32_t eax = (rd.data & 0xff000000u) | (encoded & 0x00ffffffu);
        const std::uint32_t setCmd = 0x80000029u | ((hwDom & 0xffu) << 8);
        const OcmbResult wr = mb.transact(cpu, setCmd, eax, true, false);
        return wr.error;
    };

    // Per-core domain 0 (P-cores use vLimitsMv[0], E-cores use vLimitsMv[6] when non-zero else vLimitsMv[0])
    const unsigned nCores = topo_.physicalCores > 0u ? topo_.physicalCores : 1u;
    for (unsigned c = 0u; c < nCores; ++c) {
        const bool isE = (c < topo_.coreTypes.size()) && (topo_.coreTypes[c] == 0u);
        const std::uint32_t mv = (isE && vLimitsMv[6] > 0u) ? vLimitsMv[6] : vLimitsMv[0];
        const int rc = writeVLimit(c, 0u, mv);
        if (rc != 0) { st.error = rc; return st; }
    }

    // Exact global ARL VLimit domains: {1, 2, 4, 6, 7}
    static const std::array<std::pair<unsigned, std::size_t>, 5> kGlobalDoms{{
        {1u, 1u}, // GT
        {2u, 2u}, // Ring
        {4u, 3u}, // System Agent (domain 4, NOT 3!)
        {6u, 4u}, // MemSS (domain 6, NOT 4!)
        {7u, 5u}  // NGU (domain 7, NOT 5!)
    }};
    for (const auto &kv : kGlobalDoms) {
        const int rc = writeVLimit(0u, kv.first, vLimitsMv[kv.second]);
        if (rc != 0) { st.error = rc; return st; }
    }
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    return st;
}

S04aStatus IntelCtl3Controller::onApplyMemss(R8LowLevelBus &bus,
                                             const std::string &ratioText,
                                             R84S04aMode mode) {
    S04aStatus st;
    if (trimAscii(ratioText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }
    int ratio = 0;
    if (mode == R84S04aMode::SafeHardwareWrite) {
        if (!parseStrictInt(ratioText, ratio) || ratio < 0 || ratio > 255) {
            st.error = -EINVAL;
            return st;
        }
    } else {
        ratio = static_cast<int>(boardQtEditNumber(ratioText, false));
    }

    // Q05 CRITICAL FIX: original ELF emits 0x610 / 0x611 WITHOUT bit 31 (0x80000000 RUN_BUSY)!
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    const std::uint32_t runBusyMask = (mode == R84S04aMode::SafeHardwareWrite) ? 0x80000000u : 0u;
    if (runBusyMask == 0u) st.addQuirk("Q05");

    R8OcmbMailbox mb(bus, maxOcmbPolls_);
    const OcmbResult rd = mb.transact(0u, runBusyMask | 0x610u, 0u, true, false);
    if (rd.error != 0) { st.error = rd.error; return st; }

    const std::uint32_t next = (rd.data & ~0xffu) | static_cast<std::uint32_t>(ratio & 0xff);
    const OcmbResult wr = mb.transact(0u, runBusyMask | 0x611u, next, true, false);
    if (wr.error != 0) { st.error = wr.error; return st; }

    st.opsLog.push_back(runBusyMask != 0u ? "memss_ocmb=0x80000610_0x80000611"
                                          : "memss_ocmb=0x00000610_0x00000611_q05");
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    return st;
}

S04aStatus IntelCtl3Controller::onApplyNgu(R8LowLevelBus &bus,
                                           const std::string &ratioText,
                                           R84S04aMode mode) {
    S04aStatus st;
    if (trimAscii(ratioText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }
    int ratio = 0;
    if (mode == R84S04aMode::SafeHardwareWrite) {
        if (!parseStrictInt(ratioText, ratio)) { st.error = -EINVAL; return st; }
    } else {
        ratio = static_cast<int>(static_cast<std::uint32_t>(boardQtEditNumber(ratioText, false)));
    }

    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    const SetNguResult r = setNguRatio(bus, false, mchbarBase_, ratio, mode, maxOcmbPolls_);
    if (r.q10NegativeWrapWitnessed || r.q10BaseOmissionWitnessed) st.addQuirk("Q10");
    if (r.error != 0) { st.error = r.error; return st; }

    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    return st;
}

S04aStatus IntelCtl3Controller::onPushButton20NoOp() const {
    S04aStatus st;
    st.opsLog.push_back("intel_ctl3_pb20=noop");
    return st;
}

S04aStatus IntelCtl3Controller::onSaveProfile(R8ProfileStore &store,
                                              const std::string &path,
                                              const IntelCtl3CsvProfile &profile) {
    S04aStatus st;
    if (path.empty()) { st.error = -EINVAL; return st; }
    const std::string csv = serializeIntelCtl3CsvProfile(profile);
    const std::vector<std::uint8_t> bytes(csv.begin(), csv.end());
    st.error = store.writeBytes(path, bytes);
    return st;
}

S04aStatus IntelCtl3Controller::onLoadProfile(R8LowLevelBus &bus,
                                              R8ProfileStore &store,
                                              const std::string &path,
                                              IntelCtl3CsvProfile &loadedOut,
                                              R84S04aMode mode) {
    S04aStatus st;
    loadedOut = IntelCtl3CsvProfile{};
    if (path.empty()) { st.error = -EINVAL; return st; }
    std::vector<std::uint8_t> bytes;
    int rc = store.readBytes(path, bytes);
    if (rc != 0) { st.error = rc; return st; }

    const std::string csv(bytes.begin(), bytes.end());
    rc = parseIntelCtl3CsvProfile(csv, loadedOut);
    if (rc != 0) { st.error = rc; return st; }

    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    // Apply per-core granular minus
    for (std::size_t i = 0u; i < loadedOut.perCoreGranularMinusMhz.size(); ++i) {
        if (loadedOut.perCoreGranularMinusMhz[i] > 0.0) {
            const GranularMinusResult gr = setGranularFrequencyMinus(
                bus, topo_, static_cast<unsigned>(i),
                loadedOut.perCoreGranularMinusMhz[i], false, mode, maxOcmbPolls_);
            if (gr.error != 0) { st.error = gr.error; return st; }
        }
    }

    // Apply 7 VLimits
    std::array<std::uint32_t, 7> vlim{};
    for (std::size_t i = 0u; i < 7u; ++i) {
        vlim[i] = static_cast<std::uint32_t>(clampDouble(loadedOut.vLimitsMv[i], 0.0, 3000.0));
    }
    const S04aStatus vSt = onApplyVLimits(bus, vlim);
    if (vSt.error != 0) { st.error = vSt.error; return st; }

    // Apply sub-domains 0x411/0x511/0x611/0x711/0x811 (Q05 RUN_BUSY bit 31 fix!)
    // Non-destructive RMW: when only [7:0] is populated (no saved [31:8]), RMW live OCMB GET so
    // VID/offset bits [31:8] are NEVER wiped to 0; when full 32-bit dword is saved, write verbatim!
    static const std::array<std::uint32_t, 5> kSubGetCmds{{0x410u, 0x510u, 0x610u, 0x710u, 0x810u}};
    static const std::array<std::uint32_t, 5> kSubSetCmds{{0x411u, 0x511u, 0x611u, 0x711u, 0x811u}};
    const std::uint32_t runBusyMask = (mode == R84S04aMode::SafeHardwareWrite) ? 0x80000000u : 0u;
    if (runBusyMask == 0u) st.addQuirk("Q05");
    R8OcmbMailbox mb(bus, maxOcmbPolls_);
    for (std::size_t i = 0u; i < 5u; ++i) {
        const std::uint32_t savedWord = loadedOut.subDomainOcmbDwords[i];
        if (savedWord == 0u) continue;
        std::uint32_t payload = savedWord;
        if ((savedWord & 0xffffff00u) == 0u) {
            const OcmbResult rd = mb.transact(0u, runBusyMask | kSubGetCmds[i], 0u, true, false);
            if (rd.error != 0) { st.error = rd.error; return st; }
            payload = (rd.data & 0xffffff00u) | (savedWord & 0xffu);
        }
        const OcmbResult r = mb.transact(0u, runBusyMask | kSubSetCmds[i], payload, true, false);
        if (r.error != 0) { st.error = r.error; return st; }
    }

    // Apply Ring (0x80000211) & TVB/DownBin (0x80000019) non-destructively when saved
    if (loadedOut.ringOcmb210Dword != 0u) {
        std::uint32_t payload = loadedOut.ringOcmb210Dword;
        if ((payload & 0xffffff00u) == 0u) {
            const OcmbResult rd = mb.transact(0u, 0x80000210u, 0u, true, false);
            if (rd.error != 0) { st.error = rd.error; return st; }
            payload = (rd.data & 0xffffff00u) | (payload & 0xffu);
        }
        const OcmbResult r = mb.transact(0u, 0x80000211u, payload, true, false);
        if (r.error != 0) { st.error = r.error; return st; }
    }
    if (loadedOut.tvbOcmb018Dword != 0u) {
        const OcmbResult r = mb.transact(0u, 0x80000019u, loadedOut.tvbOcmb018Dword, true, false);
        if (r.error != 0) { st.error = r.error; return st; }
    }

    // Apply OCTVB_ARL (set_trl2 + set_percore2)
    OctvbArl octvb;
    rc = octvb.setTrl2(bus, loadedOut.octvbArl, maxOcmbPolls_);
    if (rc != 0) { st.error = rc; return st; }
    rc = octvb.setPercore2(bus, loadedOut.octvbArl, maxOcmbPolls_);
    if (rc != 0) { st.error = rc; return st; }

    st.opsLog.push_back("load_profile_arl=applied_octvb_arl");
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

// ============================================================================
// 6.3 Group C -- intel_ctl5 (Granite Rapids-SP, 180 Settings, 0x7aa Binary .pro)
// ============================================================================

const std::vector<const char *> &intelCtl5VoltageDomains() {
    static const std::vector<const char *> kDomains = {
        "0 IA Core [CU0/1/2]",
        "1 GT",
        "2 Ring [CU0/1/2]",
        "3 GT Media",
        "4 VCC_CFN",
        "5 VCCIO",
        "6 VCCMDFIA",
        "7 VCC_HDC",
        "8 VCC_DDRD",
        "9 VCC_INF"
    };
    return kDomains;
}

const std::vector<IntelCtl5SettingEntry> &intelCtl5Domain2Catalog() {
    // Complete 192-entry (0x00..0xbf) GNR-SP domain_2 catalog extracted verbatim from
    // octool-linux/octool intel_ctl5::C1 (0x5f5a00) and intel_ctl5::on_pushButton_4_clicked (0x603090).
    using T = GnrSettingTransport;
    using G = GnrTpmiGroup;
    static const std::vector<IntelCtl5SettingEntry> kCatalog = {
        // 0..18 (0x00..0x12): 19 Base settings
        {0u,   "PL1", T::Msr, 0x610u, 0u, 14u, G::None},
        {1u,   "PL2", T::Msr, 0x610u, 32u, 46u, G::None},
        {2u,   "TAU", T::Msr, 0x610u, 49u, 55u, G::None},
        {3u,   "ICCMAX", T::Ocmb, 0x80000016u, 0u, 9u, G::None},
        {4u,   "ICCMAX Unlimit", T::Ocmb, 0x80000016u, 31u, 31u, G::None},
        {5u,   "OCMB Max Core Ratio", T::Ocmb, 0x80000010u, 0u, 7u, G::None},
        {6u,   "OCMB Max Per Core Ratio", T::Ocmb, 0x8000001cu, 0u, 7u, G::None},
        {7u,   "OCMB Max Ring Ratio", T::Ocmb, 0x80000210u, 0u, 7u, G::None},
        {8u,   "OCMB Max Atom Ratio", T::Ocmb, 0x80000510u, 0u, 7u, G::None},
        {9u,   "Min Ring Ratio", T::Msr, 0x620u, 8u, 15u, G::None},
        {10u,  "Max Ring Ratio", T::Msr, 0x620u, 0u, 7u, G::None},
        {11u,  "OS Max Ratio", T::Msr, 0x199u, 8u, 15u, G::None},
        {12u,  "HWP Min Ratio", T::Msr, 0x774u, 0u, 7u, G::None},
        {13u,  "HWP Max Ratio", T::Msr, 0x774u, 8u, 15u, G::None},
        {14u,  "BCLK Aware", T::Ocmb, 0x80000014u, 2u, 2u, G::None},
        {15u,  "Disable Ring DownBin", T::Ocmb, 0x80000018u, 1u, 1u, G::None},
        {16u,  "Disable TVB Clipping", T::Ocmb, 0x80000018u, 3u, 3u, G::None},
        {17u,  "Disable TVB V Opt", T::Ocmb, 0x80000018u, 4u, 4u, G::None},
        {18u,  "Disable TVB Vmax Stress", T::Ocmb, 0x80000018u, 5u, 5u, G::None},
        // 19..28 (0x13..0x1c): 10 MAXIMUS FIVR / POWER_CTL / HWP helper settings
        {19u,  "FIVR Spread", T::Ocmb, 0x8000001au, 0u, 7u, G::None},
        {20u,  "FIVR FSW", T::Ocmb, 0x8000001au, 8u, 15u, G::None},
        {21u,  "IVR Faults Dis", T::Ocmb, 0x80000014u, 0u, 0u, G::None},
        {22u,  "IVR Eff Dis", T::Ocmb, 0x80000014u, 1u, 1u, G::None},
        {23u,  "PWR_PERF_PLTFRM_OVR", T::Msr, 0x1fcu, 18u, 18u, G::None},
        {24u,  "EE_TURBO_DIS", T::Msr, 0x1fcu, 19u, 19u, G::None},
        {25u,  "RTH_DIS", T::Msr, 0x1fcu, 20u, 20u, G::None},
        {26u,  "VR_THERM_ALERT_DIS", T::Msr, 0x1fcu, 22u, 22u, G::None},
        {27u,  "DIS_RING_EE", T::Msr, 0x1fcu, 23u, 23u, G::None},
        {28u,  "HW_Guide_Sch", T::Msr, 0x1fcu, 30u, 30u, G::None},
        // 29..34 (iVar34 0..5): PCI 0x178 / 0x17c PKG_PWR_LIM
        {29u,  "PKG_CLMP_LIM_2", T::PciConfig32, 0x17cu, 16u, 16u, G::None},
        {30u,  "PKG_PWR_LIM_2_EN", T::PciConfig32, 0x17cu, 15u, 15u, G::None},
        {31u,  "PKG_PWR_LIM_2", T::PciConfig32, 0x17cu, 0u, 14u, G::None},
        {32u,  "PKG_CLMP_LIM_1", T::PciConfig32, 0x178u, 16u, 16u, G::None},
        {33u,  "PKG_PWR_LIM_1_EN", T::PciConfig32, 0x178u, 15u, 15u, G::None},
        {34u,  "PKG_PWR_LIM_1", T::PciConfig32, 0x178u, 0u, 14u, G::None},
        // 35..38 (iVar34 6..9): PCI 0x268 DYNAMIC_PERF_POWER_CTL
        {35u,  "DYNAMIC_PERF_POWER_CTL2_EN", T::PciConfig32, 0x268u, 17u, 17u, G::None},
        {36u,  "DYNAMIC_PERF_POWER_CTL1_EN", T::PciConfig32, 0x268u, 16u, 16u, G::None},
        {37u,  "DYNAMIC_PERF_POWER_CTL2", T::PciConfig32, 0x268u, 18u, 31u, G::None},
        {38u,  "DYNAMIC_PERF_POWER_CTL1", T::PciConfig32, 0x268u, 0u, 7u, G::None},
        // 39..49 (iVar34 10..20): PCI 0x270 IO_BW / KTI
        {39u,  "IO_BW_PLIMIT_OVRD_ENABLE", T::PciConfig32, 0x270u, 31u, 31u, G::None},
        {40u,  "KTI_THRESH_2", T::PciConfig32, 0x270u, 27u, 29u, G::None},
        {41u,  "KTI_FLOOR_2", T::PciConfig32, 0x270u, 24u, 26u, G::None},
        {42u,  "KTI_THRESH_1", T::PciConfig32, 0x270u, 21u, 23u, G::None},
        {43u,  "KTI_FLOOR_1", T::PciConfig32, 0x270u, 18u, 20u, G::None},
        {44u,  "IO_THRESH_3", T::PciConfig32, 0x270u, 15u, 17u, G::None},
        {45u,  "IO_FLOOR_3", T::PciConfig32, 0x270u, 12u, 14u, G::None},
        {46u,  "IO_THRESH_2", T::PciConfig32, 0x270u, 9u, 11u, G::None},
        {47u,  "IO_FLOOR_2", T::PciConfig32, 0x270u, 6u, 8u, G::None},
        {48u,  "IO_THRESH_1", T::PciConfig32, 0x270u, 3u, 5u, G::None},
        {49u,  "IO_FLOOR_1", T::PciConfig32, 0x270u, 0u, 2u, G::None},
        // 50..53 (iVar34 21..24): PCI 0x278 / 0x27c DRAM_PP_PWR_LIM
        {50u,  "DRAM_PP_PWR_LIM_LOCK", T::PciConfig32, 0x27cu, 31u, 31u, G::None},
        {51u,  "DRAM_CTRL_TIME_WIN", T::PciConfig32, 0x278u, 17u, 21u, G::None},
        {52u,  "DRAM_PWR_LIM_CTRL_EN", T::PciConfig32, 0x278u, 15u, 15u, G::None},
        {53u,  "DRAM_PP_PWR_LIM", T::PciConfig32, 0x278u, 0u, 14u, G::None},
        // 54..57 (iVar34 25..28): PCI 0x294 PCT / OC
        {54u,  "PCT_ENABLE", T::PciConfig32, 0x294u, 29u, 29u, G::None},
        {55u,  "OC_ENABLED", T::PciConfig32, 0x294u, 28u, 28u, G::None},
        {56u,  "VOLTAGE_OVERCLOCK_DIS", T::PciConfig32, 0x294u, 27u, 27u, G::None},
        {57u,  "Energy_Eff_Turbo_ENABLE", T::PciConfig32, 0x294u, 26u, 26u, G::None},
        // 58..66 (iVar34 29..37): PCI 0x308 / 0x30c PLATFORM_RAPL_LIMIT_CFG
        {58u,  "PLATFORM_RAPL_LIMIT_CFG_PLT_PWR_LIM_LOCK", T::PciConfig32, 0x30cu, 31u, 31u, G::None},
        {59u,  "PLATFORM_RAPL_LIMIT_CFG_PTW2", T::PciConfig32, 0x30cu, 17u, 23u, G::None},
        {60u,  "PLATFORM_RAPL_LIMIT_CFG_PLT_CLMP_LIM_2", T::PciConfig32, 0x30cu, 16u, 16u, G::None},
        {61u,  "PLATFORM_RAPL_LIMIT_CFG_PPL2_EN", T::PciConfig32, 0x30cu, 15u, 15u, G::None},
        {62u,  "PLATFORM_RAPL_LIMIT_CFG_PPL2", T::PciConfig32, 0x30cu, 0u, 14u, G::None},
        {63u,  "PLATFORM_RAPL_LIMIT_CFG_PTW1", T::PciConfig32, 0x308u, 17u, 23u, G::None},
        {64u,  "PLATFORM_RAPL_LIMIT_CFG_PLT_CLMP_LIM_1", T::PciConfig32, 0x308u, 16u, 16u, G::None},
        {65u,  "PLATFORM_RAPL_LIMIT_CFG_PPL1_EN", T::PciConfig32, 0x308u, 15u, 15u, G::None},
        {66u,  "PLATFORM_RAPL_LIMIT_CFG_PPL1", T::PciConfig32, 0x308u, 0u, 14u, G::None},
        // 67..71 (iVar34 38..42): PCI 0x310 / 0x314 PLATFORM_POWER_INFO_CFG
        {67u,  "PLATFORM_POWER_INFO_CFG_PLT_PWR_INFO_LOCK", T::PciConfig32, 0x314u, 31u, 31u, G::None},
        {68u,  "PLATFORM_POWER_INFO_CFG_MAX_TIME_WINDOW", T::PciConfig32, 0x314u, 16u, 22u, G::None},
        {69u,  "PLATFORM_POWER_INFO_CFG_MAX_PPL2_VALUE", T::PciConfig32, 0x314u, 0u, 16u, G::None},
        {70u,  "PLATFORM_POWER_INFO_CFG_MIN_PPL1_VALUE", T::PciConfig32, 0x310u, 16u, 30u, G::None},
        {71u,  "PLATFORM_POWER_INFO_CFG_MAX_PPL1_VALUE", T::PciConfig32, 0x310u, 0u, 16u, G::None},
        // 72 (iVar34 43): PCI 0x43c
        {72u,  "PWR_LIMIT_MISC_INFO_CFG_PBM_MINIMAL_TAU_ALLOWED", T::PciConfig32, 0x43cu, 15u, 21u, G::None},
        // 73..75 (iVar34 44..46): PCI 0x4e0 THERMTRIP_CONFIG_CFG
        {73u,  "THERMTRIP_CONFIG_CFG_MEMTRIP1_TO_XXMEMTRIP_N_EN", T::PciConfig32, 0x4e0u, 7u, 7u, G::None},
        {74u,  "THERMTRIP_CONFIG_CFG_MEMTRIP0_TO_XXMEMTRIP_N_EN", T::PciConfig32, 0x4e0u, 6u, 6u, G::None},
        {75u,  "THERMTRIP_CONFIG_CFG_memtrip_0_to_xxTHERMTRIP_N_en", T::PciConfig32, 0x4e0u, 4u, 4u, G::None},
        // 76..80 (iVar34 47..51): PCI 0x520 MH_MAINCTL_CFG
        {76u,  "MH_MAINCTL_CFG_UNIDIR_MEMHOT_IN_TO_MEMHOT1_EN", T::PciConfig32, 0x520u, 28u, 28u, G::None},
        {77u,  "MH_MAINCTL_CFG_UNIDIR_MEMHOT_IN_TO_MEMHOT0_EN", T::PciConfig32, 0x520u, 27u, 27u, G::None},
        {78u,  "MH_MAINCTL_CFG_UNIDIR_MEMHOT_IN_EN", T::PciConfig32, 0x520u, 26u, 26u, G::None},
        {79u,  "MH_MAINCTL_CFG_UNIDIR_MEMHOT1_TO_MEMHOT_OUT_EN", T::PciConfig32, 0x520u, 25u, 25u, G::None},
        {80u,  "MH_MAINCTL_CFG_UNIDIR_MEMHOT0_TO_MEMHOT_OUT_EN", T::PciConfig32, 0x520u, 24u, 24u, G::None},
        // 81..85 (iVar34 52..56): PCI 0x550 / 0x554 DRAM_POWER_INFO_CFG
        {81u,  "DRAM_POWER_INFO_CFG_LOCK", T::PciConfig32, 0x554u, 31u, 31u, G::None},
        {82u,  "DRAM_POWER_INFO_CFG_DRAM_MAX_WIN", T::PciConfig32, 0x554u, 16u, 22u, G::None},
        {83u,  "DRAM_POWER_INFO_CFG_DRAM_MAX_PWR", T::PciConfig32, 0x554u, 0u, 14u, G::None},
        {84u,  "DRAM_POWER_INFO_CFG_DRAM_MIN_PWR", T::PciConfig32, 0x550u, 16u, 30u, G::None},
        {85u,  "DRAM_POWER_INFO_CFG_DRAM_TDP", T::PciConfig32, 0x550u, 0u, 14u, G::None},
        // 86..88 (iVar34 57..59): PCI 0x110 / 0x114 PKG_POWER_SKU
        {86u,  "PKG_MAX_WIN", T::PciConfig32, 0x114u, 16u, 22u, G::None},
        {87u,  "PKG_MAX_PWR", T::PciConfig32, 0x114u, 0u, 14u, G::None},
        {88u,  "PKG_TDP", T::PciConfig32, 0x110u, 0u, 14u, G::None},
        // 89..97 (iVar34 60..68): PCI 0x178 / 0x17c PKG_PWR_LIM (full 9-field set)
        {89u,  "PKG_PWR_LIM_LOCK", T::PciConfig32, 0x17cu, 31u, 31u, G::None},
        {90u,  "PKG_PWR_LIM_2_TIME", T::PciConfig32, 0x17cu, 17u, 21u, G::None},
        {91u,  "PKG_CLMP_LIM_2", T::PciConfig32, 0x17cu, 16u, 16u, G::None},
        {92u,  "PKG_PWR_LIM_2_EN", T::PciConfig32, 0x17cu, 15u, 15u, G::None},
        {93u,  "PKG_PWR_LIM_2", T::PciConfig32, 0x17cu, 0u, 14u, G::None},
        {94u,  "PKG_PWR_LIM_1_TIME", T::PciConfig32, 0x178u, 17u, 21u, G::None},
        {95u,  "PKG_CLMP_LIM_1", T::PciConfig32, 0x178u, 16u, 16u, G::None},
        {96u,  "PKG_PWR_LIM_1_EN", T::PciConfig32, 0x178u, 15u, 15u, G::None},
        {97u,  "PKG_PWR_LIM_1", T::PciConfig32, 0x178u, 0u, 14u, G::None},
        // 98..113 (iVar34 69..84): 16 POWER_CTL_* (MSR 0x1fc, exact bits from ELF 0x603090)
        {98u,  "POWER_CTL_PCH_NEG_DISABLE", T::Msr, 0x1fcu, 36u, 36u, G::None},
        {99u,  "POWER_CTL_LTR_IIO_DISABLE", T::Msr, 0x1fcu, 35u, 35u, G::None},
        {100u, "POWER_CTL_PWR_PERF_TUNING_CFG_MODE", T::Msr, 0x1fcu, 34u, 34u, G::None},
        {101u, "POWER_CTL_PWR_PERF_TUNING_ENABLE_DYN_SWITCHING", T::Msr, 0x1fcu, 33u, 33u, G::None},
        {102u, "POWER_CTL_CSTATE_PREWAKE_DISABLE", T::Msr, 0x1fcu, 30u, 30u, G::None},
        {103u, "POWER_CTL_DISABLE_AUTONOMOUS", T::Msr, 0x1fcu, 28u, 28u, G::None},
        {104u, "POWER_CTL_DISABLE_OOK", T::Msr, 0x1fcu, 27u, 27u, G::None},
        {105u, "POWER_CTL_DISABLE_SA_OPTIMIZATION", T::Msr, 0x1fcu, 26u, 26u, G::None},
        {106u, "POWER_CTL_DISABLE_RING_EE", T::Msr, 0x1fcu, 25u, 25u, G::None},
        {107u, "POWER_CTL_VR_THERM_ALERT_DISABLE", T::Msr, 0x1fcu, 24u, 24u, G::None},
        {108u, "POWER_CTL_VR_THERM_ALERT_DISABLE_LOCK", T::Msr, 0x1fcu, 23u, 23u, G::None},
        {109u, "POWER_CTL_RTH_DISABLE", T::Msr, 0x1fcu, 20u, 20u, G::None},
        {110u, "POWER_CTL_EE_TURBO_DISABLE", T::Msr, 0x1fcu, 19u, 19u, G::None},
        {111u, "POWER_CTL_PWR_PERF_PLTFRM_OVR", T::Msr, 0x1fcu, 18u, 18u, G::None},
        {112u, "POWER_CTL_SAPM_IMC_C2_POLICY", T::Msr, 0x1fcu, 2u, 2u, G::None},
        {113u, "POWER_CTL_C1E_ENABLE", T::Msr, 0x1fcu, 1u, 1u, G::None},
        // 114..123 (iVar34 85..94): 10 VR_MISC_CONFIG_* (MSR 0x603)
        {114u, "VR_MISC_CONFIG_MIN_VID", T::Msr, 0x603u, 0u, 7u, G::None},
        {115u, "VR_MISC_CONFIG_LEAK_LOAD_LINE_R", T::Msr, 0x603u, 8u, 15u, G::None},
        {116u, "VR_MISC_CONFIG_IDLE_LOAD_LINE_R", T::Msr, 0x603u, 16u, 23u, G::None},
        {117u, "VR_MISC_CONFIG_DYNAMIC_LOAD_LINE_R", T::Msr, 0x603u, 24u, 31u, G::None},
        {118u, "VR_MISC_CONFIG_SLOW_SLEW_RATE_CONFIG", T::Msr, 0x603u, 32u, 33u, G::None},
        {119u, "VR_MISC_CONFIG_IDLE_ENTRY_DECAY_ENABLE", T::Msr, 0x603u, 34u, 34u, G::None},
        {120u, "VR_MISC_CONFIG_IDLE_ENTRY_RAMP_RATE", T::Msr, 0x603u, 35u, 38u, G::None},
        {121u, "VR_MISC_CONFIG_IDLE_EXIT_RAMP_RATE", T::Msr, 0x603u, 39u, 42u, G::None},
        {122u, "VR_MISC_CONFIG_IOUT_SLOPE", T::Msr, 0x603u, 43u, 52u, G::None},
        {123u, "VR_MISC_CONFIG_IOUT_OFFSET", T::Msr, 0x603u, 53u, 60u, G::None},
        // 124..133 (iVar34 95..104): 10 TPMI UFS_* (64-bit MMIO at ufsBase + dieOff + 0x08/0x10/0x18)
        {124u, "UFS_THROTTLE_MODE", T::Mmio64, 0x08u, 0u, 1u, G::Ufs},
        {125u, "UFS_EFFICIENCY_LATENCY_CTRL_RATIO", T::Mmio64, 0x08u, 8u, 14u, G::Ufs},
        {126u, "UFS_EFFICIENCY_LATENCY_CTRL_LOW_THRESHOLD", T::Mmio64, 0x08u, 16u, 22u, G::Ufs},
        {127u, "UFS_EFFICIENCY_LATENCY_CTRL_HIGH_THRESHOLD_ENABLE", T::Mmio64, 0x08u, 23u, 23u, G::Ufs},
        {128u, "UFS_EFFICIENCY_LATENCY_CTRL_HIGH_THRESHOLD", T::Mmio64, 0x08u, 24u, 30u, G::Ufs},
        {129u, "UFS_SLOPE_1", T::Mmio64, 0x10u, 0u, 7u, G::Ufs},
        {130u, "UFS_BASE_1", T::Mmio64, 0x10u, 8u, 15u, G::Ufs},
        {131u, "UFS_SLOPE_2", T::Mmio64, 0x18u, 0u, 7u, G::Ufs},
        {132u, "UFS_BASE_2", T::Mmio64, 0x18u, 8u, 15u, G::Ufs},
        {133u, "UFS_UTILIZATION_THRESHOLD", T::Mmio64, 0x18u, 16u, 23u, G::Ufs},
        // 134..149 (iVar34 105..120): 16 TPMI SOCKET_RAPL_* (raplBase + 0x10/0x18/0x28/0x48)
        {134u, "SOCKET_RAPL_PL1_PWR_LIM", T::Mmio64, 0x10u, 0u, 17u, G::Rapl},
        {135u, "SOCKET_RAPL_PL1_TIME_WINDOW", T::Mmio64, 0x10u, 18u, 24u, G::Rapl},
        {136u, "SOCKET_RAPL_PL1_PWR_LIM_EN", T::Mmio64, 0x10u, 62u, 62u, G::Rapl},
        {137u, "SOCKET_RAPL_PL1_LOCK", T::Mmio64, 0x10u, 63u, 63u, G::Rapl},
        {138u, "SOCKET_RAPL_PL2_PWR_LIM", T::Mmio64, 0x18u, 0u, 17u, G::Rapl},
        {139u, "SOCKET_RAPL_PL2_TIME_WINDOW", T::Mmio64, 0x18u, 18u, 24u, G::Rapl},
        {140u, "SOCKET_RAPL_PL2_PWR_LIM_EN", T::Mmio64, 0x18u, 62u, 62u, G::Rapl},
        {141u, "SOCKET_RAPL_PL2_LOCK", T::Mmio64, 0x18u, 63u, 63u, G::Rapl},
        {142u, "SOCKET_RAPL_PWR_LIM", T::Mmio64, 0x28u, 0u, 17u, G::Rapl},
        {143u, "SOCKET_RAPL_PWR_LIM_EN", T::Mmio64, 0x28u, 62u, 62u, G::Rapl},
        {144u, "SOCKET_RAPL_LOCK", T::Mmio64, 0x28u, 63u, 63u, G::Rapl},
        {145u, "SOCKET_RAPL_PL_MAX_PL1", T::Mmio64, 0x48u, 0u, 17u, G::Rapl},
        {146u, "SOCKET_RAPL_PL_MIN_PL", T::Mmio64, 0x48u, 18u, 35u, G::Rapl},
        {147u, "SOCKET_RAPL_PL_MAX_PL2", T::Mmio64, 0x48u, 36u, 53u, G::Rapl},
        {148u, "SOCKET_RAPL_PL_MAX_TW", T::Mmio64, 0x48u, 54u, 60u, G::Rapl},
        {149u, "SOCKET_RAPL_PL_LOCK", T::Mmio64, 0x48u, 63u, 63u, G::Rapl},
        // 150..158 (iVar34 121..129): 9 TPMI DRAM_RAPL_* (raplBase + 0x90 / 0xc8)
        {150u, "DRAM_RAPL_PL1_PWR_LIM", T::Mmio64, 0x90u, 0u, 17u, G::Rapl},
        {151u, "DRAM_RAPL_PL1_TIME_WINDOW", T::Mmio64, 0x90u, 18u, 24u, G::Rapl},
        {152u, "DRAM_RAPL_PL1_PWR_LIM_EN", T::Mmio64, 0x90u, 62u, 62u, G::Rapl},
        {153u, "DRAM_RAPL_PL1_LOCK", T::Mmio64, 0x90u, 63u, 63u, G::Rapl},
        {154u, "DRAM_RAPL_PL1_TDP", T::Mmio64, 0xc8u, 0u, 17u, G::Rapl},
        {155u, "DRAM_RAPL_PL1_MIN_PWR", T::Mmio64, 0xc8u, 18u, 35u, G::Rapl},
        {156u, "DRAM_RAPL_PL1_MAX_PWR", T::Mmio64, 0xc8u, 36u, 53u, G::Rapl},
        {157u, "DRAM_RAPL_PL1_MAX_TW", T::Mmio64, 0xc8u, 54u, 60u, G::Rapl},
        {158u, "DRAM_RAPL_PL1_LOCK", T::Mmio64, 0xc8u, 63u, 63u, G::Rapl},
        // 159..170 (iVar34 130..141): 12 TPMI PLATFORM_RAPL_* (raplBase + 0x110/0x118/0x148)
        {159u, "PLATFORM_RAPL_PL1_PWR_LIM", T::Mmio64, 0x110u, 0u, 17u, G::Rapl},
        {160u, "PLATFORM_RAPL_PL1_TIME_WINDOW", T::Mmio64, 0x110u, 18u, 24u, G::Rapl},
        {161u, "PLATFORM_RAPL_PL1_PWR_LIM_EN", T::Mmio64, 0x110u, 62u, 62u, G::Rapl},
        {162u, "PLATFORM_RAPL_PL1_LOCK", T::Mmio64, 0x110u, 63u, 63u, G::Rapl},
        {163u, "PLATFORM_RAPL_PL2_PWR_LIM", T::Mmio64, 0x118u, 0u, 17u, G::Rapl},
        {164u, "PLATFORM_RAPL_PL2_TIME_WINDOW", T::Mmio64, 0x118u, 18u, 24u, G::Rapl},
        {165u, "PLATFORM_RAPL_PL2_PWR_LIM_EN", T::Mmio64, 0x118u, 62u, 62u, G::Rapl},
        {166u, "PLATFORM_RAPL_PL2_LOCK", T::Mmio64, 0x118u, 63u, 63u, G::Rapl},
        {167u, "PLATFORM_RAPL_PL_MAX_PL1", T::Mmio64, 0x148u, 0u, 17u, G::Rapl},
        {168u, "PLATFORM_RAPL_PL_MIN_PL", T::Mmio64, 0x148u, 18u, 35u, G::Rapl},
        {169u, "PLATFORM_RAPL_PL_MAX_TW", T::Mmio64, 0x148u, 54u, 60u, G::Rapl},
        {170u, "PLATFORM_RAPL_PL_LOCK", T::Mmio64, 0x148u, 63u, 63u, G::Rapl},
        // 171..174 (iVar34 142..145): 4 TPMI PMAX_* (pmaxBase + dieOff + 0x08, dies 0..1)
        {171u, "PMAX_VTRIP_0_OFFSET", T::Mmio64, 0x08u, 0u, 6u, G::Pmax},
        {172u, "PMAX_GPIO_TRANSMITTER_ENABLE", T::Mmio64, 0x08u, 8u, 8u, G::Pmax},
        {173u, "PMAX_GPIO_TRIGGER_ENABLE", T::Mmio64, 0x08u, 9u, 9u, G::Pmax},
        {174u, "PMAX_DISABLE_MASK", T::Mmio64, 0x08u, 10u, 11u, G::Pmax},
        // 175..176 (iVar34 146..147): 2 TPMI PROCHOT_RESPONSE_* (prochotBase + 0x10)
        {175u, "PROCHOT_RESPONSE_POWER", T::Mmio64, 0x10u, 0u, 14u, G::Prochot},
        {176u, "PROCHOT_RESPONSE_LOCK", T::Mmio64, 0x10u, 63u, 63u, G::Prochot},
        // 177..191 (iVar34 148..162): 15 TPMI SST_CP_* / SST_CLOS_CONFIG_0..3_* (sstBase + dieOff + 0x08..0x30)
        {177u, "SST_CP_ENABLE", T::Mmio64, 0x08u, 0u, 0u, G::Sst},
        {178u, "SST_CP_PRIORITY_TYPE", T::Mmio64, 0x08u, 1u, 1u, G::Sst},
        {179u, "SST_CP_RESET_EXCURSION_TO_MIN", T::Mmio64, 0x08u, 2u, 5u, G::Sst},
        {180u, "SST_CLOS_CONFIG_0 PROPORTIONAL_PRIORITY", T::Mmio64, 0x18u, 4u, 7u, G::Sst},
        {181u, "SST_CLOS_CONFIG_0 MIN", T::Mmio64, 0x18u, 8u, 15u, G::Sst},
        {182u, "SST_CLOS_CONFIG_0 MAX", T::Mmio64, 0x18u, 16u, 23u, G::Sst},
        {183u, "SST_CLOS_CONFIG_1 PROPORTIONAL_PRIORITY", T::Mmio64, 0x20u, 4u, 7u, G::Sst},
        {184u, "SST_CLOS_CONFIG_1 MIN", T::Mmio64, 0x20u, 8u, 15u, G::Sst},
        {185u, "SST_CLOS_CONFIG_1 MAX", T::Mmio64, 0x20u, 16u, 23u, G::Sst},
        {186u, "SST_CLOS_CONFIG_2 PROPORTIONAL_PRIORITY", T::Mmio64, 0x28u, 4u, 7u, G::Sst},
        {187u, "SST_CLOS_CONFIG_2 MIN", T::Mmio64, 0x28u, 8u, 15u, G::Sst},
        {188u, "SST_CLOS_CONFIG_2 MAX", T::Mmio64, 0x28u, 16u, 23u, G::Sst},
        {189u, "SST_CLOS_CONFIG_3 PROPORTIONAL_PRIORITY", T::Mmio64, 0x30u, 4u, 7u, G::Sst},
        {190u, "SST_CLOS_CONFIG_3 MIN", T::Mmio64, 0x30u, 8u, 15u, G::Sst},
        {191u, "SST_CLOS_CONFIG_3 MAX", T::Mmio64, 0x30u, 16u, 23u, G::Sst}
    };
    return kCatalog;
}

std::vector<std::uint8_t> serializeIntelCtl5Profile(const IntelCtl5BinaryProfile &p) {
    std::vector<std::uint8_t> buf(kIntelCtl5ProfileBytes, 0u);
    writeLeFloat(buf, 0x0000u, p.cpuBclkMhz);
    writeLeFloat(buf, 0x0004u, p.socBclkMhz);
    buf[0x0008u] = p.flags;
    for (std::size_t i = 0u; i < kMaxProfileCores; ++i) {
        buf[0x0010u + i] = p.perCoreRatios[i];
        writeLe16(buf, 0x0090u + i * 2u, p.perCoreVoltagesMv[i]);
    }
    for (std::size_t i = 0u; i < 8u; ++i) {
        buf[0x0190u + i] = p.trlRatios[i];
        buf[0x0198u + i] = p.trlCounts[i];
    }
    writeLe32(buf, 0x01a0u, p.ocmbDomain210);
    writeLe32(buf, 0x01a4u, p.ocmbDomain410);
    writeLe32(buf, 0x01a8u, p.ocmbDomain710);
    writeLe32(buf, 0x01acu, p.ocmbDomain810);
    writeLe32(buf, 0x01b0u, p.ocmbDomain910);
    writeLe32(buf, 0x01b4u, p.ocmb0018);
    for (std::size_t pt = 0u; pt < kMaxVfPointsPerCore; ++pt) {
        writeLe16(buf, 0x01c0u + pt * 2u, static_cast<std::uint16_t>(p.coreVfOffsets[pt]));
        writeLe16(buf, 0x01e0u + pt * 2u, static_cast<std::uint16_t>(p.ringVfOffsets[pt]));
    }
    buf[0x0200u] = p.ufsCu0Min;
    buf[0x0201u] = p.ufsCu0Max;
    buf[0x0202u] = p.ufsCu1Min;
    buf[0x0203u] = p.ufsCu1Max;
    buf[0x0204u] = p.ufsCu2Min;
    buf[0x0205u] = p.ufsCu2Max;
    for (std::size_t i = 0u; i < 8u; ++i) {
        const std::size_t off = 0x0210u + i * 4u;
        buf[off] = static_cast<std::uint8_t>(p.octvb2Tuples[i].temp0C & 0xff);
        buf[off + 1u] = static_cast<std::uint8_t>(p.octvb2Tuples[i].ratio0 & 0xff);
        buf[off + 2u] = static_cast<std::uint8_t>(p.octvb2Tuples[i].temp1C & 0xff);
        buf[off + 3u] = static_cast<std::uint8_t>(p.octvb2Tuples[i].ratio1 & 0xff);
    }
    return buf;
}

ProfileDecodeResult deserializeIntelCtl5Profile(const std::vector<std::uint8_t> &bytes,
                                                IntelCtl5BinaryProfile &out,
                                                R84S04aMode mode) {
    ProfileDecodeResult res;
    res.actualBytes = bytes.size();
    res.expectedBytes = kIntelCtl5ProfileBytes;
    out = IntelCtl5BinaryProfile{};

    if (bytes.size() < kIntelCtl5ProfileBytes) {
        res.error = -EINVAL;
        res.undersizedRejected = true;
        res.dialogTitle = "Error";
        res.dialogBody = "File wrong size!";
        return res;
    }
    if (bytes.size() > kIntelCtl5ProfileBytes) {
        // Q18 CRITICAL GUARD: original intel_ctl5::PB12 checks only `size > 0x7a9`,
        // causing stack buffer overflow on files > 1962 bytes!
        if (mode == R84S04aMode::SafeHardwareWrite) {
            res.error = -EINVAL;
            res.oversizedRejected = true;
            res.dialogTitle = "Error";
            res.dialogBody = "File wrong size!";
            return res;
        }
        res.error = -EOVERFLOW;
        res.wouldOverflowStack = true;
        res.dialogTitle = "Error";
        res.dialogBody = "Q18 stack overflow prevented";
        return res;
    }

    out.cpuBclkMhz = readLeFloat(bytes, 0x0000u);
    out.socBclkMhz = readLeFloat(bytes, 0x0004u);
    out.flags = bytes[0x0008u];
    if (mode == R84S04aMode::SafeHardwareWrite &&
        (!std::isfinite(out.cpuBclkMhz) || !std::isfinite(out.socBclkMhz))) {
        out = IntelCtl5BinaryProfile{};
        res.error = -EINVAL;
        res.dialogTitle = "Error";
        res.dialogBody = "Invalid BCLK float in profile!";
        return res;
    }
    for (std::size_t i = 0u; i < kMaxProfileCores; ++i) {
        out.perCoreRatios[i] = bytes[0x0010u + i];
        out.perCoreVoltagesMv[i] = readLe16(bytes, 0x0090u + i * 2u);
    }
    for (std::size_t i = 0u; i < 8u; ++i) {
        out.trlRatios[i] = bytes[0x0190u + i];
        out.trlCounts[i] = bytes[0x0198u + i];
    }
    out.ocmbDomain210 = readLe32(bytes, 0x01a0u);
    out.ocmbDomain410 = readLe32(bytes, 0x01a4u);
    out.ocmbDomain710 = readLe32(bytes, 0x01a8u);
    out.ocmbDomain810 = readLe32(bytes, 0x01acu);
    out.ocmbDomain910 = readLe32(bytes, 0x01b0u);
    out.ocmb0018 = readLe32(bytes, 0x01b4u);
    for (std::size_t pt = 0u; pt < kMaxVfPointsPerCore; ++pt) {
        out.coreVfOffsets[pt] = static_cast<std::int16_t>(readLe16(bytes, 0x01c0u + pt * 2u));
        out.ringVfOffsets[pt] = static_cast<std::int16_t>(readLe16(bytes, 0x01e0u + pt * 2u));
    }
    out.ufsCu0Min = bytes[0x0200u];
    out.ufsCu0Max = bytes[0x0201u];
    out.ufsCu1Min = bytes[0x0202u];
    out.ufsCu1Max = bytes[0x0203u];
    out.ufsCu2Min = bytes[0x0204u];
    out.ufsCu2Max = bytes[0x0205u];
    for (std::size_t i = 0u; i < 8u; ++i) {
        const std::size_t off = 0x0210u + i * 4u;
        out.octvb2Tuples[i].temp0C = static_cast<int>(bytes[off]);
        out.octvb2Tuples[i].ratio0 = static_cast<int>(bytes[off + 1u]);
        out.octvb2Tuples[i].temp1C = static_cast<int>(bytes[off + 2u]);
        out.octvb2Tuples[i].ratio1 = static_cast<int>(bytes[off + 3u]);
    }
    return res;
}

IntelCtl5Controller::IntelCtl5Controller(const R8CoreTopology &topo,
                                         std::uint64_t tpmiMmioBase,
                                         unsigned maxOcmbPolls)
    : topo_(topo),
      tpmiMmioBase_(tpmiMmioBase),
      maxOcmbPolls_(maxOcmbPolls == 0u ? kDefaultOcmbMaxPolls : maxOcmbPolls) {
    tpmiLayout_.tpmiBarBase = tpmiMmioBase_;
    coresWidget_.initialize(topo_.physicalCores, 0, &topo_);
    left_.spLabel = "Overall SP: " + std::to_string(topo_.overallSp);
}

S04aStatus IntelCtl5Controller::onApplyVoltage(R8LowLevelBus &bus,
                                               unsigned domainIndex,
                                               IntelVoltageMode vmode,
                                               const std::string &voltageMvText,
                                               R84S04aMode mode) {
    // Exact ELF intel_ctl5::on_pushButton_clicked (0x600980):
    // GNR-SP domains 0..9 with tile physId << 13, exact truncation VID, bounded 0x04/0x12 retry,
    // and Ring UFS restore via TPMI UFS MMIO.
    S04aStatus st;
    if (domainIndex >= intelCtl5VoltageDomains().size()) {
        st.error = -EINVAL;
        return st;
    }
    if (trimAscii(voltageMvText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }

    double mv = 0.0;
    if (mode == R84S04aMode::SafeHardwareWrite) {
        if (!parseStrictDouble(voltageMvText, mv)) { st.error = -EINVAL; return st; }
        if (vmode == IntelVoltageMode::Offset) {
            const double steps = mv / kOcmbVidScaleMv;
            const double rounded = steps >= 0.0 ? std::floor(steps + 0.5) : std::ceil(steps - 0.5);
            if (rounded < -1024.0 || rounded > 1023.0) { st.error = -EINVAL; return st; }
        } else if (mv < 0.0 || mv > 4000.0) {
            st.error = -EINVAL;
            return st;
        }
    } else {
        const double rawMv = boardQtToDouble(voltageMvText);
        mv = std::isfinite(rawMv) ? rawMv : 0.0;
    }

    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    int rc = perCoreOverrideEnable(bus, maxOcmbPolls_);
    if (rc != 0) { st.error = rc; return st; }

    R8OcmbMailbox mb(bus, maxOcmbPolls_);
    const auto applyTileRmw = [&](std::uint32_t getCmd, std::uint32_t setCmd) -> int {
        const OcmbResult rd = mb.transact(0u, getCmd, 0u, true, true);
        if (rd.error != 0) return rd.error;
        std::uint32_t eax = rd.data;
        int vid = 0;
        if (vmode == IntelVoltageMode::Offset) {
            const double steps = clampDouble(mv / kOcmbVidScaleMv, -1024.0, 1023.0);
            const int off = static_cast<int>(steps >= 0.0 ? std::floor(steps + 0.5) : std::ceil(steps - 0.5));
            eax = (eax & ~0xffe00000u) | (static_cast<std::uint32_t>(off & 0x7ff) << 21);
        } else {
            vid = static_cast<int>(encodeOcmbVoltageStepTrunc(mv));
            eax = (eax & 0xfff000ffu) | ((static_cast<std::uint32_t>(vid) & 0xfffu) << 8);
            if (vmode == IntelVoltageMode::Manual) eax |= 0x100000u;
            else eax &= ~0x100000u;
        }
        OcmbResult wr = mb.transact(0u, setCmd, eax, true, true);
        if (wr.error != 0) return wr.error;
        for (unsigned attempt = 0u; attempt < 64u; ++attempt) {
            if ((wr.statusByte != 0x04u && wr.statusByte != 0x12u) ||
                vmode == IntelVoltageMode::Offset || vid <= 0) {
                break;
            }
            vid -= 10;
            if (vid < 0) vid = 0;
            eax = (eax & 0xfff000ffu) | ((static_cast<std::uint32_t>(vid) & 0xfffu) << 8);
            wr = mb.transact(0u, setCmd, eax, true, true);
            if (wr.error != 0) return wr.error;
        }
        if (wr.statusByte == 0x04u || wr.statusByte == 0x12u) return -EIO;
        return 0;
    };

    if (domainIndex == 0u) {
        for (unsigned c = 0u; c < topo_.physicalCores; ++c) {
            const std::uint32_t tileShift = (physIdForCore(topo_, c) & 0x1fffu) << 13;
            rc = applyTileRmw(0x80000010u | tileShift, 0x80000011u | tileShift);
            if (rc != 0) { st.error = rc; return st; }
        }
    } else if (domainIndex == 2u) {
        const unsigned cuCount = (tpmiLayout_.computeDieCount > 3u) ? 3u : tpmiLayout_.computeDieCount;
        const unsigned loops = (cuCount == 0u) ? 1u : cuCount;
        for (unsigned cu = 0u; cu < loops; ++cu) {
            const unsigned repCore = representativeCpuForCcd(topo_, cu);
            const std::uint32_t tileShift = (physIdForCore(topo_, repCore) & 0x1fffu) << 13;
            const std::uint64_t ufsRegOff = tpmiLayout_.ufsBaseOffset + tpmiLayout_.ufsComputeDieOffsets[cu] + 0x08u;
            std::uint64_t savedUfs = 0u;
            const bool haveUfs = (r8MmioRead(bus, tpmiLayout_.tpmiBarBase, ufsRegOff, 8, savedUfs) == 0);
            rc = applyTileRmw(0x80000210u | tileShift, 0x80000211u | tileShift);
            if (rc != 0) { st.error = rc; return st; }
            if (haveUfs) {
                rc = r8MmioWrite(bus, tpmiLayout_.tpmiBarBase, ufsRegOff, 8, savedUfs);
                if (rc != 0) { st.error = rc; return st; }
            }
        }
    } else {
        const std::uint32_t domShift = (domainIndex & 0xfu) << 8;
        rc = applyTileRmw(0x80000010u | domShift, 0x80000011u | domShift);
        if (rc != 0) { st.error = rc; return st; }
    }

    st.opsLog.push_back("gnr_apply_voltage_domain=" + std::to_string(domainIndex));
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

GnrRefreshSnapshot IntelCtl5Controller::refresh(R8LowLevelBus &bus) {
    // Exact ELF intel_ctl5::refresh (0x5f19a0):
    // Reads MSR 0x1AD/0x1AE TRLs + up to 3 compute dies and 2 IO dies UFS min/max ratios.
    GnrRefreshSnapshot snap;
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) { snap.error = cpuRc; return snap; }
    std::uint64_t msr1ad = 0u, msr1ae = 0u;
    int rc = bus.msrRead(0u, 0x1adu, msr1ad);
    if (rc != 0) { snap.error = rc; return snap; }
    rc = bus.msrRead(0u, 0x1aeu, msr1ae);
    if (rc != 0) { snap.error = rc; return snap; }
    for (std::size_t i = 0u; i < 8u; ++i) {
        snap.trlRatios[i] = static_cast<std::uint8_t>((msr1ad >> (i * 8u)) & 0xffu);
        snap.trlCounts[i] = static_cast<std::uint8_t>((msr1ae >> (i * 8u)) & 0xffu);
        left_.trl[i] = std::to_string(static_cast<unsigned>(snap.trlRatios[i]));
        left_.actCore[i] = std::to_string(static_cast<unsigned>(snap.trlCounts[i]));
    }

    const unsigned cuCount = (tpmiLayout_.computeDieCount > 3u) ? 3u : tpmiLayout_.computeDieCount;
    for (unsigned cu = 0u; cu < cuCount; ++cu) {
        std::uint64_t ufs = 0u;
        const std::uint64_t off = tpmiLayout_.ufsBaseOffset + tpmiLayout_.ufsComputeDieOffsets[cu] + 0x08u;
        rc = r8MmioRead(bus, tpmiLayout_.tpmiBarBase, off, 8, ufs);
        if (rc != 0) { snap.error = rc; return snap; }
        snap.cuMaxFclk[cu] = static_cast<unsigned>(ufs & 0x7fu);
        snap.cuMinFclk[cu] = static_cast<unsigned>((ufs >> 8) & 0x7fu);
        left_.cuMaxFclk[cu] = std::to_string(snap.cuMaxFclk[cu]);
        left_.cuMinFclk[cu] = std::to_string(snap.cuMinFclk[cu]);
    }

    const unsigned ioCount = (tpmiLayout_.ioDieCount > 2u) ? 2u : tpmiLayout_.ioDieCount;
    for (unsigned io = 0u; io < ioCount; ++io) {
        std::uint64_t ufs = 0u;
        const std::uint64_t off = tpmiLayout_.ufsBaseOffset + tpmiLayout_.ufsIoDieOffsets[io] + 0x08u;
        rc = r8MmioRead(bus, tpmiLayout_.tpmiBarBase, off, 8, ufs);
        if (rc != 0) { snap.error = rc; return snap; }
        snap.ioMaxFclk[io] = static_cast<unsigned>(ufs & 0x7fu);
        snap.ioMinFclk[io] = static_cast<unsigned>((ufs >> 8) & 0x7fu);
    }
    if (ioCount > 0u) {
        left_.iodSouthMaxFclk = std::to_string(snap.ioMaxFclk[0]);
        left_.iodSouthMinFclk = std::to_string(snap.ioMinFclk[0]);
    }
    if (ioCount > 1u) {
        left_.iodNorthMaxFclk = std::to_string(snap.ioMaxFclk[1]);
        left_.iodNorthMinFclk = std::to_string(snap.ioMinFclk[1]);
    }
    return snap;
}

S04aStatus IntelCtl5Controller::onApplyFabric(R8LowLevelBus &bus,
                                              const GnrFabricApplyRequest &req,
                                              R84S04aMode mode) {
    // Exact ELF intel_ctl5::apply_fabric_clicked (0x5fde50):
    // 3 compute dies (CU0..2) with per-CU Ring OCMB 0x80000210/11 (ratio floor 0x17=23,
    // & 0x1000ff offset clear, [0x2cc..0x499] VID clamp, bounded 0x04/0x12 -10 retry) +
    // TPMI UFS min/max MMIO64 writes across all 3 compute dies + 2 IO dies.
    (void)mode;
    S04aStatus st;
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }
    R8OcmbMailbox mb(bus, maxOcmbPolls_);
    const unsigned cuCount = (tpmiLayout_.computeDieCount > 3u) ? 3u : tpmiLayout_.computeDieCount;
    const unsigned ioCount = (tpmiLayout_.ioDieCount > 2u) ? 2u : tpmiLayout_.ioDieCount;

    const auto writeUfsDie = [&](std::uint64_t dieOff, bool setMin, unsigned minR, bool setMax, unsigned maxR) -> int {
        const std::uint64_t off = tpmiLayout_.ufsBaseOffset + dieOff + 0x08u;
        std::uint64_t cur = 0u;
        int rc = r8MmioRead(bus, tpmiLayout_.tpmiBarBase, off, 8, cur);
        if (rc != 0) return rc;
        if (setMax) cur = insertBits64(cur, 0u, 6u, static_cast<std::uint64_t>(maxR & 0x7fu));
        if (setMin) cur = insertBits64(cur, 8u, 14u, static_cast<std::uint64_t>(minR & 0x7fu));
        return r8MmioWrite(bus, tpmiLayout_.tpmiBarBase, off, 8, cur);
    };

    for (unsigned cu = 0u; cu < cuCount; ++cu) {
        if (req.cuApplyMax[cu]) {
            const unsigned ratio = (req.cuMax[cu] < 23u) ? 23u : req.cuMax[cu];
            const unsigned repCore = representativeCpuForCcd(topo_, cu);
            const std::uint32_t physId = physIdForCore(topo_, repCore);
            const OcmbResult rd = mb.transactNvlCore(0u, physId, 0x80000210u, 0u, true, true);
            if (rd.error != 0) { st.error = rd.error; return st; }

            std::uint32_t eax = rd.data;
            int vid = 0;
            if (req.applyVoltageRule) {
                const double mv = static_cast<double>(ratio) * 0.433523281072739 * 100.0 - 327.2098889;
                if (mv < 700.0) vid = 0x2cc;
                else if (mv > 1150.0) vid = 0x499;
                else vid = static_cast<int>((mv * 1024.0) / 1000.0);
                eax = (eax & 0x001000ffu) | ((static_cast<std::uint32_t>(vid) & 0xfffu) << 8);
            }
            eax = (eax & 0xffffff00u) | (ratio & 0xffu);
            OcmbResult wr = mb.transactNvlCore(0u, physId, 0x80000211u, eax, true, true);
            if (wr.error != 0) { st.error = wr.error; return st; }
            for (unsigned attempt = 0u; attempt < 64u; ++attempt) {
                if ((wr.statusByte != 0x04u && wr.statusByte != 0x12u) || vid <= 0) break;
                vid -= 10;
                if (vid < 0) vid = 0;
                eax = (eax & 0xfff000ffu) | ((static_cast<std::uint32_t>(vid) & 0xfffu) << 8);
                wr = mb.transactNvlCore(0u, physId, 0x80000211u, eax, true, true);
                if (wr.error != 0) { st.error = wr.error; return st; }
            }
            if (wr.statusByte == 0x04u || wr.statusByte == 0x12u) { st.error = -EIO; return st; }

            const int rc = writeUfsDie(tpmiLayout_.ufsComputeDieOffsets[cu],
                                       req.cuApplyMin[cu], req.cuMin[cu], true, req.cuMax[cu]);
            if (rc != 0) { st.error = rc; return st; }
        } else if (req.cuApplyMin[cu]) {
            const int rc = writeUfsDie(tpmiLayout_.ufsComputeDieOffsets[cu],
                                       true, req.cuMin[cu], false, 0u);
            if (rc != 0) { st.error = rc; return st; }
        }
    }

    for (unsigned io = 0u; io < ioCount; ++io) {
        if (req.ioApplyMax[io] || req.ioApplyMin[io]) {
            const int rc = writeUfsDie(tpmiLayout_.ufsIoDieOffsets[io],
                                       req.ioApplyMin[io], req.ioMin[io],
                                       req.ioApplyMax[io], req.ioMax[io]);
            if (rc != 0) { st.error = rc; return st; }
        }
    }

    st.opsLog.push_back("gnr_apply_fabric=ok");
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

S04aStatus IntelCtl5Controller::onWriteSetting(R8LowLevelBus &bus,
                                               unsigned settingIndex,
                                               const std::string &valueText,
                                               R84S04aMode mode) {
    S04aStatus st;
    const auto &catalog = intelCtl5Domain2Catalog();
    if (settingIndex >= catalog.size()) {
        st.error = -EINVAL;
        return st;
    }
    if (trimAscii(valueText).empty()) {
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "Nothing to Write!";
        st.error = -EINVAL;
        return st;
    }
    std::uint64_t val = 0u;
    if (!parseStrictUInt64(valueText, val)) {
        st.error = -EINVAL;
        return st;
    }

    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    const auto &entry = catalog[settingIndex];
    const auto rmwMmio64 = [&](std::uint64_t regOff) -> int {
        std::uint64_t cur = 0u;
        int rc = r8MmioRead(bus, tpmiLayout_.tpmiBarBase, regOff, 8, cur);
        if (rc != 0) return rc;
        const std::uint64_t next = insertBits64(cur, entry.bitLo, entry.bitHi, val);
        return r8MmioWrite(bus, tpmiLayout_.tpmiBarBase, regOff, 8, next);
    };

    switch (entry.transport) {
    case GnrSettingTransport::Msr: {
        std::uint64_t cur = 0u;
        int rc = bus.msrRead(0u, entry.address, cur);
        if (rc != 0) { st.error = rc; return st; }
        const std::uint64_t next = insertBits64(cur, entry.bitLo, entry.bitHi, val);
        rc = bus.msrWrite(0u, entry.address, next);
        if (rc != 0) { st.error = rc; return st; }
        break;
    }
    case GnrSettingTransport::Ocmb: {
        if (settingIndex == 6u) {
            const std::uint8_t ratio = static_cast<std::uint8_t>(val & 0xffu);
            for (unsigned c = 0u; c < topo_.physicalCores; ++c) {
                const int rc = wrRatio(bus, topo_, c, ratio, false, maxOcmbPolls_);
                if (rc != 0) { st.error = rc; return st; }
            }
            break;
        }
        R8OcmbMailbox mb(bus, maxOcmbPolls_);
        const OcmbResult rd = mb.transact(0u, entry.address, 0u, true, false);
        if (rd.error != 0) { st.error = rd.error; return st; }
        std::uint64_t fieldVal = val;
        if (settingIndex == 4u || settingIndex == 14u || settingIndex == 15u ||
            settingIndex == 17u || settingIndex == 18u || settingIndex == 21u || settingIndex == 22u) {
            fieldVal = (val != 0u) ? 1u : 0u;
        } else if (settingIndex == 16u) {
            fieldVal = (val == 0u) ? 1u : 0u;
        }
        std::uint32_t next = static_cast<std::uint32_t>(
            insertBits64(rd.data, entry.bitLo, entry.bitHi, fieldVal));
        // Note: ELF case 0x11 falls through to case 0x12 when val==0; in SafeHardwareWrite we break explicitly!
        if (settingIndex == 17u && mode == R84S04aMode::FaithfulElfReplay) {
            next = static_cast<std::uint32_t>(insertBits64(next, 5u, 5u, fieldVal));
            st.addQuirk("GNR_PB4_CASE11_FALLTHROUGH");
        }
        const OcmbResult wr = mb.transact(0u, entry.address + 1u, next, true, false);
        if (wr.error != 0) { st.error = wr.error; return st; }
        break;
    }
    case GnrSettingTransport::Mmio64: {
        int rc = 0;
        if (entry.tpmiGroup == GnrTpmiGroup::Ufs) {
            const unsigned cuN = (tpmiLayout_.computeDieCount > 3u) ? 3u : tpmiLayout_.computeDieCount;
            const unsigned ioN = (tpmiLayout_.ioDieCount > 2u) ? 2u : tpmiLayout_.ioDieCount;
            for (unsigned i = 0u; i < cuN; ++i) {
                rc = rmwMmio64(tpmiLayout_.ufsBaseOffset + tpmiLayout_.ufsComputeDieOffsets[i] + entry.address);
                if (rc != 0) { st.error = rc; return st; }
            }
            for (unsigned i = 0u; i < ioN; ++i) {
                rc = rmwMmio64(tpmiLayout_.ufsBaseOffset + tpmiLayout_.ufsIoDieOffsets[i] + entry.address);
                if (rc != 0) { st.error = rc; return st; }
            }
        } else if (entry.tpmiGroup == GnrTpmiGroup::Rapl) {
            rc = rmwMmio64(tpmiLayout_.raplBaseOffset + entry.address);
            if (rc != 0) { st.error = rc; return st; }
        } else if (entry.tpmiGroup == GnrTpmiGroup::Pmax) {
            const unsigned pmaxN = (tpmiLayout_.computeDieCount > 2u) ? 2u : tpmiLayout_.computeDieCount;
            const unsigned loops = (pmaxN == 0u) ? 1u : pmaxN;
            for (unsigned i = 0u; i < loops; ++i) {
                rc = rmwMmio64(tpmiLayout_.pmaxBaseOffset + tpmiLayout_.pmaxDieOffsets[i] + entry.address);
                if (rc != 0) { st.error = rc; return st; }
            }
        } else if (entry.tpmiGroup == GnrTpmiGroup::Prochot) {
            rc = rmwMmio64(tpmiLayout_.prochotBaseOffset + entry.address);
            if (rc != 0) { st.error = rc; return st; }
        } else if (entry.tpmiGroup == GnrTpmiGroup::Sst) {
            const unsigned cuN = (tpmiLayout_.computeDieCount > 3u) ? 3u : tpmiLayout_.computeDieCount;
            const unsigned ioN = (tpmiLayout_.ioDieCount > 2u) ? 2u : tpmiLayout_.ioDieCount;
            for (unsigned i = 0u; i < cuN; ++i) {
                rc = rmwMmio64(tpmiLayout_.sstBaseOffset + tpmiLayout_.sstComputeDieOffsets[i] + entry.address);
                if (rc != 0) { st.error = rc; return st; }
            }
            for (unsigned i = 0u; i < ioN; ++i) {
                rc = rmwMmio64(tpmiLayout_.sstBaseOffset + tpmiLayout_.sstIoDieOffsets[i] + entry.address);
                if (rc != 0) { st.error = rc; return st; }
            }
        } else {
            rc = rmwMmio64(entry.address);
            if (rc != 0) { st.error = rc; return st; }
        }
        break;
    }
    case GnrSettingTransport::PciConfig32: {
        std::uint32_t cur = 0u;
        int rc = bus.pciRead(tpmiLayout_.pciBus, tpmiLayout_.pciDev, tpmiLayout_.pciFunc,
                             static_cast<std::uint16_t>(entry.address), 4, cur);
        if (rc != 0) { st.error = rc; return st; }
        const std::uint32_t next = static_cast<std::uint32_t>(
            insertBits64(cur, entry.bitLo, entry.bitHi, val));
        rc = bus.pciWrite(tpmiLayout_.pciBus, tpmiLayout_.pciDev, tpmiLayout_.pciFunc,
                          static_cast<std::uint16_t>(entry.address), 4, next);
        if (rc != 0) { st.error = rc; return st; }
        break;
    }
    }

    st.opsLog.push_back(std::string("gnr_setting=") + entry.name);
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    return st;
}

IntelCtl6WaterPresetResult IntelCtl5Controller::onWaterPreset(R8LowLevelBus &bus,
                                                              const R8PlatformEnv &env) {
    IntelCtl6WaterPresetResult res;
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) {
        res.error = cpuRc;
        res.status.error = cpuRc;
        return res;
    }
    const std::string brand = env.cpuBrandString();
    int baseSp = 0;
    // intel_ctl5::water_preset_clicked checks ONLY "698" (128) and "696" (116)
    if (brand.find("698") != std::string::npos) {
        baseSp = 128;
    } else if (brand.find("696") != std::string::npos) {
        baseSp = 116;
    } else {
        res.error = -ENOTSUP;
        res.status.error = -ENOTSUP;
        return res;
    }

    res.baseSp = baseSp;
    res.deltaSpMhz = static_cast<double>(topo_.overallSp - baseSp) * 10.0;
    const double cores = static_cast<double>(topo_.physicalCores);

    res.target2CoreMhz = (std::min)(5400.0, 5300.0 + res.deltaSpMhz);
    res.target4CoreMhz = (std::min)(5300.0, 5200.0 + res.deltaSpMhz);
    res.targetAllCoreMhz = (std::min)(5000.0, 5444.498429 - 14.58701735 * cores + res.deltaSpMhz);

    const double refFusedMhz = topo_.fusedRatios.empty() ? 3500.0 : static_cast<double>(topo_.fusedRatios[0]) * 100.0;
    res.voltage2CoreMv = clampDouble(0.482749456 * (res.target2CoreMhz - refFusedMhz) - 121.6181811, 1150.0, 1250.0);
    res.voltage4CoreMv = clampDouble(0.450536278 * (res.target4CoreMhz - refFusedMhz) - 160.9143063, 1150.0, 1250.0);
    res.voltageAllCoreMv = clampDouble(0.243361436 * (res.targetAllCoreMhz - refFusedMhz) - 0.265486417 * cores - 91.7264035, 700.0, 1150.0);

    int rc = perCoreOverrideEnable(bus, maxOcmbPolls_);
    if (rc != 0) { res.error = rc; res.status.error = rc; return res; }
    const std::uint8_t allCoreRatio = static_cast<std::uint8_t>(
        clampDouble(std::floor(res.targetAllCoreMhz / 100.0 + 0.5), 1.0, 120.0));
    rc = writeUniformTrlMsr(bus, 0u, 0x1adu, allCoreRatio);
    if (rc != 0) { res.error = rc; res.status.error = rc; return res; }
    rc = wr199AllCores(bus, topo_.logicalCores, allCoreRatio);
    if (rc != 0) { res.error = rc; res.status.error = rc; return res; }

    res.pl1Pl2Watts = 600u;
    res.status.dialogShown = true;
    res.status.dialogTitle = "Write";
    res.status.dialogBody = "Applied!";
    res.status.refreshRequested = true;
    return res;
}

S04aStatus IntelCtl5Controller::onSaveProfile(R8ProfileStore &store,
                                              const std::string &path,
                                              const IntelCtl5BinaryProfile &profile) {
    S04aStatus st;
    if (path.empty()) { st.error = -EINVAL; return st; }
    const std::vector<std::uint8_t> bytes = serializeIntelCtl5Profile(profile);
    st.error = store.writeBytes(path, bytes);
    return st;
}

S04aStatus IntelCtl5Controller::onLoadProfile(R8LowLevelBus &bus,
                                              R8ProfileStore &store,
                                              const std::string &path,
                                              IntelCtl5BinaryProfile &loadedOut,
                                              R84S04aMode mode) {
    S04aStatus st;
    loadedOut = IntelCtl5BinaryProfile{};
    if (path.empty()) { st.error = -EINVAL; return st; }
    std::vector<std::uint8_t> raw;
    int rc = store.readBytes(path, raw);
    if (rc != 0) { st.error = rc; return st; }

    const ProfileDecodeResult dec = deserializeIntelCtl5Profile(raw, loadedOut, mode);
    if (dec.error != 0) {
        st.error = dec.error;
        st.dialogShown = true;
        st.dialogTitle = dec.dialogTitle;
        st.dialogBody = dec.dialogBody;
        if (dec.oversizedRejected || dec.wouldOverflowStack) st.addQuirk("Q18");
        return st; // ZERO hardware writes on invalid/oversized .pro!
    }

    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) { st.error = cpuRc; return st; }

    rc = perCoreOverrideEnable(bus, maxOcmbPolls_);
    if (rc != 0) { st.error = rc; return st; }

    const unsigned nCores = topo_.physicalCores > kMaxProfileCores ? static_cast<unsigned>(kMaxProfileCores)
                                                                    : topo_.physicalCores;
    for (unsigned i = 0u; i < nCores; ++i) {
        if (loadedOut.perCoreRatios[i] > 0u) {
            rc = wrRatio(bus, topo_, i, loadedOut.perCoreRatios[i], false, maxOcmbPolls_);
            if (rc != 0) { st.error = rc; return st; }
        }
    }

    // OCMB domains 0x80000211/411/711/811/911 and 0x80000019
    R8OcmbMailbox mb(bus, maxOcmbPolls_);
    const std::array<std::pair<std::uint32_t, std::uint32_t>, 6> kDomains{{
        {0x80000211u, loadedOut.ocmbDomain210},
        {0x80000411u, loadedOut.ocmbDomain410},
        {0x80000711u, loadedOut.ocmbDomain710},
        {0x80000811u, loadedOut.ocmbDomain810},
        {0x80000911u, loadedOut.ocmbDomain910},
        {0x80000019u, loadedOut.ocmb0018}
    }};
    for (const auto &kv : kDomains) {
        if (kv.second == 0u) continue;
        const OcmbResult r = mb.transact(0u, kv.first, kv.second, true, false);
        if (r.error != 0) { st.error = r.error; return st; }
    }

    rc = writePacked8BytesMsr(bus, 0u, 0x1adu, loadedOut.trlRatios);
    if (rc != 0) { st.error = rc; return st; }
    rc = writePacked8BytesMsr(bus, 0u, 0x1aeu, loadedOut.trlCounts);
    if (rc != 0) { st.error = rc; return st; }

    // GNR-SP UFS CU0/1/2 min/max ratios via 64-bit TPMI MMIO
    const std::uint64_t ufsPacked =
        static_cast<std::uint64_t>(loadedOut.ufsCu0Min) |
        (static_cast<std::uint64_t>(loadedOut.ufsCu0Max) << 8) |
        (static_cast<std::uint64_t>(loadedOut.ufsCu1Min) << 16) |
        (static_cast<std::uint64_t>(loadedOut.ufsCu1Max) << 24) |
        (static_cast<std::uint64_t>(loadedOut.ufsCu2Min) << 32) |
        (static_cast<std::uint64_t>(loadedOut.ufsCu2Max) << 40);
    rc = r8MmioWrite(bus, tpmiMmioBase_, 0x1020u, 8, ufsPacked);
    if (rc != 0) { st.error = rc; return st; }

    st.opsLog.push_back("load_profile_gnr=applied_0x7aa");
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.refreshRequested = true;
    return st;
}

S04aStatus IntelCtl5Controller::onXocClicked() const {
    S04aStatus st;
    st.spawnedWindow = "gnr_xoc";
    st.quitOnClose = true;
    st.deleteOnClose = true;
    st.opsLog.push_back("connect=gnr_xoc::xoc_set->intel_ctl5::refresh");
    return st;
}

S04aStatus IntelCtl5Controller::onPushButton14NoOp() const {
    S04aStatus st;
    st.opsLog.push_back("intel_ctl5_pb14=noop");
    return st;
}

GnrVidTableModel IntelCtl5Controller::buildVidTable() const {
    std::vector<double> coreVids;
    coreVids.reserve(topo_.fusedVidsMv.size());
    for (int v : topo_.fusedVidsMv) coreVids.push_back(static_cast<double>(v));
    std::vector<int> coreRatios = topo_.fusedRatios;
    if (coreVids.size() != coreRatios.size()) {
        const std::size_t n = (std::min)(coreVids.size(), coreRatios.size());
        coreVids.resize(n);
        coreRatios.resize(n);
    }
    return buildGnrVidTable(coreVids, coreRatios, {900.0}, {36}, topo_.favoredIndices);
}

} // namespace r84_s04a

// ============================================================================
// 7. Board Panel Registry Export: octool::core::r84S04aActions() (BY VALUE)
// ============================================================================

namespace {

using capture_json::Json;
using capture_json::check;

r84_s04a::R84S04aMode parseS04aCaptureMode(const Json &inputs) {
    if (!inputs.has("mode")) return r84_s04a::R84S04aMode::SafeHardwareWrite;
    const auto &m = inputs.at("mode");
    check(m.kind == Json::String, "Expected string mode");
    if (m.text == "safe") return r84_s04a::R84S04aMode::SafeHardwareWrite;
    if (m.text == "replay") return r84_s04a::R84S04aMode::FaithfulElfReplay;
    check(false, "Unsupported S04a mode (expected 'safe' or 'replay')");
    return r84_s04a::R84S04aMode::SafeHardwareWrite;
}

void rejectUnknownOverrides(const std::map<std::string, std::string> *overrides,
                            const char *allowedKey) {
    if (!overrides) return;
    for (const auto &kv : *overrides) {
        check(allowedKey != nullptr && kv.first == allowedKey,
              "Unknown override key in S04a capture");
    }
}

bool parseCaptureStrictInt(const std::string &text, int &out) {
    out = 0;
    std::size_t pos = skipBoardQtSpace(text, 0u);
    if (pos >= text.size()) return false;
    bool neg = false;
    if (text[pos] == '+') ++pos;
    else if (text[pos] == '-') { neg = true; ++pos; }
    const std::size_t first = pos;
    const std::uint64_t limit = neg ? UINT64_C(2147483648) : UINT64_C(2147483647);
    std::uint64_t acc = 0u;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
        acc = acc * 10u + static_cast<std::uint64_t>(text[pos++] - '0');
        if (acc > limit) return false;
    }
    if (pos == first || skipBoardQtSpace(text, pos) != text.size()) return false;
    out = neg ? ((acc == UINT64_C(2147483648)) ? std::numeric_limits<int>::min()
                                               : -static_cast<int>(acc))
              : static_cast<int>(acc);
    return true;
}

bool parseCaptureStrictUInt64(const std::string &text, std::uint64_t &out) {
    out = 0u;
    std::size_t pos = skipBoardQtSpace(text, 0u);
    if (pos < text.size() && text[pos] == '+') ++pos;
    const std::size_t first = pos;
    std::uint64_t acc = 0u;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
        const std::uint64_t d = static_cast<std::uint64_t>(text[pos++] - '0');
        if (acc > (std::numeric_limits<std::uint64_t>::max() - d) / 10u) return false;
        acc = acc * 10u + d;
    }
    if (pos == first || skipBoardQtSpace(text, pos) != text.size()) return false;
    out = acc;
    return true;
}

std::string parseOptionalJsonString(const Json &inputs, const char *key,
                                    const std::map<std::string, std::string> *overrides,
                                    const char *defaultVal = "") {
    rejectUnknownOverrides(overrides, key);
    std::string val = defaultVal ? defaultVal : "";
    if (inputs.has(key)) {
        const auto &v = inputs.at(key);
        check(v.kind == Json::String, "Expected string capture input");
        val = v.text;
    }
    if (overrides && overrides->count(key) != 0u) {
        val = overrides->at(key);
    }
    return val;
}

void decodeR84S04aIntelCtl2Capture(const Json &inputs, BoardPanelResult &result,
                                   const std::map<std::string, std::string> *overrides) {
    check(result.board == "global", "Expected global capture for intel_ctl2");
    check(result.pciVendor == 0x8086u, "Expected Intel PCI vendor 0x8086 for intel_ctl2");
    check(inputs.kind == Json::Object, "Expected JSON object inputs");
    bool fivr = false;
    if (inputs.has("additional_fivr")) {
        const auto &v = inputs.at("additional_fivr");
        check(v.kind == Json::Boolean, "Expected boolean additional_fivr");
        fivr = (v.text == "true");
    }
    const std::string ringText = parseOptionalJsonString(inputs, "ring_ratio", overrides);
    if (!ringText.empty()) {
        int r = 0;
        check(parseCaptureStrictInt(ringText, r) && r >= 0 && r <= 127,
              "Invalid ring_ratio for intel_ctl2 capture");
    }
    result.panel = "intel_ctl2";
    result.panelTextEdits.emplace_back("ring_ratio", "Ring Ratio", ringText);
    result.fields.emplace_back("domains", "Voltage domain count",
                               std::to_string(r84_s04a::intelCtl2VoltageDomains(fivr).size()),
                               fivr ? "10 FIVR rails" : "6 standard rails");
    result.fields.emplace_back("settings", "domain_2 setting count",
                               std::to_string(r84_s04a::intelCtl2Domain2Names().size()),
                               "29 settings");
    result.detail = "R8.4-S04a intel_ctl2 offline capture decoded.";
}

void decodeR84S04aIntelCtl3Capture(const Json &inputs, BoardPanelResult &result,
                                   const std::map<std::string, std::string> *overrides) {
    check(result.board == "arl", "Expected arl capture for intel_ctl3");
    check(result.pciVendor == 0x8086u, "Expected Intel PCI vendor 0x8086 for intel_ctl3");
    check(inputs.kind == Json::Object, "Expected JSON object inputs");
    const auto mode = parseS04aCaptureMode(inputs);
    const std::string memssText = parseOptionalJsonString(inputs, "d1_68", overrides);
    if (!memssText.empty()) {
        int r = 0;
        check(parseCaptureStrictInt(memssText, r) && r >= 0 && r <= 255,
              "Invalid d1_68 MemSS ratio for intel_ctl3 capture");
    }
    const auto &domains = r84_s04a::intelCtl3VoltageDomains(mode);
    result.panel = "intel_ctl3";
    result.panelTextEdits.emplace_back("d1_68", "MemSS Ratio", memssText);
    result.fields.emplace_back("domain_8", "NGU domain label", domains[8],
                               mode == r84_s04a::R84S04aMode::SafeHardwareWrite ? "7 NGU (canonical)" : "7 NUG (Q14 ELF)");
    result.fields.emplace_back("memss_ocmb", "MemSS OCMB GET/SET",
                               mode == r84_s04a::R84S04aMode::SafeHardwareWrite ? "0x80000610/0x80000611" : "0x00000610/0x00000611",
                               mode == r84_s04a::R84S04aMode::SafeHardwareWrite ? "Q05 fixed (RUN_BUSY=1)" : "Q05 missing bit 31");
    result.detail = "R8.4-S04a intel_ctl3 (Arrow Lake) offline capture decoded.";
}

void decodeR84S04aIntelCtl5Capture(const Json &inputs, BoardPanelResult &result,
                                   const std::map<std::string, std::string> *overrides) {
    check(result.board == "global", "Expected global capture for intel_ctl5");
    check(result.pciVendor == 0x8086u, "Expected Intel PCI vendor 0x8086 for intel_ctl5");
    check(inputs.kind == Json::Object, "Expected JSON object inputs");
    (void)parseS04aCaptureMode(inputs);
    const std::string settingVal = parseOptionalJsonString(inputs, "value_to_write", overrides);
    if (!settingVal.empty()) {
        std::uint64_t v = 0u;
        check(parseCaptureStrictUInt64(settingVal, v),
              "Invalid value_to_write for intel_ctl5 capture");
    }
    result.panel = "intel_ctl5";
    result.panelTextEdits.emplace_back("value_to_write", "Setting Value", settingVal);
    result.fields.emplace_back("settings_count", "GNR-SP domain_2 catalog",
                               std::to_string(r84_s04a::intelCtl5Domain2Catalog().size()),
                               "192 GNR-SP settings");
    result.fields.emplace_back("profile_size", "Exact binary .pro size (Q18)",
                               std::to_string(r84_s04a::kIntelCtl5ProfileBytes),
                               "0x7aa (1962B exact)");
    result.detail = "R8.4-S04a intel_ctl5 (Granite Rapids-SP) offline capture decoded.";
}

void decodeR84S04aIntelCtl6Capture(const Json &inputs, BoardPanelResult &result,
                                   const std::map<std::string, std::string> *overrides) {
    check(result.board == "nvl", "Expected nvl capture for intel_ctl6");
    check(result.pciVendor == 0x8086u, "Expected Intel PCI vendor 0x8086 for intel_ctl6");
    check(inputs.kind == Json::Object, "Expected JSON object inputs");
    const auto mode = parseS04aCaptureMode(inputs);
    const std::string ratioText = parseOptionalJsonString(inputs, "core0_ratio", overrides);
    r84_s04a::GranularSuffixParseResult parsed;
    if (!ratioText.empty()) {
        parsed = r84_s04a::parseIntelCtl6RatioInput(ratioText, mode);
        check(parsed.error == 0, "Invalid core0_ratio for intel_ctl6 capture");
    }
    result.panel = "intel_ctl6";
    result.panelTextEdits.emplace_back("core0_ratio", "Core0 Ratio", ratioText);
    if (!ratioText.empty()) {
        result.fields.emplace_back("core0_parsed", "Parsed ratio / granular delta",
                                   std::to_string(parsed.targetIntegerRatio),
                                   boardQtNumber(parsed.granularDeltaMhz) + " MHz");
    }
    result.fields.emplace_back("profile_size", "Exact binary .pro size (Q18)",
                               std::to_string(r84_s04a::kIntelCtl6ProfileBytes),
                               "0x18f2 (6386B exact)");
    result.fields.emplace_back("settings_count", "NVL domain_2 catalog",
                               std::to_string(r84_s04a::intelCtl6Domain2Catalog().size()),
                               "45 NVL settings");
    result.detail = "R8.4-S04a intel_ctl6 (Nova Lake) offline capture decoded.";
}

void decodeR84S04aSubWidgetCapture(const Json &inputs, BoardPanelResult &result,
                                   const std::map<std::string, std::string> *overrides) {
    check(result.board == "global", "Expected global capture for sub-widget");
    check(result.pciVendor == 0x8086u, "Expected Intel PCI vendor 0x8086 for sub-widget");
    check(inputs.kind == Json::Object, "Expected JSON object inputs");
    check(!overrides || overrides->empty(), "Sub-widget container capture is read-only");
    const bool isLeft2 = (result.action == "intel_ctl_left2");
    result.panel = isLeft2 ? "intel_ctl_left2" : "intel_ctl_left";
    result.fields.emplace_back("widget_count", "Qt sub-widget count",
                               std::to_string(isLeft2 ? r84_s04a::IntelCtlLeft2State::kWidgetCount
                                                      : r84_s04a::IntelCtlLeftState::kWidgetCount),
                               isLeft2 ? "157 widgets (intel_ctl6)" : "91 widgets (intel_ctl5)");
    result.detail = "R8.4-S04a embedded left-pane state container decoded.";
}

void decodeR84S04aGnrVidTableCapture(const Json &inputs, BoardPanelResult &result,
                                     const std::map<std::string, std::string> *overrides) {
    check(result.board == "global", "Expected global capture for gnr_vidtable");
    check(result.pciVendor == 0x8086u, "Expected Intel PCI vendor 0x8086 for gnr_vidtable");
    check(inputs.kind == Json::Object, "Expected JSON object inputs");
    check(!overrides || overrides->empty(), "gnr_vidtable capture is read-only");
    result.panel = "gnr_vidtable";
    const auto table = r84_s04a::buildGnrVidTable({1120.0, 1180.0}, {55, 54}, {950.0}, {40}, {0});
    result.fields.emplace_back("title", "Window title", table.windowTitle, table.windowTitle);
    result.fields.emplace_back("core0", "Favored core formatting", table.coreRows[0].label, "1120 mV @ 55x");
    result.detail = "R8.4-S04a gnr_vidtable offline capture decoded.";
}

void decodeR84S04aSpecificCoreCapture(const Json &inputs, BoardPanelResult &result,
                                      const std::map<std::string, std::string> *overrides) {
    check(result.board == "global", "Expected global capture for specific_core_widget");
    check(result.pciVendor == 0x8086u, "Expected Intel PCI vendor 0x8086 for specific_core_widget");
    check(inputs.kind == Json::Object, "Expected JSON object inputs");
    const unsigned cores = inputs.has("core_count") ? capture_json::uint(inputs.at("core_count"), 256u) : 4u;
    const std::string sortOrder = parseOptionalJsonString(inputs, "sort", overrides, "index");
    check(sortOrder == "index" || sortOrder == "rank", "Expected sort 'index' or 'rank'");
    r84_s04a::SpecificCoreWidgetModel widget;
    widget.initialize(cores, 0, nullptr);
    if (sortOrder == "rank") widget.toggleSortOrder();
    result.panel = "specific_core_widget";
    result.panelTextEdits.emplace_back("sort", "Sort Order", sortOrder);
    result.fields.emplace_back("rows", "Core row count", std::to_string(widget.rowCount()),
                               widget.sortButtonLabel());
    result.detail = "R8.4-S04a specific_core_widget offline capture decoded.";
}

} // namespace

PanelActionTable r84S04aActions() {
    static const PanelAction kActions[] = {
        {"global", "intel_ctl2",           true,  decodeR84S04aIntelCtl2Capture},
        {"arl",    "intel_ctl3",           true,  decodeR84S04aIntelCtl3Capture},
        {"global", "intel_ctl5",           true,  decodeR84S04aIntelCtl5Capture},
        {"nvl",    "intel_ctl6",           true,  decodeR84S04aIntelCtl6Capture},
        {"global", "intel_ctl_left",       false, decodeR84S04aSubWidgetCapture},
        {"global", "intel_ctl_left2",      false, decodeR84S04aSubWidgetCapture},
        {"global", "gnr_vidtable",         false, decodeR84S04aGnrVidTableCapture},
        {"global", "specific_core_widget", true,  decodeR84S04aSpecificCoreCapture}
    };
    return PanelActionTable{kActions, sizeof(kActions) / sizeof(kActions[0])};
}

} // namespace core
} // namespace octool
