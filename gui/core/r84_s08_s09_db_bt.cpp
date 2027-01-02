// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s08_s09_db_bt.h"
#include "bounded_json.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace octool { namespace core {

// Out-of-line definitions for C++11 ODR-use safety across all compilers/opt levels.
const std::uint32_t R84IntelVfController::kMsrOcMailbox;
const std::uint32_t R84IntelVfController::kMsrTurboRatio1Ad;
const std::uint32_t R84IntelVfController::kMsrAtomRatio650;
const std::uint32_t R84IntelVfController::kOcCmdDomain0Read;
const std::uint32_t R84IntelVfController::kOcCmdDomain0Write;
const std::uint32_t R84IntelVfController::kOcCmdDomain5Read;
const std::uint32_t R84IntelVfController::kOcCmdDomain5Write;
const std::uint32_t R84IntelVfController::kOcCmdDomain2Read;
const std::uint32_t R84IntelVfController::kOcCmdDomain2Write;
const std::uint32_t R84IntelVfController::kOcCmdMiscRead;
const std::uint32_t R84IntelVfController::kOcCmdMiscWrite;
const std::uint64_t R84IntelVfController::kOcMailboxRunBusyMask;
const int R84IntelVfController::kMinVidClampMv;

const std::uint32_t R84HedtQueryController::kMsrTurboRatio1Ad;
const std::uint32_t R84HedtQueryController::kMsrTurboRatio1Ae;
const std::uint32_t R84HedtQueryController::kMsrOcMailbox;

const std::size_t R84IntelClientController::kMatrixCount;
const std::size_t R84IntelClientController::kMatrixRows;
const std::size_t R84IntelClientController::kMatrixCols;

const char *const kR84BtServiceUuid = "e8e10f95-1a70-4b27-9ccf-02010264e9c8";
const char *const kR84BtWindowTitle = "BT Mon";
const char *const kR84BtSdpServiceName = "Bt CTL";
const char *const kR84BtSdpServiceDescription = "Bt CTL server";
const char *const kR84BtSdpServiceProvider = "Bt CTL";
const char *const kR84BtNullAddress = "00:00:00:00:00:00";

namespace {

std::string trimAscii(const std::string &text) {
    std::size_t first = 0;
    while (first < text.size() &&
           (text[first] == ' ' || text[first] == '\t' ||
            text[first] == '\r' || text[first] == '\n')) {
        ++first;
    }
    std::size_t last = text.size();
    while (last > first &&
           (text[last - 1] == ' ' || text[last - 1] == '\t' ||
            text[last - 1] == '\r' || text[last - 1] == '\n')) {
        --last;
    }
    return text.substr(first, last - first);
}

bool parseUnsignedOrDefault(const std::string &text, unsigned fallback, unsigned &out) {
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) {
        out = fallback;
        return true;
    }
    std::uint64_t acc = 0;
    for (std::size_t i = 0; i < trimmed.size(); ++i) {
        const char ch = trimmed[i];
        if (ch < '0' || ch > '9') return false;
        acc = acc * 10u + static_cast<std::uint64_t>(ch - '0');
        if (acc > std::numeric_limits<unsigned>::max()) return false;
    }
    out = static_cast<unsigned>(acc);
    return true;
}

bool parseDoubleOrDefault(const std::string &text, double fallback, double &out) {
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) {
        out = fallback;
        return true;
    }
    char *endPtr = nullptr;
    const double val = std::strtod(trimmed.c_str(), &endPtr);
    if (endPtr != trimmed.c_str() + trimmed.size() || !std::isfinite(val)) {
        return false;
    }
    out = val;
    return true;
}

std::string formatDoubleG6(double value) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.6g", value);
    return std::string(buf);
}

std::string formatHex32(std::uint32_t value) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08x", value);
    return std::string(buf);
}

bool containsStr(const std::string &haystack, const char *needle) {
    return haystack.find(needle) != std::string::npos;
}

void writeLe16(std::vector<std::uint8_t> &buf, std::size_t off, std::uint16_t v) {
    buf[off] = static_cast<std::uint8_t>(v & 0xffu);
    buf[off + 1u] = static_cast<std::uint8_t>((v >> 8u) & 0xffu);
}

void writeLe32(std::vector<std::uint8_t> &buf, std::size_t off, std::uint32_t v) {
    buf[off] = static_cast<std::uint8_t>(v & 0xffu);
    buf[off + 1u] = static_cast<std::uint8_t>((v >> 8u) & 0xffu);
    buf[off + 2u] = static_cast<std::uint8_t>((v >> 16u) & 0xffu);
    buf[off + 3u] = static_cast<std::uint8_t>((v >> 24u) & 0xffu);
}

std::uint16_t readLe16(const std::uint8_t *buf, std::size_t off) {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(buf[off]) |
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(buf[off + 1u]) << 8u));
}

std::uint32_t readLe32(const std::uint8_t *buf, std::size_t off) {
    return static_cast<std::uint32_t>(buf[off]) |
           (static_cast<std::uint32_t>(buf[off + 1u]) << 8u) |
           (static_cast<std::uint32_t>(buf[off + 2u]) << 16u) |
           (static_cast<std::uint32_t>(buf[off + 3u]) << 24u);
}

std::uint64_t pack8Ratios(const std::array<int, 8> &ratios) {
    std::uint64_t packed = 0;
    for (std::size_t i = 0; i < 8u; ++i) {
        const std::uint64_t b = static_cast<std::uint64_t>(
            static_cast<std::uint8_t>(ratios[i] & 0xff));
        packed |= (b << (8u * i));
    }
    return packed;
}

bool doubleFitsInt(double v) {
    if (!std::isfinite(v)) return false;
    const double t = std::trunc(v);
    return t >= static_cast<double>(std::numeric_limits<int>::min()) &&
           t <= static_cast<double>(std::numeric_limits<int>::max());
}

int clampDoubleToInt(double v) {
    if (!std::isfinite(v)) {
        if (std::isnan(v)) return 0;
        return (v > 0.0) ? std::numeric_limits<int>::max()
                         : std::numeric_limits<int>::min();
    }
    const double t = std::trunc(v);
    const double lo = static_cast<double>(std::numeric_limits<int>::min());
    const double hi = static_cast<double>(std::numeric_limits<int>::max());
    if (t <= lo) return std::numeric_limits<int>::min();
    if (t >= hi) return std::numeric_limits<int>::max();
    return static_cast<int>(t);
}

bool tryDoubleToInt(double v, int &out) {
    out = 0;
    if (!doubleFitsInt(v)) return false;
    out = static_cast<int>(std::trunc(v));
    return true;
}

double compressFractionByTen(double raw) {
    if (!std::isfinite(raw)) return raw;
    const double whole = std::trunc(raw);
    return whole + (raw - whole) / 10.0;
}

} // namespace

// ============================================================================
// Class Inventory (9 classes: 5 S08 + 4 S09)
// ============================================================================

const std::vector<R84S08S09ClassInfo> &r84S08S09ClassInventory() {
    static const std::vector<R84S08S09ClassInfo> kInventory = {
        {"R8.4-S08", "diesense",        "QWidget",     0x38u,  "0x7e38a0", "r84-diesense-predict"},
        {"R8.4-S08", "eff_cal",         "QWidget",     0x1f0u, "0x806270", "r84-eff-eval"},
        {"R8.4-S08", "intelvf",         "QWidget",     0x200u, "0x8f90e0", "r84-intel-vf-sample"},
        {"R8.4-S08", "hedt_query",      "QWidget",     0x60u,  "0x830470", "r84-hedt-query"},
        {"R8.4-S08", "intel_client",    "QWidget",     0x540u, "0x83f9f0", "r84-intel-client"},
        {"R8.4-S09", "Chat",            "QMainWindow", 0xc8u,  "0x4fd480", "r84-bt-session-lifecycle"},
        {"R8.4-S09", "ChatClient",      "QObject",     0x18u,  "0x4fe4e0", "r84-bt-packet-codec"},
        {"R8.4-S09", "ChatServer",      "QObject",     0x30u,  "0x4ff140", "r84-bt-packet-codec"},
        {"R8.4-S09", "RemoteSelector2", "QWidget",     0x48u,  "0x501540", "r84-bt-session-lifecycle"}
    };
    return kInventory;
}

// ============================================================================
// PART A -- Shared Mathematical Helpers, CPU Scalers & EC Loadline Lookup
// ============================================================================

int r84CalculateVolt(const std::vector<double> &x,
                     const std::vector<double> &coef,
                     double &out) {
    out = 0.0;
    if (coef.empty() || coef.size() <= x.size()) {
        return -EINVAL;
    }
    double acc = coef[0];
    for (std::size_t i = 0; i < x.size(); ++i) {
        acc += x[i] * coef[i + 1u];
    }
    out = acc;
    return 0;
}

std::vector<double> r84GetPolyX(const std::vector<double> &x, int deg) {
    std::vector<double> out;
    static const int kMaxPolyDegree = 16;
    static const std::size_t kMaxPolyBaseLen = 1048576u;
    if (deg <= 0 || deg > kMaxPolyDegree || x.empty() || x.size() > kMaxPolyBaseLen) {
        return out;
    }
    out.reserve(x.size() * static_cast<std::size_t>(deg));
    for (std::size_t i = 0; i < x.size(); ++i) {
        out.push_back(x[i]);
    }
    for (int p = 2; p <= deg; ++p) {
        for (std::size_t i = 0; i < x.size(); ++i) {
            out.push_back(std::pow(x[i], static_cast<double>(p)));
        }
    }
    return out;
}

int r84ScaleLinear(int val, double p0, double p1) {
    return clampDoubleToInt(p0 + static_cast<double>(val) * p1);
}

int r84GetOutput(const std::vector<std::vector<double>> &mat,
                 const std::vector<std::vector<double>> &query) {
    if (mat.size() < 6u || query.size() < 6u || mat[0].empty()) {
        return 0;
    }
    const std::size_t cols = mat[0].size();
    const std::size_t rows = std::min(mat.size(), query.size());
    for (std::size_t r = 0; r < rows; ++r) {
        if (mat[r].size() < cols || query[r].empty()) {
            return 0;
        }
    }
    double acc = 0.0;
    for (std::size_t j = 0; j < cols; ++j) {
        const bool g0 = (mat[0][j] >= query[0][0]) && (mat[1][j] < query[1][0]);
        const bool g1 = (mat[2][j] >= query[2][0]) && (mat[3][j] < query[3][0]);
        const bool g2 = (mat[4][j] >= query[4][0]) && (mat[5][j] < query[5][0]);
        if (g0 && g1 && g2 && rows > 6u) {
            for (std::size_t r = 6u; r < rows; ++r) {
                acc += mat[r][j] * query[r][0];
            }
        }
        if (acc != 0.0) {
            break;
        }
    }
    return clampDoubleToInt(acc);
}

int r84SortRows(std::vector<std::vector<double>> &mat, std::size_t col) {
    for (std::size_t i = 0; i < mat.size(); ++i) {
        if (col >= mat[i].size() || !std::isfinite(mat[i][col])) return -EINVAL;
    }
    std::sort(mat.begin(), mat.end(),
              [col](const std::vector<double> &a, const std::vector<double> &b) {
                  return a[col] < b[col];
              });
    return 0;
}

double r84SumRows(const std::vector<double> &values) {
    double sum = 0.0;
    for (std::size_t i = 0; i < values.size(); ++i) {
        sum += values[i];
    }
    return sum;
}

R84CpuScalerInfo r84GetScalerHedt(const std::string &brand, int logicalCpus) {
    struct HedtEntry {
        const char *tag;
        int gen;
        int cores;
        int baseMhz;
        int turboMhz;
    };
    static const HedtEntry kTable[] = {
        {"7800",  7,  6, 4000, 4000},
        {"7820",  7,  8, 4000, 4500},
        {"7900",  7, 10, 4000, 4500},
        {"7920",  7, 12, 3800, 4400},
        {"7940",  7, 14, 3800, 4400},
        {"7960",  7, 16, 3600, 4400},
        {"7980",  7, 18, 3400, 4400},
        {"9800",  9,  8, 4100, 4500},
        {"9900",  9, 10, 4100, 4500},
        {"9920",  9, 12, 4200, 4500},
        {"9940",  9, 14, 4100, 4500},
        {"9960",  9, 16, 4000, 4500},
        {"9980",  9, 18, 3800, 4500},
        {"9990",  3, 14, 5000, 5100},
        {"9820",  5, 10, 4000, 4200},
        {"10980", 4, 18, 3800, 4800},
        {"10800", 4,  8, 4100, 4800},
        {"10900", 4, 10, 4300, 4700},
        {"10920", 4, 12, 4300, 4800},
        {"10940", 4, 14, 4100, 4800},
        {"10960", 4, 16, 4000, 4800},
        {"10820", 10, 10, 4000, 4500}
    };
    R84CpuScalerInfo info;
    info.threadsPerCore = 2;
    for (std::size_t i = 0; i < sizeof(kTable) / sizeof(kTable[0]); ++i) {
        if (containsStr(brand, kTable[i].tag)) {
            info.gen = kTable[i].gen;
            info.cores = kTable[i].cores;
            info.baseMhz = kTable[i].baseMhz;
            info.turboMhz = kTable[i].turboMhz;
            info.matchedKnownSku = true;
            return info;
        }
    }
    const int halfLogical = logicalCpus > 0 ? (logicalCpus / 2) : 0;
    if (containsStr(brand, "0000")) {
        info.gen = 2;
        info.cores = halfLogical;
        if (halfLogical == 10) {
            info.baseMhz = 3800;
            info.turboMhz = 4600;
        } else if (halfLogical == 18) {
            info.baseMhz = 3700;
            info.turboMhz = 4500;
        } else {
            info.baseMhz = 4000;
            info.turboMhz = 4500;
        }
        info.matchedKnownSku = true;
        return info;
    }
    info.gen = 1;
    info.cores = halfLogical;
    info.baseMhz = 4000;
    info.turboMhz = 4500;
    info.matchedKnownSku = false;
    return info;
}

R84CpuScalerInfo r84GetScaler390(const std::string &brand,
                                 bool isAdl,
                                 int logicalCpus,
                                 R84S08S09Policy policy) {
    R84CpuScalerInfo info;
    // BUG S08-B1: Original get_scaler_390 (0x4f0990) calls itself infinitely
    // whenever isit_adl() returns true -> stack exhaustion!
    if (isAdl) {
        if (policy == R84S08S09Policy::FaithfulElfReplay) {
            info.error = -ELOOP;
            info.legacyAdlInfiniteRecursionWitnessed = true;
        } else {
            info.error = -ENOTSUP;
            info.adlRecursionGuarded = true;
        }
        return info;
    }

    struct Client390Entry {
        const char *tag;
        int gen;
        int cores;
        int turboMhz;
        int baseMhz;
        int tpc;
    };
    // Exact entries verified from 0x4f0a20..0x4f0f96 (low dword = gen, high = cores;
    // qword+8 low dword = turboMhz, high dword = baseMhz; dword+0x10 = tpc).
    static const Client390Entry kTable[] = {
        {"8350",   0,  4, 4000, 4000, 1},
        {"8600",   1,  6, 4300, 4100, 1},
        {"8700",   2,  6, 4700, 4300, 2},
        {"9350",   3,  4, 4600, 4400, 1},
        {"9600",   4,  6, 4600, 4300, 1},
        {"9700",   5,  8, 4900, 4600, 1},
        {"9900KS", 7,  8, 5000, 5000, 2},
        {"9900",   6,  8, 5000, 4700, 2},
        {"10350", 10,  4, 4800, 4600, 1},
        {"10600", 11,  6, 4800, 4500, 2},
        {"10650", 12,  6, 4800, 4500, 2},
        {"10700", 13,  8, 5100, 4700, 2},
        {"10800", 14,  8, 5100, 5000, 2},
        {"10850", 15, 10, 5200, 4800, 2},
        {"10900", 17, 10, 5300, 4900, 2},
        {"11900", 12,  8, 5300, 4800, 2},
        {"11700", 11,  8, 5000, 4600, 2},
        {"11600", 13,  6, 4900, 4600, 2}
    };
    for (std::size_t i = 0; i < sizeof(kTable) / sizeof(kTable[0]); ++i) {
        if (containsStr(brand, kTable[i].tag)) {
            info.gen = kTable[i].gen;
            info.cores = kTable[i].cores;
            info.baseMhz = kTable[i].baseMhz;
            info.turboMhz = kTable[i].turboMhz;
            info.threadsPerCore = kTable[i].tpc;
            info.matchedKnownSku = true;
            return info;
        }
    }

    const int halfLogical = logicalCpus > 0 ? (logicalCpus / 2) : 0;
    if (containsStr(brand, "0000")) {
        info.threadsPerCore = 2;
        info.matchedKnownSku = true;
        if (halfLogical == 8) {
            info.gen = 9;
            info.cores = 8;
            info.turboMhz = 5000;
            info.baseMhz = 4300;
        } else if (logicalCpus >= 16) {
            info.gen = 9;
            info.cores = halfLogical;
            info.turboMhz = 4700;
            info.baseMhz = 4200;
        } else {
            info.gen = 8;
            info.cores = halfLogical;
            info.turboMhz = 4300;
            info.baseMhz = 4100;
        }
        return info;
    }

    info.gen = 7;
    info.cores = halfLogical;
    info.baseMhz = 4300;
    info.turboMhz = 4700;
    info.threadsPerCore = 2;
    info.matchedKnownSku = false;
    return info;
}

R84EcLoadlineReading r84ReadEcLoadlineComet(int vrmType,
                                            R8EcTransport *ec,
                                            int vrmDirectLevel) {
    R84EcLoadlineReading res;
    if (ec) {
        std::uint8_t raw = 0;
        const int rc = ec->readEcRamByte(0u, 0xf1u, raw);
        if (rc != 0) {
            res.error = rc;
            return res;
        }
        res.rawEcF1 = raw;
    }

    // Verified jump table @ 0x1646464 (cases 0..8) and CSWTCH.1093..1096:
    static const double kVrm6926[6] = {1.475, 1.09, 0.97, 0.7275, 0.485, 0.2425};
    static const double kVrm132[3]  = {0.585, 0.39, 0.195};
    static const double kVrm2960[6] = {1.435, 1.09, 0.999, 0.726, 0.454, 0.363};
    static const double kVrm2100[6] = {1.45,  1.09, 0.97,  0.727, 0.485, 0.242};

    switch (vrmType) {
    case 2: // EC-RAM ladder A (0x3bea58)
        if (res.rawEcF1 > 0x14u)      { res.level = 1; res.mohm = 1.705; }
        else if (res.rawEcF1 > 0x0du) { res.level = 2; res.mohm = 1.485; }
        else if (res.rawEcF1 > 0x0bu) { res.level = 3; res.mohm = 1.1; }
        else if (res.rawEcF1 > 0x06u) { res.level = 4; res.mohm = 0.99; }
        else if (res.rawEcF1 > 0x04u) { res.level = 5; res.mohm = 0.715; }
        else if (res.rawEcF1 > 0x02u) { res.level = 6; res.mohm = 0.495; }
        else if (res.rawEcF1 > 0x00u) { res.level = 7; res.mohm = 0.165; }
        else                          { res.level = 8; res.mohm = 0.0; }
        break;
    case 3: // EC-RAM ladder B (0x3beaa8)
        if (res.rawEcF1 > 0xcdu)      { res.level = 1; res.mohm = 1.7; }
        else if (res.rawEcF1 > 0x9bu) { res.level = 2; res.mohm = 1.475; }
        else if (res.rawEcF1 > 0x89u) { res.level = 3; res.mohm = 1.09; }
        else if (res.rawEcF1 > 0x67u) { res.level = 4; res.mohm = 0.97; }
        else if (res.rawEcF1 > 0x45u) { res.level = 5; res.mohm = 0.7275; }
        else if (res.rawEcF1 > 0x23u) { res.level = 6; res.mohm = 0.485; }
        else if (res.rawEcF1 > 0x00u) { res.level = 7; res.mohm = 0.2425; }
        else                          { res.level = 8; res.mohm = 0.0; }
        break;
    case 4: // EC-RAM ladder C (0x3beaf0)
        if (res.rawEcF1 > 0x47u)      { res.level = 1; res.mohm = 1.7; }
        else if (res.rawEcF1 > 0x3cu) { res.level = 2; res.mohm = 1.475; }
        else if (res.rawEcF1 > 0x35u) { res.level = 3; res.mohm = 1.09; }
        else if (res.rawEcF1 > 0x2bu) { res.level = 4; res.mohm = 0.97; }
        else if (res.rawEcF1 > 0x20u) { res.level = 5; res.mohm = 0.7275; }
        else if (res.rawEcF1 > 0x15u) { res.level = 6; res.mohm = 0.485; }
        else if (res.rawEcF1 > 0x00u) { res.level = 7; res.mohm = 0.2425; }
        else                          { res.level = 8; res.mohm = 0.0; }
        break;
    case 5: // vrm6926::rd_ll
        if (vrmDirectLevel <= 1) { res.level = 1; res.mohm = 1.7; }
        else if (vrmDirectLevel <= 7) { res.level = vrmDirectLevel; res.mohm = kVrm6926[vrmDirectLevel - 2]; }
        else { res.level = 8; res.mohm = 0.0; }
        break;
    case 6: // vrm132::rd_ll
        if (vrmDirectLevel <= 1) { res.level = 1; res.mohm = 0.78; }
        else if (vrmDirectLevel <= 4) { res.level = vrmDirectLevel; res.mohm = kVrm132[vrmDirectLevel - 2]; }
        else { res.level = 5; res.mohm = 0.0; }
        break;
    case 7: // vrm2960::rd_ll
        if (vrmDirectLevel <= 1) { res.level = 1; res.mohm = 1.65; }
        else if (vrmDirectLevel <= 7) { res.level = vrmDirectLevel; res.mohm = kVrm2960[vrmDirectLevel - 2]; }
        else { res.level = 8; res.mohm = 0.0; }
        break;
    case 8: // vrm2100::rd_ll
        if (vrmDirectLevel <= 1) { res.level = 1; res.mohm = 1.7; }
        else if (vrmDirectLevel <= 7) { res.level = vrmDirectLevel; res.mohm = kVrm2100[vrmDirectLevel - 2]; }
        else { res.level = 8; res.mohm = 0.0; }
        break;
    default: // 0, 1, or >8
        res.level = 4;
        res.mohm = 0.99;
        break;
    }
    return res;
}

// ============================================================================
// S08 Class 1: diesense (0x7e38a0)
// ============================================================================

const std::vector<double> &r84DieSenseC1() {
    static const std::vector<double> kC1 = {
        -380.9941307275999,
         0.08041013205364107,
        -0.134315068418505,
        14.0898542493497,
        14.16161061929336
    };
    return kC1;
}

const std::vector<double> &r84DieSenseC2() {
    static const std::vector<double> kC2 = {
        -565739.93524542,
         466.0715525197296,
        -0.1045539216256313,
        -10.67030774933556,
         2.437593659628535,
        -0.1437980224992516,
        -0.0001283123035851543,
         9.357395476831803,
         0.8460125454841361,
         1.969020912895566e-05,
        -1.114208770189564e-07,
        -1.193318124734269,
         0.8710580162443334,
        -1.009450911330585e-09,
         1.176662289353878e-09,
         0.04879073605768409,
         0.3752606664122486
    };
    return kC2;
}

const std::vector<double> &r84DieSenseC3() {
    static const std::vector<double> kC3 = {
        -6.291582374714636,
         0.01605110417365882,
        -0.03727272726920294,
         2.368507128330198,
         1.460457538977494
    };
    return kC3;
}

R84DieSensePredictor::R84DieSensePredictor(R84S08S09Policy policy)
    : policy_(policy) {}

R84DieSenseResult R84DieSensePredictor::predict(const R84DieSenseInputs &inputs) const {
    R84DieSenseResult res;
    res.resolvedInputs = inputs;
    if (!std::isfinite(inputs.acdcLoadlineMohm) ||
        !std::isfinite(inputs.vrmLoadlineMohm) ||
        !std::isfinite(inputs.coolerScore)) {
        res.status.error = -EINVAL;
        res.status.detail = "Non-finite Die Sense input";
        return res;
    }
    if (inputs.freqMhz > 50000u || inputs.vidMv > 50000u ||
        inputs.cores > 1024u || inputs.threadsPerCore > 16u ||
        std::fabs(inputs.coolerScore) > 100000.0 ||
        inputs.acdcLoadlineMohm < 0.0 || inputs.acdcLoadlineMohm > 1000.0 ||
        inputs.vrmLoadlineMohm < 0.0 || inputs.vrmLoadlineMohm > 1000.0) {
        res.status.error = -ERANGE;
        res.status.detail = "Die Sense input out of physical range";
        return res;
    }

    const std::vector<double> x = {
        static_cast<double>(inputs.freqMhz),
        inputs.coolerScore,
        static_cast<double>(inputs.cores),
        static_cast<double>(inputs.threadsPerCore)
    };

    double rawR1 = 0.0;
    double rawR2 = 0.0;
    double rawR3 = 0.0;
    r84CalculateVolt(x, r84DieSenseC1(), rawR1);
    r84CalculateVolt(x, r84DieSenseC3(), rawR3);

    // BUG S08-B2: Original ELF passed an unpopulated empty vector to
    // calculate_volt_new(empty, c2), always returning c2[0] = -565739.935 -> clamped 0.
    // SafeHardwareWrite populates poly4 = get_polyx(x, 4) (16 features matching c2[1..16]).
    if (policy_ == R84S08S09Policy::FaithfulElfReplay) {
        const std::vector<double> emptyVec;
        r84CalculateVolt(emptyVec, r84DieSenseC2(), rawR2);
    } else {
        const std::vector<double> poly4 = r84GetPolyX(x, 4);
        r84CalculateVolt(poly4, r84DieSenseC2(), rawR2);
    }

    int r1Int = 0;
    int r3Int = 0;
    if (!tryDoubleToInt(rawR1, r1Int) || !tryDoubleToInt(rawR3, r3Int) ||
        !std::isfinite(rawR2)) {
        res.status.error = -ERANGE;
        res.status.detail = "Die Sense intermediate result out of integer range";
        return res;
    }

    res.r1Linear = std::max(0, r1Int);
    res.r2Poly = rawR2;
    res.r3LowFreq = r3Int;

    int currentA = 0;
    if (inputs.freqMhz <= 4499u) {
        res.branchTaken = 1;
        const std::int64_t avg13 =
            (static_cast<std::int64_t>(res.r3LowFreq) +
             static_cast<std::int64_t>(res.r1Linear)) / 2;
        if (!tryDoubleToInt(static_cast<double>(avg13) * 0.777, currentA)) {
            res.status.error = -ERANGE;
            res.status.detail = "Die Sense branch-1 current out of integer range";
            return res;
        }
    } else if (inputs.freqMhz <= 5200u && inputs.cores <= 10u && inputs.coolerScore <= 450.0) {
        res.branchTaken = 2;
        if (policy_ == R84S08S09Policy::FaithfulElfReplay) {
            res.legacyEmptyC2HalvingWitnessed = true;
        }
        int r2Clamped = 0;
        if (res.r2Poly > 0.0) {
            if (!tryDoubleToInt(res.r2Poly, r2Clamped)) {
                res.status.error = -ERANGE;
                res.status.detail = "Die Sense polynomial current out of integer range";
                return res;
            }
        }
        const std::int64_t sumR =
            static_cast<std::int64_t>(r2Clamped) + static_cast<std::int64_t>(res.r1Linear);
        currentA = static_cast<int>(sumR >> 1);
    } else {
        res.branchTaken = 3;
        currentA = res.r1Linear;
    }

    if (currentA < 5) {
        currentA = 5;
        res.currentFloorApplied = true;
    }
    res.predictedCurrentA = currentA;
    const double dieSenseD =
        static_cast<double>(inputs.vidMv) -
        inputs.vrmLoadlineMohm * static_cast<double>(currentA) +
        inputs.acdcLoadlineMohm * static_cast<double>(currentA);
    if (!tryDoubleToInt(dieSenseD, res.predictedDieSenseMv)) {
        res.status.error = -ERANGE;
        res.status.detail = "Die Sense predicted voltage out of integer range";
        return res;
    }

    std::ostringstream oss;
    oss << "Predicted Die Sense Voltage\n"
        << "@ Heavy Non AVX Prime95\n"
        << "TVB Voltage Optimization Disabled\n"
        << res.predictedDieSenseMv << "mv\n\n"
        << "Predicted Current at that state\n"
        << res.predictedCurrentA << "A";
    res.formattedOutput = oss.str();
    res.status.detail = "Die Sense prediction computed";
    return res;
}

R84DieSenseResult R84DieSensePredictor::predictFromStrings(
    const R84DieSenseStringInputs &strings) const {
    R84DieSenseInputs parsed;
    R84DieSenseResult errRes;
    if (!parseUnsignedOrDefault(strings.freqMhz, 5000u, parsed.freqMhz) ||
        !parseUnsignedOrDefault(strings.vidMv, 1250u, parsed.vidMv) ||
        !parseDoubleOrDefault(strings.acdcLoadlineMohm, 0.99, parsed.acdcLoadlineMohm) ||
        !parseDoubleOrDefault(strings.vrmLoadlineMohm, 0.99, parsed.vrmLoadlineMohm) ||
        !parseUnsignedOrDefault(strings.cores, 10u, parsed.cores) ||
        !parseUnsignedOrDefault(strings.threadsPerCore, 2u, parsed.threadsPerCore) ||
        !parseDoubleOrDefault(strings.coolerScore, 163.0, parsed.coolerScore)) {
        errRes.status.error = -EINVAL;
        errRes.status.detail = "Invalid numeric Die Sense input field";
        return errRes;
    }
    return predict(parsed);
}

// ============================================================================
// S08 Class 2: eff_cal (0x806270) -- All 10 Verified ELF Benchmark Formulas
// ============================================================================

const std::vector<const char *> &r84EffBenchmarkNames() {
    static const std::vector<const char *> kNames = {
        "Cinebench R11.5",
        "Cinebench R15",
        "Geekbench 3 Multi",
        "GPUPi 1B",
        "Pifast",
        "Superpi 1M",
        "Superpi 32M",
        "WPrime 32M",
        "WPrime 1024M",
        "X265 4K"
    };
    return kNames;
}

bool r84EffIsTimeBased(R84EffBenchmark bench) {
    const int idx = static_cast<int>(bench);
    return idx >= 3 && idx <= 8;
}

const std::vector<double> &r84EffWPrime1024mLongCoefs() {
    // Exact 18-element f80 table from .rodata @ 0x1676580..0x1676690.
    static const std::vector<double> kCoefs = {
         1.071674358,
         7.056498568,
         3148.435915,
        -0.001188508,
         0.077478117,
         0.000161933,
        -0.000192571,
        -0.007549582,
         0.017279031,
         0.094537536,
         17.95800899,
        -24.91532846,
        -11199365.51,
         0.00021404,
        -2.72e-05,
        -1.03e-08,
         1.12e-13,
        -0.003925984
    };
    return kCoefs;
}

R84EffEvaluator::R84EffEvaluator(R84S08S09Policy policy)
    : policy_(policy) {}

R84EffResult R84EffEvaluator::evaluate(const R84EffInputs &inputs) const {
    R84EffResult res;
    const int benchIdx = static_cast<int>(inputs.benchmark);
    if (benchIdx < 0 || benchIdx > 9) {
        res.status.error = -EINVAL;
        res.status.detail = "Invalid eff_cal benchmark index";
        return res;
    }

    const bool timeBased = r84EffIsTimeBased(inputs.benchmark);
    // Exact eff_cal::on_pushButton_clicked (0x80a240:104-159): empty frequency field is
    // rejected as "Missing Param!" on score-based benchmarks (0..2, 9), while time-based
    // benchmarks (3..8) allow empty frequency into cal_* (guarded by S08-B3 below).
    const bool missingScore = !timeBased &&
                              (!inputs.hasScoreField || !inputs.hasCoresField || !inputs.hasFreqField);
    const bool missingTime = timeBased &&
                             ((!inputs.hasMinutesField && !inputs.hasSecondsField) ||
                              !inputs.hasCoresField);
    if (missingScore || missingTime) {
        res.status.error = -EINVAL;
        res.status.showsDialog = true;
        res.status.dialogTitle = "Error";
        res.status.dialogText = "Missing Param!";
        res.status.detail = "Missing required score/time/cores input";
        return res;
    }

    // Critical ELF behavior: ALL 10 cal_* methods immediately return without output
    // when vendor != 0 (AMD path unimplemented).
    if (inputs.vendor != R84EffVendor::Intel) {
        res.amdUnimplementedNoOp = true;
        res.status.detail = "AMD efficiency evaluation is unimplemented (no-op)";
        return res;
    }

    const double totalSec = timeBased ? (inputs.minutes * 60.0 + inputs.seconds) : 0.0;
    res.totalSeconds = totalSec;

    if (!std::isfinite(inputs.score) || !std::isfinite(inputs.minutes) ||
        !std::isfinite(inputs.seconds) || !std::isfinite(totalSec)) {
        res.status.error = -EINVAL;
        res.status.showsDialog = true;
        res.status.dialogTitle = "Error";
        res.status.dialogText = "Missing Param!";
        return res;
    }

    // BUG S08-B3: Original on_pushButton_clicked failed to validate freq == 0
    // (or empty freq lineEdit), causing div-by-zero / inf / NaN inside cal_*.
    const bool needsCoresDiv = (benchIdx == 0 || benchIdx == 1 || benchIdx == 2 ||
                                benchIdx == 3 || benchIdx == 7 || benchIdx == 8 ||
                                benchIdx == 9);
    const bool zeroFreq = (!inputs.hasFreqField || inputs.freqMhz == 0u);
    const bool zeroDivisor = zeroFreq || (timeBased && totalSec <= 0.0) ||
                             (needsCoresDiv && inputs.cores == 0u);
    if (zeroDivisor) {
        if (policy_ == R84S08S09Policy::FaithfulElfReplay) {
            res.legacyZeroFreqUnguardedWitnessed = zeroFreq;
            res.status.error = -EDOM;
            res.status.detail = "Original ELF unguarded zero divisor witnessed (aborted safely)";
        } else {
            res.zeroFreqGuarded = zeroFreq;
            res.status.error = -EINVAL;
            res.status.showsDialog = true;
            res.status.dialogTitle = "Error";
            res.status.dialogText = "Missing Param!";
            res.status.detail = "Guarded zero frequency/cores/time divisor (S08-B3 fix)";
        }
        return res;
    }

    const double S = timeBased ? totalSec : inputs.score;
    const double F = static_cast<double>(inputs.freqMhz);
    const double C = static_cast<double>(inputs.cores);
    double eff = 0.0;

    switch (inputs.benchmark) {
    case R84EffBenchmark::CinebenchR11_5: { // cal_r11_5 (0x808a50)
        const double sf = S / F;
        const double sfc = S / (F * C);
        // Exact x87 tie-break (0x808bb8..0x808bc2): ELF computes sfc in 80-bit long double
        // and compares against f64(0.0011) (0.00110000000000000005759...L > 44.0L/40000.0L).
        // Use std::fma(kR115Thresh, F * C, -S) > 0.0 so platforms where long double is 64-bit
        // IEEE double (MSVC, macOS arm64) preserve the exact higher-precision tie-break sign.
        static const double kR115Thresh = 0.0011;
        const double denom = F * C;
        const bool belowR115Thresh =
            (denom > 0.0 && std::isfinite(denom))
                ? (std::fma(kR115Thresh, denom, -S) > 0.0)
                : (sfc < kR115Thresh);
        std::vector<double> v = {S, F, sf, sfc, C};
        if (belowR115Thresh) {
            v.push_back(F * F);
            v.push_back(sfc * sfc);
            static const std::vector<double> kCoefsA = {
                -0.547406492, -0.003757001, 2.23e-05, 21.30761586,
                 3257.646308, 0.003138939, -6.65e-10, -1482857.139
            };
            r84CalculateVolt(v, kCoefsA, eff);
        } else {
            static const std::vector<double> kCoefsB = {
                 0.009432284, -0.004193234, 1.64e-05, 32.5770655,
                 1454.867169, -0.001814745
            };
            r84CalculateVolt(v, kCoefsB, eff);
        }
        break;
    }
    case R84EffBenchmark::CinebenchR15: { // cal_r15 (0x808520)
        const double sf = S / F;
        const double sfc = S / (F * C);
        std::vector<double> v = {S, F, sf, sfc, C};
        if (sfc > 0.02) {
            v.push_back(sfc * sfc);
            static const std::vector<double> kCoefsA = {
                 0.613335786, -1.52e-05, 1.21e-05, -0.241269576,
                -10.66550349,  0.020333951, 286.8129552
            };
            r84CalculateVolt(v, kCoefsA, eff);
        } else {
            static const std::vector<double> kCoefsB = {
                -0.301041948, -1.53e-05, 1.2e-05, -0.2839899,
                 21.73413055,  0.022741859
            };
            r84CalculateVolt(v, kCoefsB, eff);
        }
        break;
    }
    case R84EffBenchmark::Geekbench3Multi: { // cal_gb3 (0x807080)
        const double sf = S / F;
        const double sfc = S / (F * C);
        const std::vector<double> v = {
            S, F, sf, sfc, C, std::pow(sf, 2.0), std::pow(sf, 3.0)
        };
        static const std::vector<double> kCoefs = {
             0.894794246, 1.17e-07, -5.66e-06, 0.032771672,
             0.121858516, -0.027738119, -0.00034755, 8.72e-06
        };
        r84CalculateVolt(v, kCoefs, eff);
        break;
    }
    case R84EffBenchmark::GpuPi1B: { // cal_gpupi (0x807d50)
        const double invS = 1.0 / S;
        const double invF = 1.0 / F;
        const double v2 = invS / invF;
        const double v3 = S / (C / F);
        const std::vector<double> v = {
            invS, invF, v2, v3, S, F, C, 1.0, 1.0,
            std::pow(invS, 2.0), std::pow(invS, 3.0),
            v3 * v3, F * F
        };
        static const std::vector<double> kCoefs = {
             2.535268578,  88.15385175, -6433.050073, -0.009435768,
             9.77e-08,    -0.000384619, -7.8e-05,      7.14e-05,
            -0.04459028,  -0.058146068, -974.5209636,  8577.232418,
            -8.53e-15,     1.87e-09
        };
        double raw = 0.0;
        r84CalculateVolt(v, kCoefs, raw);
        eff = compressFractionByTen(raw);
        break;
    }
    case R84EffBenchmark::PiFast: { // cal_pifast (0x805c60)
        const double ref = 1.0 / ((F * 0.11710671466480545) / 7462.0);
        eff = ref / S;
        break;
    }
    case R84EffBenchmark::SuperPi1M: { // cal_spi1m (0x805da0)
        const double ref = 1.0 / ((F * 0.20811611214128586) / 7472.0);
        eff = ref / S;
        break;
    }
    case R84EffBenchmark::SuperPi32M: { // cal_spi32m (0x805ee0)
        const double ref = 1.0 / ((F * 0.004055128334268446) / 7461.0);
        eff = ref / S;
        break;
    }
    case R84EffBenchmark::WPrime32M: { // cal_wprime32m (0x809040)
        const double invS = 1.0 / S;
        const double invF = 1.0 / F;
        const double v2 = invS / invF;
        const double v3 = invS / (C / F);
        std::vector<double> v = {invS, invF, v2, v3, S, F, C};
        if (invF <= 0.00031) {
            v.push_back(invF * invF);
            v.push_back(v3 * v3);
            v.push_back(std::pow(v3, 3.0));
            v.push_back(F * F);
            static const std::vector<double> kCoefsLong = {
                 1.08707688,  0.244266822, -5383.850955, -6.44e-05,
                 0.006195596, 0.0003161,   -5.34e-05,     0.028876477,
                 7909617.74, -6.4e-06,      3.28e-09,    -2.62e-08
            };
            r84CalculateVolt(v, kCoefsLong, eff);
        } else {
            static const std::vector<double> kCoefsShort = {
                 6.109266009, 0.679161161, -14667.48461, -9.24e-05,
                 0.001938631, 0.006264518, -0.000609714,  0.011976246
            };
            r84CalculateVolt(v, kCoefsShort, eff);
        }
        break;
    }
    case R84EffBenchmark::WPrime1024M: { // cal_wprime1024m (0x8097f0)
        const double invS = 1.0 / S;
        const double invF = 1.0 / F;
        const double v2 = invS / invF;
        const double v3 = invS / (C / F);
        std::vector<double> v = {invS, invF, v2, v3, S, F, C, 1.0, 1.0};
        double raw = 0.0;
        if (v3 <= 32.0 && invF >= 0.00015) {
            v.push_back(std::pow(invS, 2.0));
            v.push_back(std::pow(invS, 3.0));
            const double invSOverF = invS / F;
            v.push_back(invSOverF * invSOverF);
            v.push_back(std::pow(v3, 2.0));
            v.push_back(std::pow(v3, 3.0));
            v.push_back(std::pow(F, 2.0));
            v.push_back(std::pow(F, 3.0));
            v.push_back(1.0);
            r84CalculateVolt(v, r84EffWPrime1024mLongCoefs(), raw);
        } else {
            static const std::vector<double> kCoefsShort = {
                 4.189566571,  11.82164457, -7511.042004, -0.001204086,
                 0.052885402,  3.03e-05,    -0.000452458, -0.009565692,
                -0.020383784,  0.048330676
            };
            r84CalculateVolt(v, kCoefsShort, raw);
        }
        eff = compressFractionByTen(raw);
        break;
    }
    case R84EffBenchmark::X265_4K: { // cal_x265_4k (0x807630)
        const double sf = S / F;
        const double sfc = S / (F * C);
        std::vector<double> v = {S, F, sf, sfc, C};
        if (sfc <= 0.0008) {
            v.push_back(std::pow(S, 2.0));
            v.push_back(std::pow(S, 3.0));
            v.push_back(std::pow(sfc, 2.0));
            v.push_back(std::pow(sfc, 3.0));
            static const std::vector<double> kCoefsLong = {
                 0.229725335, 0.003258099, 7.96e-06, 8.39760331,
                 1541.995326, -0.006093498, -3.97e-05, 2.38e-07,
                 305589.2732, -1052929963.0
            };
            r84CalculateVolt(v, kCoefsLong, eff);
        } else {
            static const std::vector<double> kCoefsShort = {
                 0.693502942, 0.001458571, 5.88e-06, 49.16675337,
                 555.74107, -0.025766581
            };
            r84CalculateVolt(v, kCoefsShort, eff);
        }
        break;
    }
    }

    if (!std::isfinite(eff)) {
        res.status.error = -ERANGE;
        res.status.showsDialog = true;
        res.status.dialogTitle = "Error";
        res.status.dialogText = "Result Overflow!";
        res.status.detail = "Non-finite efficiency result rejected";
        return res;
    }

    res.computed = true;
    res.efficiency = eff;
    res.formattedOutput = "Efficiency is " + formatDoubleG6(eff);
    res.status.detail = "Efficiency evaluated";
    return res;
}

// ============================================================================
// S08 Class 3: intelvf (0x8f90e0)
// ============================================================================

R84IntelVfController::R84IntelVfController(R8LowLevelBus &bus,
                                           R8EcTransport *ec,
                                           R8SampleSource &sampler,
                                           const R84IntelVfConfig &config,
                                           R84S08S09Policy policy)
    : bus_(bus),
      ec_(ec),
      sampler_(sampler),
      config_(config),
      policy_(policy),
      sampled_(false),
      lastTrueVidMv_(0),
      lastCurrentA_(0),
      lastBaseFreqMhz_(4000),
      lastVrmLevel_(4),
      lastVrmLlMohm_(0.99) {}

int R84IntelVfController::waitOcMailboxReady(std::uint64_t &replyOut,
                                             bool allowClockCancelBypass) {
    replyOut = 0;
    const unsigned maxPolls =
        (config_.maxOcMailboxPolls > 0u) ? config_.maxOcMailboxPolls : 1u;
    for (unsigned attempt = 0; attempt < maxPolls; ++attempt) {
        std::uint64_t val = 0;
        int rc = bus_.msrRead(0u, kMsrOcMailbox, val);
        if (rc != 0) return rc;
        if ((val & kOcMailboxRunBusyMask) == 0u) {
            replyOut = val;
            return 0;
        }
        if (attempt + 1u < maxPolls && config_.ocMailboxPollDelayUs > 0u) {
            rc = bus_.clock().delayUs(config_.ocMailboxPollDelayUs);
            if (rc != 0 && !allowClockCancelBypass) return rc;
        }
    }
    return -ETIMEDOUT;
}

int R84IntelVfController::ocMailboxRead(std::uint32_t cmd, std::uint32_t &dataOut) {
    dataOut = 0;
    const std::uint64_t req = static_cast<std::uint64_t>(cmd) << 32u;
    int rc = bus_.msrWrite(0u, kMsrOcMailbox, req);
    if (rc != 0) return rc;
    std::uint64_t reply = 0;
    if (policy_ == R84S08S09Policy::SafeHardwareWrite) {
        rc = waitOcMailboxReady(reply, false);
    } else {
        rc = bus_.msrRead(0u, kMsrOcMailbox, reply);
    }
    if (rc != 0) return rc;
    dataOut = static_cast<std::uint32_t>(reply & 0xffffffffu);
    return 0;
}

int R84IntelVfController::ocMailboxWrite(std::uint32_t cmd,
                                         std::uint32_t data,
                                         bool isRestore) {
    const std::uint64_t req = (static_cast<std::uint64_t>(cmd) << 32u) |
                              static_cast<std::uint64_t>(data);
    int rc = bus_.msrWrite(0u, kMsrOcMailbox, req);
    if (rc != 0) return rc;
    if (policy_ == R84S08S09Policy::SafeHardwareWrite) {
        std::uint64_t reply = 0;
        return waitOcMailboxReady(reply, isRestore);
    }
    return 0;
}

R84IntelVfSampleTrace R84IntelVfController::runSamplePass() {
    return config_.isAdl ? sampleAdl() : samplePreAdl();
}

R84IntelVfSampleTrace R84IntelVfController::sampleAdl() {
    R84IntelVfSampleTrace trace;
    trace.usedAdlPath = true;

    if (!std::isfinite(config_.acLlMohm) || !std::isfinite(config_.dcLlMohm)) {
        trace.error = -EINVAL;
        return trace;
    }
    if (std::fabs(config_.acLlMohm) > 1000.0 || std::fabs(config_.dcLlMohm) > 1000.0) {
        trace.error = -ERANGE;
        return trace;
    }
    const int intelRc = r8RequireIntelCpu(bus_);
    if (intelRc != 0) {
        trace.error = intelRc;
        return trace;
    }

    // Confirm get_scaler_390 is NEVER called recursively on ADL (S08-B1).
    const R84CpuScalerInfo guardCheck = r84GetScaler390(
        config_.brandString, true, config_.logicalThreads, policy_);
    trace.scaler390AdlGuarded = guardCheck.adlRecursionGuarded;

    const R84EcLoadlineReading ll = r84ReadEcLoadlineComet(
        5, ec_, config_.vrmDirectLevel);
    if (ll.error != 0) {
        trace.error = ll.error;
        return trace;
    }
    trace.vrmLevel = ll.level;
    trace.vrmLlMohm = ll.mohm;

    const std::array<int, 8> &fusedRef =
        (config_.fused1Ad[0] != 0) ? config_.fused1Ad : config_.live1Ad;
    trace.baseFreqMhz = fusedRef[0] * 100;
    int allCoreRatio = fusedRef[0];
    for (int i = 7; i >= 0; --i) {
        if (fusedRef[static_cast<std::size_t>(i)] != 0) {
            allCoreRatio = fusedRef[static_cast<std::size_t>(i)];
            break;
        }
    }

    const std::array<int, 8> kLow35 = {{0x23, 0x23, 0x23, 0x23, 0x23, 0x23, 0x23, 0x23}};

    // RAII hardware restore guard: guarantees MSR 0x1AD, MSR 0x650, EC (4,3),
    // and OC mailbox domains 0/5/2/0x18 are ALWAYS restored even on mid-loop
    // -ECANCELED, sampler error, or RUN_BUSY timeout.
    struct AdlRestoreGuard {
        R84IntelVfController &self;
        R84IntelVfSampleTrace &trace;
        const std::array<int, 8> &low35;
        bool ecModified = false;
        bool msr1AdModified = false;
        bool msr650Modified = false;
        bool domain0Saved = false;
        bool domain5Saved = false;
        bool domain2Saved = false;
        bool misc18Saved = false;
        bool restored = false;

        AdlRestoreGuard(R84IntelVfController &s,
                        R84IntelVfSampleTrace &t,
                        const std::array<int, 8> &l)
            : self(s), trace(t), low35(l) {}

        int restoreAll(bool isRollback) {
            if (restored) return 0;
            restored = true;
            int firstErr = 0;
            const auto recordErr = [&firstErr](int r) {
                if (firstErr == 0 && r != 0) firstErr = r;
            };
            const bool anythingModified =
                ecModified || msr1AdModified || msr650Modified ||
                domain0Saved || domain5Saved || domain2Saved || misc18Saved;

            if (msr1AdModified) {
                recordErr(self.bus_.msrWrite(0u, kMsrTurboRatio1Ad, pack8Ratios(low35)));
            }
            if (ecModified && self.ec_) {
                recordErr(self.ec_->writeEcRamByte(4u, 3u, 1u));
            }
            if (msr1AdModified) {
                recordErr(self.bus_.msrWrite(0u, kMsrTurboRatio1Ad, pack8Ratios(self.config_.live1Ad)));
            }
            if (msr650Modified) {
                recordErr(self.bus_.msrWrite(0u, kMsrAtomRatio650, pack8Ratios(self.config_.live650)));
            }
            // BUG S08-B4 (0x8fa581..0x8fa59d):
            // Original ELF writes savedDomain5 to 0x80000011 (domain 0!), then immediately
            // overwrites 0x80000011 with savedDomain0, leaving domain 5 permanently cleared!
            // SafeHardwareWrite restores savedDomain5 to 0x80000511.
            if (domain5Saved) {
                if (self.policy_ == R84S08S09Policy::FaithfulElfReplay) {
                    trace.restoredDomain5Cmd = kOcCmdDomain0Write;
                    trace.domain5RestoredIntact = false;
                    trace.legacyDomain5RestoreCorruptedWitnessed = true;
                    recordErr(self.ocMailboxWrite(kOcCmdDomain0Write, trace.savedDomain5, isRollback));
                } else {
                    trace.restoredDomain5Cmd = kOcCmdDomain5Write;
                    trace.domain5RestoredIntact = true;
                    recordErr(self.ocMailboxWrite(kOcCmdDomain5Write, trace.savedDomain5, isRollback));
                }
            }
            if (domain0Saved) {
                recordErr(self.ocMailboxWrite(kOcCmdDomain0Write, trace.savedDomain0, isRollback));
            }
            if (misc18Saved) {
                recordErr(self.ocMailboxWrite(kOcCmdMiscWrite, trace.savedMisc18, isRollback));
            }
            if (domain2Saved) {
                recordErr(self.ocMailboxWrite(kOcCmdDomain2Write, trace.savedDomain2, isRollback));
            }
            if (isRollback && anythingModified) {
                trace.rollbackRestored = true;
            }
            return firstErr;
        }

        ~AdlRestoreGuard() {
            if (!restored) {
                restoreAll(true);
            }
        }
    } guard(*this, trace, kLow35);

    // EC setup: Wr_ECRAM(2, 4, 0), Rd_ECRAM(5, 4) -> if 1, Wr_ECRAM(3, 4, 0).
    std::uint8_t ec5 = config_.ecRamBank4Off5;
    if (ec_) {
        int rc = ec_->writeEcRamByte(4u, 2u, 0u);
        if (rc != 0) { trace.error = rc; return trace; }
        rc = ec_->readEcRamByte(4u, 5u, ec5);
        if (rc != 0) { trace.error = rc; return trace; }
        if (ec5 == 1u) {
            rc = ec_->writeEcRamByte(4u, 3u, 0u);
            if (rc != 0) { trace.error = rc; return trace; }
            guard.ecModified = true;
        }
    }

    // Set Wr1AD(0x23 x 8)
    int rc = bus_.msrWrite(0u, kMsrTurboRatio1Ad, pack8Ratios(kLow35));
    if (rc != 0) { trace.error = rc; return trace; }
    guard.msr1AdModified = true;

    // Save & clear OC mailbox domains 0, 5, 2, and misc 0x18/0x19.
    if ((rc = ocMailboxRead(kOcCmdDomain0Read, trace.savedDomain0)) != 0) {
        trace.error = rc; return trace;
    }
    guard.domain0Saved = true;
    if ((rc = ocMailboxWrite(kOcCmdDomain0Write, trace.savedDomain0 & 0xffe000ffu)) != 0) {
        trace.error = rc; return trace;
    }

    if ((rc = ocMailboxRead(kOcCmdDomain5Read, trace.savedDomain5)) != 0) {
        trace.error = rc; return trace;
    }
    guard.domain5Saved = true;
    if ((rc = ocMailboxWrite(kOcCmdDomain5Write, trace.savedDomain5 & 0xffe000ffu)) != 0) {
        trace.error = rc; return trace;
    }

    if ((rc = ocMailboxRead(kOcCmdDomain2Read, trace.savedDomain2)) != 0) {
        trace.error = rc; return trace;
    }
    guard.domain2Saved = true;
    if ((rc = ocMailboxWrite(kOcCmdDomain2Write, trace.savedDomain2 & 0xffe00000u)) != 0) {
        trace.error = rc; return trace;
    }

    if ((rc = ocMailboxRead(kOcCmdMiscRead, trace.savedMisc18)) != 0) {
        trace.error = rc; return trace;
    }
    guard.misc18Saved = true;
    if ((rc = ocMailboxWrite(kOcCmdMiscWrite, trace.savedMisc18 | 0x1cu)) != 0) {
        trace.error = rc; return trace;
    }

    // Set fused base ratio on 1AD & low ratio 8 on 650 before sampling.
    std::array<int, 8> baseRatios;
    baseRatios.fill(fusedRef[0]);
    const std::array<int, 8> kAtom8 = {{8, 8, 8, 8, 8, 8, 8, 8}};
    if ((rc = bus_.msrWrite(0u, kMsrTurboRatio1Ad, pack8Ratios(baseRatios))) != 0) {
        trace.error = rc;
        return trace;
    }
    if ((rc = bus_.msrWrite(0u, kMsrAtomRatio650, pack8Ratios(kAtom8))) != 0) {
        trace.error = rc;
        return trace;
    }
    guard.msr650Modified = true;

    // Deterministic 80 x 100ms sampling loop (replaces keep1 + main_loop threads).
    std::int64_t vidSum = 0;
    std::int64_t currSum = 0;
    const unsigned kSamples = 80u;
    for (unsigned i = 0; i < kSamples; ++i) {
        int vid = 0;
        int curr = 0;
        if ((rc = sampler_.sampleVidMv(i, vid)) != 0 ||
            (rc = sampler_.sampleCurrentA(i, curr)) != 0 ||
            (rc = bus_.clock().delayUs(100000u)) != 0) {
            trace.error = rc;
            return trace;
        }
        vidSum += vid;
        currSum += curr;
        trace.virtualDelayUs += 100000u;
    }
    trace.sampleCount = kSamples;
    trace.avgVidMv = static_cast<int>(vidSum / static_cast<std::int64_t>(kSamples));
    trace.avgCurrentA = static_cast<int>(currSum / static_cast<std::int64_t>(kSamples));

    // Normal-path restore via the same guard so normal & abort paths stay 100% consistent.
    rc = guard.restoreAll(false);
    if (rc != 0) {
        trace.error = rc;
        return trace;
    }

    const double trueVidD =
        static_cast<double>(trace.avgVidMv) +
        static_cast<double>(trace.avgCurrentA) * config_.dcLlMohm;
    if (!tryDoubleToInt(trueVidD, trace.trueVidMv)) {
        trace.error = -ERANGE;
        return trace;
    }

    // 14 features pushed into this+0x110 (0x8fa7d6..0x8fa9e0):
    // [5] = coolerScore (this+0x1d0, default 163), [6] = pCoreCount (this+0x1e4).
    const double baseD = static_cast<double>(trace.baseFreqMhz);
    const double tvidD = trace.trueVidMv != 0 ? static_cast<double>(trace.trueVidMv) : 1.0;
    const double tvidAvxD = (trace.trueVidMv + 20) != 0 ? static_cast<double>(trace.trueVidMv + 20) : 1.0;
    const int htFlag = (config_.physicalCores < config_.logicalThreads) ? 2 : 1;
    const int genFlag = (config_.intelPrefix > 10) ? 2 : 1;
    trace.features14 = {
        0.0,
        baseD / tvidD,
        baseD / tvidAvxD,
        baseD,
        static_cast<double>(allCoreRatio * 100),
        config_.coolerScore,
        static_cast<double>(config_.pCoreCount),
        static_cast<double>(htFlag),
        static_cast<double>(trace.vrmLevel),
        static_cast<double>(config_.intelPrefix),
        static_cast<double>(config_.intelSuffix),
        static_cast<double>(genFlag),
        1.0,
        static_cast<double>(config_.eCoreCount)
    };

    lastTrueVidMv_ = trace.trueVidMv;
    lastCurrentA_ = trace.avgCurrentA;
    lastBaseFreqMhz_ = trace.baseFreqMhz;
    lastVrmLevel_ = trace.vrmLevel;
    lastVrmLlMohm_ = trace.vrmLlMohm;
    sampled_ = true;
    return trace;
}

R84IntelVfSampleTrace R84IntelVfController::samplePreAdl() {
    R84IntelVfSampleTrace trace;
    trace.usedAdlPath = false;

    if (!std::isfinite(config_.acLlMohm) || !std::isfinite(config_.dcLlMohm)) {
        trace.error = -EINVAL;
        return trace;
    }
    if (std::fabs(config_.acLlMohm) > 1000.0 || std::fabs(config_.dcLlMohm) > 1000.0) {
        trace.error = -ERANGE;
        return trace;
    }
    const int intelRc = r8RequireIntelCpu(bus_);
    if (intelRc != 0) {
        trace.error = intelRc;
        return trace;
    }

    // Pre-ADL remaps vrmType 1 -> 2 (checkvrm remap) and uses get_scaler_390 safely.
    const int effectiveVrmType = (config_.vrmType == 1) ? 2 : config_.vrmType;
    const R84EcLoadlineReading ll = r84ReadEcLoadlineComet(
        effectiveVrmType, ec_, config_.vrmDirectLevel);
    if (ll.error != 0) {
        trace.error = ll.error;
        return trace;
    }
    trace.vrmLevel = ll.level;
    trace.vrmLlMohm = ll.mohm;

    const R84CpuScalerInfo scaler = r84GetScaler390(
        config_.brandString, false, config_.logicalThreads, policy_);
    if (scaler.error != 0) {
        trace.error = scaler.error;
        return trace;
    }
    trace.baseFreqMhz = scaler.baseMhz;

    const std::array<int, 8> kLow35 = {{0x23, 0x23, 0x23, 0x23, 0x23, 0x23, 0x23, 0x23}};

    // Pre-ADL CPUs lack E-core Domain 5 (0x80000510/0x80000511); ELF intelvf::get_items
    // (0x8fb220:140-152) explicitly guards Domain 5 with if (isit_adl()).
    // RAII guard restores EC bank 4 OV-mode, MSR 0x1AD, and Domains 0/2/0x18 cleanly.
    struct PreAdlRestoreGuard {
        R84IntelVfController &self;
        R84IntelVfSampleTrace &trace;
        const std::array<int, 8> &low35;
        bool ecModified = false;
        bool msr1AdModified = false;
        bool domain0Saved = false;
        bool domain2Saved = false;
        bool misc18Saved = false;
        bool restored = false;

        PreAdlRestoreGuard(R84IntelVfController &s,
                           R84IntelVfSampleTrace &t,
                           const std::array<int, 8> &l)
            : self(s), trace(t), low35(l) {}

        int restoreAll(bool isRollback) {
            if (restored) return 0;
            restored = true;
            int firstErr = 0;
            const auto recordErr = [&firstErr](int r) {
                if (firstErr == 0 && r != 0) firstErr = r;
            };
            const bool anythingModified =
                ecModified || msr1AdModified || domain0Saved || domain2Saved || misc18Saved;

            if (msr1AdModified) {
                recordErr(self.bus_.msrWrite(0u, kMsrTurboRatio1Ad, pack8Ratios(low35)));
            }
            if (ecModified && self.ec_) {
                recordErr(self.ec_->writeEcRamByte(4u, 3u, 1u));
            }
            if (msr1AdModified) {
                recordErr(self.bus_.msrWrite(0u, kMsrTurboRatio1Ad, pack8Ratios(self.config_.live1Ad)));
            }
            if (domain0Saved) {
                recordErr(self.ocMailboxWrite(kOcCmdDomain0Write, trace.savedDomain0, isRollback));
            }
            if (misc18Saved) {
                recordErr(self.ocMailboxWrite(kOcCmdMiscWrite, trace.savedMisc18, isRollback));
            }
            if (domain2Saved) {
                recordErr(self.ocMailboxWrite(kOcCmdDomain2Write, trace.savedDomain2, isRollback));
            }
            if (isRollback && anythingModified) {
                trace.rollbackRestored = true;
            }
            return firstErr;
        }

        ~PreAdlRestoreGuard() {
            if (!restored) {
                restoreAll(true);
            }
        }
    } guard(*this, trace, kLow35);

    // Pre-ADL EC_RAM0 OV-mode setup (0x8fb220:125-138)
    std::uint8_t ec5 = config_.ecRamBank4Off5;
    if (ec_) {
        int ecRc = ec_->writeEcRamByte(4u, 2u, 0u);
        if (ecRc != 0) { trace.error = ecRc; return trace; }
        ecRc = ec_->readEcRamByte(4u, 5u, ec5);
        if (ecRc != 0) { trace.error = ecRc; return trace; }
        if (ec5 == 1u) {
            ecRc = ec_->writeEcRamByte(4u, 3u, 0u);
            if (ecRc != 0) { trace.error = ecRc; return trace; }
            guard.ecModified = true;
        }
    }

    int rc = bus_.msrWrite(0u, kMsrTurboRatio1Ad, pack8Ratios(kLow35));
    if (rc != 0) { trace.error = rc; return trace; }
    guard.msr1AdModified = true;

    if ((rc = ocMailboxRead(kOcCmdDomain0Read, trace.savedDomain0)) != 0) {
        trace.error = rc; return trace;
    }
    guard.domain0Saved = true;
    if ((rc = ocMailboxWrite(kOcCmdDomain0Write, trace.savedDomain0 & 0xffe000ffu)) != 0) {
        trace.error = rc; return trace;
    }

    // Domain 5 is NOT accessed on pre-ADL CPUs (guarded by isit_adl() in ELF 0x8fb220:140).
    trace.restoredDomain5Cmd = 0u;
    trace.domain5RestoredIntact = true;

    if ((rc = ocMailboxRead(kOcCmdDomain2Read, trace.savedDomain2)) != 0) {
        trace.error = rc; return trace;
    }
    guard.domain2Saved = true;
    if ((rc = ocMailboxWrite(kOcCmdDomain2Write, trace.savedDomain2 & 0xffe00000u)) != 0) {
        trace.error = rc; return trace;
    }

    if ((rc = ocMailboxRead(kOcCmdMiscRead, trace.savedMisc18)) != 0) {
        trace.error = rc; return trace;
    }
    guard.misc18Saved = true;
    if ((rc = ocMailboxWrite(kOcCmdMiscWrite, trace.savedMisc18 | 0x1cu)) != 0) {
        trace.error = rc; return trace;
    }

    const int baseRatio = std::max(1, trace.baseFreqMhz / 100);
    std::array<int, 8> baseRatios;
    baseRatios.fill(baseRatio);
    if ((rc = bus_.msrWrite(0u, kMsrTurboRatio1Ad, pack8Ratios(baseRatios))) != 0) {
        trace.error = rc; return trace;
    }

    std::int64_t vidSum = 0;
    std::int64_t currSum = 0;
    const unsigned kSamples = 80u;
    for (unsigned i = 0; i < kSamples; ++i) {
        int vid = 0;
        int curr = 0;
        if ((rc = sampler_.sampleVidMv(i, vid)) != 0 ||
            (rc = sampler_.sampleCurrentA(i, curr)) != 0 ||
            (rc = bus_.clock().delayUs(100000u)) != 0) {
            trace.error = rc;
            return trace;
        }
        vidSum += vid;
        currSum += curr;
        trace.virtualDelayUs += 100000u;
    }
    trace.sampleCount = kSamples;
    trace.avgVidMv = static_cast<int>(vidSum / static_cast<std::int64_t>(kSamples));
    trace.avgCurrentA = static_cast<int>(currSum / static_cast<std::int64_t>(kSamples));

    rc = guard.restoreAll(false);
    if (rc != 0) {
        trace.error = rc;
        return trace;
    }

    const double trueVidD =
        static_cast<double>(trace.avgVidMv) +
        static_cast<double>(trace.avgCurrentA) * config_.dcLlMohm;
    if (!tryDoubleToInt(trueVidD, trace.trueVidMv)) {
        trace.error = -ERANGE;
        return trace;
    }

    const double baseD = static_cast<double>(trace.baseFreqMhz);
    const double tvidD = trace.trueVidMv != 0 ? static_cast<double>(trace.trueVidMv) : 1.0;
    const double tvidAvxD = (trace.trueVidMv + 20) != 0 ? static_cast<double>(trace.trueVidMv + 20) : 1.0;
    const int htFlag = (config_.physicalCores < config_.logicalThreads) ? 2 : 1;
    const int genFlag = (config_.intelPrefix > 10) ? 2 : 1;
    const int allCoreMhz = (scaler.turboMhz > 0) ? scaler.turboMhz : trace.baseFreqMhz;
    trace.features14 = {
        0.0,
        baseD / tvidD,
        baseD / tvidAvxD,
        baseD,
        static_cast<double>(allCoreMhz),
        config_.coolerScore,
        static_cast<double>(config_.pCoreCount),
        static_cast<double>(htFlag),
        static_cast<double>(trace.vrmLevel),
        static_cast<double>(config_.intelPrefix),
        static_cast<double>(config_.intelSuffix),
        static_cast<double>(genFlag),
        1.0,
        static_cast<double>(config_.eCoreCount)
    };

    lastTrueVidMv_ = trace.trueVidMv;
    lastCurrentA_ = trace.avgCurrentA;
    lastBaseFreqMhz_ = trace.baseFreqMhz;
    lastVrmLevel_ = trace.vrmLevel;
    lastVrmLlMohm_ = trace.vrmLlMohm;
    sampled_ = true;
    return trace;
}

R84IntelVfPlotResult R84IntelVfController::plotCurve(bool avx) {
    R84IntelVfPlotResult res;
    res.avx = avx;

    if (!std::isfinite(config_.acLlMohm) || !std::isfinite(config_.dcLlMohm)) {
        res.status.error = -EINVAL;
        res.status.detail = "Non-finite AC/DC loadline configuration";
        return res;
    }
    if (std::fabs(config_.acLlMohm) > 1000.0 || std::fabs(config_.dcLlMohm) > 1000.0) {
        res.status.error = -ERANGE;
        res.status.detail = "AC/DC loadline configuration out of physical range";
        return res;
    }
    {
        std::string vendor;
        const int intelRc = r8RequireIntelCpu(bus_, &vendor);
        if (intelRc != 0) {
            res.status.error = intelRc;
            res.status.detail = "Intel VF refused on non-Intel CPU (" +
                                (vendor.empty() ? std::string("unknown") : vendor) + ")";
            return res;
        }
    }

    // ELF runs sampling TWICE separated by usleep(8000) when not yet sampled.
    if (!sampled_) {
        res.pass1 = runSamplePass();
        if (res.pass1.error != 0) {
            res.status.error = res.pass1.error;
            res.status.detail = "Intel VF pass 1 failed";
            return res;
        }
        const int delayRc = bus_.clock().delayUs(8000u);
        if (delayRc != 0) {
            res.status.error = delayRc;
            return res;
        }
        res.pass2 = runSamplePass();
        if (res.pass2.error != 0) {
            res.status.error = res.pass2.error;
            res.status.detail = "Intel VF pass 2 failed";
            return res;
        }
        res.totalVirtualDelayUs = res.pass1.virtualDelayUs + 8000u + res.pass2.virtualDelayUs;
    }

    const int effVrmType = config_.isAdl ? 5 : ((config_.vrmType == 1) ? 2 : config_.vrmType);
    const R84EcLoadlineReading ll = r84ReadEcLoadlineComet(
        effVrmType, ec_, config_.vrmDirectLevel);
    if (ll.error != 0) {
        res.status.error = ll.error;
        return res;
    }
    const double vrmLlEff = std::max(0.1, ll.mohm);
    const int avxBonusMv = avx ? 20 : 0;

    // BUG S08-B5 (0x8fceee..0x8fcd43 & 0x8fde12..0x8fdc63):
    // Original ELF uses an uninitialized stack int [rsp+0xbc] added to true_vid
    // and then carries v_die back into [rsp+0xbc] across all 16 sweep steps!
    // SafeHardwareWrite zero-initializes the accumulator at each frequency step.
    int acc = (policy_ == R84S08S09Policy::FaithfulElfReplay)
                  ? config_.legacyUninitStackSeed
                  : 0;
    if (policy_ == R84S08S09Policy::FaithfulElfReplay) {
        res.legacyUninitStackAccWitnessed = true;
    }

    const R84DieSensePredictor currPredictor(R84S08S09Policy::SafeHardwareWrite);
    const unsigned predCores = static_cast<unsigned>(std::max(1, config_.physicalCores));
    const unsigned predTpc = (config_.physicalCores > 0 && config_.logicalThreads > config_.physicalCores) ? 2u : 1u;

    res.curve.reserve(16u);
    for (int f = 4000; f <= 5500; f += 100) {
        const int stepAcc = (policy_ == R84S08S09Policy::FaithfulElfReplay) ? acc : 0;
        // D12-M1: In SafeHardwareWrite, evaluate the verified diesense-shared C1/C2/C3 current
        // regression at each sweep frequency f so the curve varies realistically instead of flatlining
        // (ELF intelvf::get_current 0x8f93b0 evaluated the same C1/C2/C3 vectors then discarded them).
        int stepCurrentA = lastCurrentA_;
        if (policy_ == R84S08S09Policy::SafeHardwareWrite) {
            R84DieSenseInputs dsIn;
            dsIn.freqMhz = static_cast<unsigned>(f);
            dsIn.vidMv = static_cast<unsigned>(std::max(0, lastTrueVidMv_));
            dsIn.acdcLoadlineMohm = std::max(0.0, config_.acLlMohm);
            dsIn.vrmLoadlineMohm = std::max(0.0, vrmLlEff);
            dsIn.cores = predCores;
            dsIn.threadsPerCore = predTpc;
            dsIn.coolerScore = config_.coolerScore;
            const R84DieSenseResult dsRes = currPredictor.predict(dsIn);
            if (dsRes.status.error == 0) {
                stepCurrentA = dsRes.predictedCurrentA;
            }
        }
        const std::int64_t baseVid64 =
            static_cast<std::int64_t>(stepAcc) +
            static_cast<std::int64_t>(lastTrueVidMv_) +
            static_cast<std::int64_t>(avxBonusMv);
        const double vVidD =
            static_cast<double>(baseVid64) -
            static_cast<double>(stepCurrentA) * config_.acLlMohm;
        int vVid = 0;
        if (!tryDoubleToInt(vVidD, vVid)) {
            res.status.error = -ERANGE;
            res.status.detail = "Intel VF curve VID out of integer range";
            return res;
        }
        if (vVid < kMinVidClampMv) {
            vVid = kMinVidClampMv;
        }
        const double vDieD =
            static_cast<double>(vVid) -
            static_cast<double>(stepCurrentA) * vrmLlEff;
        int vDie = 0;
        if (!tryDoubleToInt(vDieD, vDie)) {
            res.status.error = -ERANGE;
            res.status.detail = "Intel VF curve Die Sense voltage out of integer range";
            return res;
        }
        if (policy_ == R84S08S09Policy::FaithfulElfReplay) {
            acc = vDie;
        }
        R84IntelVfPoint pt;
        pt.freqMhz = f;
        pt.vidMv = vVid;
        pt.dieSenseMv = vDie;
        res.curve.push_back(pt);
    }

    std::ostringstream oss;
    oss << "AC LL is " << formatDoubleG6(config_.acLlMohm) << "\n"
        << "DC LL is " << formatDoubleG6(config_.dcLlMohm) << "\n"
        << "VRM LL is Level " << ll.level << " : " << formatDoubleG6(ll.mohm) << "MOhm\n"
        << "True VID is " << lastTrueVidMv_ << "mv\n"
        << (avx ? "Plotting estimated AVX VF Curve..."
                : "Plotting estimated Non AVX VF Curve...");
    res.logText = oss.str();
    res.status.detail = avx ? "AVX VF curve plotted" : "Non-AVX VF curve plotted";
    return res;
}

// ============================================================================
// S08 Class 4: hedt_query (0x830470)
// ============================================================================

const std::vector<const char *> &r84HedtScalerItems() {
    static const std::vector<const char *> kItems = {
        "No Scaler", "7800", "7820", "7900", "7920", "7940", "7960", "7980",
        "9800", "9820", "9900", "9920", "9940", "9960", "9980",
        "CLX ES10c", "CLX ES18c", "10900", "10920", "10940", "10980"
    };
    return kItems;
}

int r84HedtSelectCoolerBoard(const std::string &mobo) {
    // Mirrors get_outputs 0x83276f..0x832809 & 0x8330f0 verbatim:
    // "OMEGA" is probed and discarded; "PRIME" -> 2; "VII" -> 1;
    // "EDITION" -> 0 unless "ENCO" is also present; "ENCO" -> 1.
    const bool hasOmega = containsStr(mobo, "OMEGA");
    (void)hasOmega; // Discarded in original ELF
    const bool hasVii = containsStr(mobo, "VII");
    const bool hasPrime = containsStr(mobo, "PRIME");
    const bool hasEdition = containsStr(mobo, "EDITION");
    const bool hasEnco = containsStr(mobo, "ENCO");

    int cls = 0;
    if (hasPrime) {
        cls = 2;
    } else if (hasVii) {
        cls = 1;
    }
    if (hasEdition) {
        cls = hasEnco ? 1 : 0;
    } else if (hasEnco) {
        cls = 1;
    }
    return cls;
}

std::string r84HedtCoolerCsvPath(int boardClass, bool includeDirectoryPrefix) {
    if (boardClass == 1) {
        return includeDirectoryPrefix ? "HEDT_EQ/cooler_R7e.csv" : "cooler_R7e.csv";
    }
    if (boardClass == 2) {
        return includeDirectoryPrefix ? "HEDT_EQ/cooler_strix.csv" : "cooler_strix.csv";
    }
    return "HEDT_EQ/cooler.csv";
}

std::uint8_t r84HedtExpectedBiosRecog(const std::string &cpuBrand, int logicalCpus) {
    // Exact ELF _Z16correctbiosrecog... (0x4f1150..0x4f146d): 21 Intel X299 CPU brand SKUs + "0000" ES.
    struct BiosSkuEntry {
        const char *tag;
        std::uint8_t code;
    };
    static const BiosSkuEntry kSkuTable[] = {
        {"7800",  0x01u},
        {"7820",  0x02u},
        {"7900",  0x03u},
        {"7920",  0x04u},
        {"7940",  0x05u},
        {"7960",  0x06u},
        {"7980",  0x07u},
        {"9800",  0x08u},
        {"9900",  0x09u},
        {"9920",  0x0au},
        {"9940",  0x0bu},
        {"9960",  0x0cu},
        {"9980",  0x0du},
        {"9990",  0x11u},
        {"9820",  0x0fu},
        {"10980", 0x10u},
        {"10900", 0x11u},
        {"10920", 0x12u},
        {"10940", 0x13u},
        {"10960", 0x14u}
    };
    std::uint8_t code = 0x00u;
    for (std::size_t i = 0; i < sizeof(kSkuTable) / sizeof(kSkuTable[0]); ++i) {
        if (containsStr(cpuBrand, kSkuTable[i].tag)) {
            code = kSkuTable[i].code;
        }
    }
    if (containsStr(cpuBrand, "0000")) {
        const int halfLogical = logicalCpus / 2;
        if (halfLogical == 10) return 0x15u;
        if (halfLogical == 18) return 0x16u;
    }
    return code;
}

namespace {

double hedtRatioDiv(int numerator, int denominator, R84S08S09Policy policy) {
    const double safeDen = static_cast<double>(denominator != 0 ? denominator : 1);
    const double q = static_cast<double>(numerator) / safeDen;
    // SA-04: SafeHardwareWrite uses full floating-point division; FaithfulElfReplay
    // reproduces ELF idiv truncation via std::trunc without integer-division truncation bugs.
    return (policy == R84S08S09Policy::FaithfulElfReplay) ? std::trunc(q) : q;
}

void extractHedtScalerPairs(const std::vector<std::vector<double>> &scalerMat,
                            int scalerIndex,
                            double &avxP0, double &avxP1,
                            double &perCoreP0, double &perCoreP1,
                            double &nonAvxP0, double &nonAvxP1,
                            double &vP0, double &vP1) {
    avxP0 = 0.0;     avxP1 = 1.0;
    perCoreP0 = 0.0; perCoreP1 = 1.0;
    nonAvxP0 = 0.0;  nonAvxP1 = 1.0;
    vP0 = 0.0;       vP1 = 1.0;
    // Exact ELF scaler.csv 8-row layout (0x832922..0x832aac):
    //   [0,1] AVX, [2,3] Per-Core, [4,5] All-Core Non-AVX, [6,7] V (Voltage).
    if (scalerMat.size() >= 8u && !scalerMat[0].empty()) {
        const std::size_t col = (scalerIndex >= 0 &&
                                 static_cast<std::size_t>(scalerIndex) < scalerMat[0].size())
                                    ? static_cast<std::size_t>(scalerIndex)
                                    : 0u;
        if (scalerMat[0].size() > col && scalerMat[1].size() > col &&
            scalerMat[2].size() > col && scalerMat[3].size() > col &&
            scalerMat[4].size() > col && scalerMat[5].size() > col &&
            scalerMat[6].size() > col && scalerMat[7].size() > col) {
            avxP0 = scalerMat[0][col];
            avxP1 = scalerMat[1][col];
            perCoreP0 = scalerMat[2][col];
            perCoreP1 = scalerMat[3][col];
            nonAvxP0 = scalerMat[4][col];
            nonAvxP1 = scalerMat[5][col];
            vP0 = scalerMat[6][col];
            vP1 = scalerMat[7][col];
        }
    }
}

std::vector<std::vector<double>> buildHedtQueryVector(
    std::size_t qRows,
    const R84HedtQueryInputs &inputs,
    int resolvedCoolerScore,
    R84S08S09Policy policy) {
    // Exact ELF hedt_query::get_outputs dynamic q[0..22] layout (0x8329a2..0x832aac):
    //   q[2..5] = q[17] = 100.0
    //   q[7]  = targetFreqMhz
    //   q[9]  = targetFreqMhz - p0FreqMhz
    //   q[11] = worstCoreVidMv
    //   q[12] = p0FreqMhz / worstCoreVidMv
    //   q[13] = avgCoreVidMv
    //   q[14] = p0FreqMhz / avgCoreVidMv
    //   q[15] = p0FreqMhz
    //   q[16] = p1FreqMhz
    //   q[18] = numberCores
    //   q[19] = htEnabled ? 2.0 : 1.0
    //   q[20..22] = resolvedCoolerScore
    const std::size_t rows = std::max<std::size_t>(24u, qRows);
    std::vector<std::vector<double>> q(rows, std::vector<double>(1u, 1.0));
    q[2][0] = 100.0;
    q[3][0] = 100.0;
    q[4][0] = 100.0;
    q[5][0] = 100.0;
    q[7][0] = static_cast<double>(inputs.targetFreqMhz);
    q[9][0] = static_cast<double>(inputs.targetFreqMhz - inputs.p0FreqMhz);
    q[11][0] = static_cast<double>(inputs.worstCoreVidMv);
    q[12][0] = hedtRatioDiv(inputs.p0FreqMhz, inputs.worstCoreVidMv, policy);
    q[13][0] = static_cast<double>(inputs.avgCoreVidMv);
    q[14][0] = hedtRatioDiv(inputs.p0FreqMhz, inputs.avgCoreVidMv, policy);
    q[15][0] = static_cast<double>(inputs.p0FreqMhz);
    q[16][0] = static_cast<double>(inputs.p1FreqMhz);
    q[17][0] = 100.0;
    q[18][0] = static_cast<double>(inputs.numberCores);
    q[19][0] = (inputs.htEnabled != 0) ? 2.0 : 1.0;
    q[20][0] = static_cast<double>(resolvedCoolerScore);
    q[21][0] = static_cast<double>(resolvedCoolerScore);
    q[22][0] = static_cast<double>(resolvedCoolerScore);
    return q;
}

} // namespace

int r84GetValueVreq(const std::vector<std::vector<double>> &vMat,
                    std::vector<std::vector<double>> &query,
                    int freqMhz,
                    int p0FreqMhz,
                    int worstCoreVidMv,
                    R84S08S09Policy policy) {
    if (query.size() < 23u) {
        query.resize(24u, std::vector<double>(1u, 1.0));
    }
    // Exact ELF _ZN8Getvalue4vreq... (0x4f1a30..0x4f1ae0)
    query[0][0] = static_cast<double>(freqMhz);
    query[1][0] = static_cast<double>(freqMhz);
    query[7][0] = static_cast<double>(freqMhz);
    query[9][0] = static_cast<double>(freqMhz - p0FreqMhz);
    query[11][0] = static_cast<double>(worstCoreVidMv);
    query[12][0] = hedtRatioDiv(p0FreqMhz, worstCoreVidMv, policy);
    return r84GetOutput(vMat, query);
}

int r84GetValuePerCoreFreq(const std::vector<std::vector<double>> &percoreMat,
                           std::vector<std::vector<double>> &query,
                           int p0FreqMhz,
                           int coreVidMv,
                           R84S08S09Policy policy) {
    if (query.size() < 23u) {
        query.resize(24u, std::vector<double>(1u, 1.0));
    }
    // Exact ELF _ZN8Getvalue11percorefreq... (0x4f1bd0..0x4f1c50)
    query[11][0] = static_cast<double>(coreVidMv);
    query[12][0] = hedtRatioDiv(p0FreqMhz, coreVidMv, policy);
    return r84GetOutput(percoreMat, query);
}

R84HedtQueryController::R84HedtQueryController(R8CsvFileSource &csvSource,
                                               R8LowLevelBus *bus,
                                               R84S08S09Policy policy)
    : csv_(csvSource), bus_(bus), policy_(policy), perCoreSink_(nullptr) {}

R84HedtOutputsResult R84HedtQueryController::getOutputs(
    const R84HedtQueryInputs &inputs,
    const std::string &moboName) const {
    R84HedtOutputsResult res;
    res.coolerBoardClass = r84HedtSelectCoolerBoard(moboName);

    // BUG S08-B6 (0x833105): Original get_outputs() opens "cooler_R7e.csv" and
    // "cooler_strix.csv" WITHOUT the "HEDT_EQ/" directory prefix!
    const bool includePrefix = (policy_ == R84S08S09Policy::SafeHardwareWrite);
    res.coolerCsvRequested = r84HedtCoolerCsvPath(res.coolerBoardClass, includePrefix);
    if (!includePrefix && (res.coolerBoardClass == 1 || res.coolerBoardClass == 2)) {
        res.legacyMissingHedtEqPrefixWitnessed = true;
    }

    std::vector<std::vector<double>> scalerMat, spMat, avxMat, percoreMat, allcoreMat, vMat, coolerMat;
    int rc = 0;
    if ((rc = csv_.loadMatrix("HEDT_EQ/scaler.csv", scalerMat)) != 0 ||
        (rc = csv_.loadMatrix("HEDT_EQ/SP.csv", spMat)) != 0 ||
        (rc = csv_.loadMatrix("HEDT_EQ/AVX.csv", avxMat)) != 0 ||
        (rc = csv_.loadMatrix("HEDT_EQ/percore_freq.csv", percoreMat)) != 0 ||
        (rc = csv_.loadMatrix("HEDT_EQ/allcore_freq.csv", allcoreMat)) != 0 ||
        (rc = csv_.loadMatrix("HEDT_EQ/V.csv", vMat)) != 0 ||
        (rc = csv_.loadMatrix(res.coolerCsvRequested, coolerMat)) != 0) {
        res.status.error = rc;
        res.status.detail = "Failed to load HEDT_EQ CSV model: " + res.coolerCsvRequested;
        return res;
    }

    double avxP0 = 0.0, avxP1 = 1.0;
    double perCoreP0 = 0.0, perCoreP1 = 1.0;
    double nonAvxP0 = 0.0, nonAvxP1 = 1.0;
    double vP0 = 0.0, vP1 = 1.0;
    extractHedtScalerPairs(scalerMat, inputs.scalerIndex,
                           avxP0, avxP1, perCoreP0, perCoreP1, nonAvxP0, nonAvxP1, vP0, vP1);
    (void)perCoreP0;
    (void)perCoreP1;

    const std::size_t qRows = std::max<std::size_t>(
        24u, std::max(allcoreMat.size(), std::max(avxMat.size(), std::max(vMat.size(), spMat.size()))));
    int resolvedCooler = inputs.coolerScore;
    if (resolvedCooler <= 0) {
        std::vector<std::vector<double>> qCool = buildHedtQueryVector(qRows, inputs, 150, policy_);
        const int evalCooler = r84GetOutput(coolerMat, qCool);
        resolvedCooler = (evalCooler > 0) ? evalCooler : 150;
    }
    res.resolvedCoolerScore = resolvedCooler;

    const std::vector<std::vector<double>> q = buildHedtQueryVector(qRows, inputs, resolvedCooler, policy_);

    const int rawNonAvx = r84GetOutput(allcoreMat, q);
    const int rawAvx = r84GetOutput(avxMat, q);
    const int rawVolt = r84GetOutput(vMat, q);
    res.spScore = r84GetOutput(spMat, q);

    res.maxNonAvxMhz = r84ScaleLinear(rawNonAvx, nonAvxP0, nonAvxP1);
    res.maxAvxMhz = r84ScaleLinear(rawAvx, avxP0, avxP1);
    res.targetVoltageMv = r84ScaleLinear(rawVolt, vP0, vP1);

    std::ostringstream oss;
    oss << "Max-Non AVX Frequency is " << res.maxNonAvxMhz << "MHz.\n"
        << "Max AVX Frequency is " << res.maxAvxMhz << "MHz.\n"
        << "Voltage for Target Frequency is " << res.targetVoltageMv << "mv.";
    res.formattedOutput = oss.str();
    res.status.detail = "HEDT outputs computed";
    return res;
}

R84HedtVfCurveResult R84HedtQueryController::checkVfs(
    const R84HedtQueryInputs &inputs,
    const std::string &moboName) const {
    R84HedtVfCurveResult res;
    const int boardClass = r84HedtSelectCoolerBoard(moboName);
    // on_hedt_check_vfs_clicked always uses "HEDT_EQ/..." in ELF.
    res.coolerCsvRequested = r84HedtCoolerCsvPath(boardClass, true);

    std::vector<std::vector<double>> scalerMat, coolerMat, vMat;
    int rc = 0;
    if ((rc = csv_.loadMatrix("HEDT_EQ/scaler.csv", scalerMat)) != 0 ||
        (rc = csv_.loadMatrix(res.coolerCsvRequested, coolerMat)) != 0 ||
        (rc = csv_.loadMatrix("HEDT_EQ/V.csv", vMat)) != 0) {
        res.status.error = rc;
        res.status.detail = "Failed to load HEDT VF CSV assets";
        return res;
    }

    double avxP0 = 0.0, avxP1 = 1.0;
    double perCoreP0 = 0.0, perCoreP1 = 1.0;
    double nonAvxP0 = 0.0, nonAvxP1 = 1.0;
    double vP0 = 0.0, vP1 = 1.0;
    extractHedtScalerPairs(scalerMat, inputs.scalerIndex,
                           avxP0, avxP1, perCoreP0, perCoreP1, nonAvxP0, nonAvxP1, vP0, vP1);
    (void)avxP0; (void)avxP1; (void)perCoreP0; (void)perCoreP1; (void)nonAvxP0; (void)nonAvxP1;

    const std::size_t qRows = std::max<std::size_t>(24u, std::max(vMat.size(), coolerMat.size()));
    int resolvedCooler = inputs.coolerScore;
    if (resolvedCooler <= 0) {
        std::vector<std::vector<double>> qCool = buildHedtQueryVector(qRows, inputs, 150, policy_);
        const int evalCooler = r84GetOutput(coolerMat, qCool);
        resolvedCooler = (evalCooler > 0) ? evalCooler : 150;
    }
    res.coolerScore = resolvedCooler;

    std::vector<std::vector<double>> q = buildHedtQueryVector(qRows, inputs, resolvedCooler, policy_);
    res.vfPoints.reserve(15u);
    std::ostringstream oss;
    oss << "Cooler is " << res.coolerScore << "\n";
    for (int f = 4000; f <= 5400; f += 100) {
        const int rawMv = r84GetValueVreq(vMat, q, f, inputs.p0FreqMhz, inputs.worstCoreVidMv, policy_);
        const int mv = r84ScaleLinear(rawMv, vP0, vP1);
        res.vfPoints.push_back(std::make_pair(f, mv));
        oss << f << "MHz : " << mv << "mv\n";
    }
    res.formattedOutput = oss.str();
    res.status.detail = "HEDT 15-point VF sweep computed";
    return res;
}

void R84HedtQueryController::clearDisplays(std::string &outputDisplay,
                                           std::string &biosDisplay) const {
    outputDisplay.clear();
    biosDisplay.clear();
}

R84HedtX2999Result R84HedtQueryController::runX2999(
    R84HedtX2999Mode mode,
    const R84HedtQueryInputs &inputs,
    const R84HedtX2999Context &ctx,
    bool armedForWrite) {
    R84HedtX2999Result res;
    res.mode = mode;

    const R84HedtOutputsResult pred = getOutputs(inputs, ctx.moboName);
    if (pred.status.error != 0) {
        res.status = pred.status;
        return res;
    }

    res.coolerScore = pred.resolvedCoolerScore;
    res.predictedAllCoreMhz = pred.maxNonAvxMhz;
    res.predictedAvxMhz = pred.maxAvxMhz;
    res.spScore = pred.spScore;

    const int rAll = std::max(1, res.predictedAllCoreMhz / 100);
    const int avxRatioRounded = static_cast<int>(
        std::floor(static_cast<double>(res.predictedAvxMhz) / 100.0 + 0.5));
    res.predictedAvxOffset = std::max(0, rAll - avxRatioRounded);

    // Load percore_freq.csv & scaler.csv [2,3] to compute tiered 2c/4c/8c/allcore ratios
    // and sort cores by VID (matching ELF hedt_query::get_set_x2999 0x836040).
    std::vector<std::vector<double>> scalerMat, percoreMat, vMat;
    (void)csv_.loadMatrix("HEDT_EQ/scaler.csv", scalerMat);
    (void)csv_.loadMatrix("HEDT_EQ/percore_freq.csv", percoreMat);
    (void)csv_.loadMatrix("HEDT_EQ/V.csv", vMat);

    double avxP0 = 0.0, avxP1 = 1.0;
    double perCoreP0 = 0.0, perCoreP1 = 1.0;
    double nonAvxP0 = 0.0, nonAvxP1 = 1.0;
    double vP0 = 0.0, vP1 = 1.0;
    extractHedtScalerPairs(scalerMat, inputs.scalerIndex,
                           avxP0, avxP1, perCoreP0, perCoreP1, nonAvxP0, nonAvxP1, vP0, vP1);
    (void)avxP0; (void)avxP1; (void)nonAvxP0; (void)nonAvxP1;

    // Build [coreIndex, vidMv] table sorted by VID ascending (best silicon first).
    std::vector<std::vector<double>> sortedCores;
    const std::size_t nCores = !ctx.coreVidsMv.empty()
                                   ? ctx.coreVidsMv.size()
                                   : static_cast<std::size_t>(std::max(1, ctx.coreCount));
    sortedCores.reserve(nCores);
    for (std::size_t c = 0; c < nCores; ++c) {
        const int vid = (c < ctx.coreVidsMv.size()) ? ctx.coreVidsMv[c] : inputs.avgCoreVidMv;
        sortedCores.push_back({static_cast<double>(c), static_cast<double>(vid)});
    }
    (void)r84SortRows(sortedCores, 1u);

    auto tierVid = [&](std::size_t rankIdx) -> int {
        if (sortedCores.empty()) return inputs.worstCoreVidMv;
        const std::size_t idx = std::min(rankIdx, sortedCores.size() - 1u);
        return static_cast<int>(sortedCores[idx][1]);
    };

    const std::size_t qRows = std::max<std::size_t>(24u, std::max(percoreMat.size(), vMat.size()));
    std::vector<std::vector<double>> qTier = buildHedtQueryVector(qRows, inputs, res.coolerScore, policy_);
    auto evalTierRatio = [&](int coreVidMv, int floorRatio) -> int {
        if (percoreMat.empty()) return floorRatio;
        const int rawMhz = r84GetValuePerCoreFreq(percoreMat, qTier, inputs.p0FreqMhz, coreVidMv, policy_);
        const int scaledMhz = r84ScaleLinear(rawMhz, perCoreP0, perCoreP1);
        const int ratio = scaledMhz / 100;
        return (ratio >= floorRatio) ? ratio : floorRatio;
    };

    const int r8c = evalTierRatio(tierVid(7u), rAll);
    const int r4c = evalTierRatio(tierVid(3u), r8c);
    const int r2c = evalTierRatio(tierVid(1u), r4c);
    res.ratio2Core = r2c;
    res.ratio4Core = r4c;
    res.ratio8Core = r8c;
    res.ratioAllCore = rAll;

    if (mode == R84HedtX2999Mode::Predict) {
        // Exact ELF get_set_x2999 (0x836040:235-257): one integer VID per line ("\n"-delimited).
        std::ostringstream csvOut;
        for (std::size_t i = 0; i < ctx.coreVidsMv.size(); ++i) {
            csvOut << ctx.coreVidsMv[i] << "\n";
        }
        const int writeRc = csv_.writeText("vid.csv", csvOut.str());
        if (writeRc != 0) {
            res.status.error = writeRc;
            res.status.detail = "Failed to write vid.csv";
            return res;
        }
        res.vidCsvWritten = true;
        std::ostringstream oss;
        oss << "VID of CPU written to vid.csv\n"
            << "-------------Prediction---------------\n"
            << "SP: " << res.spScore << "\n"
            << "Cooler: " << res.coolerScore << "\n"
            << "2/4/8/All core load: "
            << (r2c * 100) << "/" << (r4c * 100) << "/" << (r8c * 100) << "/"
            << res.predictedAllCoreMhz << "MHz\n"
            << "-------------AI Optimized Settings---------------\n"
            << "Max Non-AVX: " << res.predictedAllCoreMhz << "MHz\n"
            << "Max AVX: " << res.predictedAvxMhz << "MHz\n"
            << "Target Voltage: " << pred.targetVoltageMv << "mv";
        res.outputDisplay = oss.str();
        res.status.detail = "HEDT X2999 mode 0 prediction completed";
        return res;
    }

    if (mode == R84HedtX2999Mode::ReadAndSet) {
        if (policy_ == R84S08S09Policy::SafeHardwareWrite && !armedForWrite) {
            res.writeBlockedBySafeGuard = true;
            res.status.error = -EPERM;
            res.status.detail = "HEDT X2999 mode 1 write blocked without explicit arm flag";
            return res;
        }
        if (!bus_) {
            res.status.error = -ENODEV;
            res.status.detail = "HEDT X2999 mode 1 requires R8LowLevelBus";
            return res;
        }
        {
            std::string vendor;
            const int intelRc = r8RequireIntelCpu(*bus_, &vendor);
            if (intelRc != 0) {
                res.status.error = intelRc;
                res.status.detail = "HEDT X2999 mode 1 refused on non-Intel CPU (" +
                                    (vendor.empty() ? std::string("unknown") : vendor) + ")";
                return res;
            }
        }

        // Optional per-core setup sequence (0x836040:1334-1907):
        // throttledown, percoreoverride_en, powerlimit, iccmax, sorted tiered 2+2+4+rem writes.
        if (perCoreSink_) {
            int sinkRc = perCoreSink_->throttleDown();
            if (sinkRc == 0) sinkRc = perCoreSink_->enablePerCoreOverride();
            if (sinkRc == 0) sinkRc = perCoreSink_->setPowerLimit();
            if (sinkRc == 0) sinkRc = perCoreSink_->setIccMax();
            if (sinkRc != 0) { res.status.error = sinkRc; return res; }
            for (std::size_t rank = 0; rank < sortedCores.size(); ++rank) {
                const int coreIdx = static_cast<int>(sortedCores[rank][0]);
                const int coreVid = static_cast<int>(sortedCores[rank][1]);
                const int tierRatio = (rank < 2u) ? r2c : ((rank < 4u) ? r4c : ((rank < 8u) ? r8c : rAll));
                const int rawV = r84GetValueVreq(vMat, qTier, tierRatio * 100, inputs.p0FreqMhz, coreVid, policy_);
                const int tierVoltMv = r84ScaleLinear(rawV, vP0, vP1);
                sinkRc = perCoreSink_->writeCoreVoltage(coreIdx, tierVoltMv, tierRatio);
                if (sinkRc == 0) sinkRc = perCoreSink_->writeCoreRatio(coreIdx, tierRatio);
                if (sinkRc == 0 && rank < 4u) sinkRc = perCoreSink_->writeCoreToAdapt(coreIdx);
                if (sinkRc != 0) { res.status.error = sinkRc; return res; }
            }
        }

        // Exact ELF get_set_x2999 (0x836040:2185-2189):
        // Pack asymmetric tiered {r2c, r4c, r8c, rAll, rAll, rAll, rAll, rAll} into MSR 0x1AD;
        // ELF NEVER writes MSR 0x1AE!
        const std::array<int, 8> ratioPack = {{r2c, r4c, r8c, rAll, rAll, rAll, rAll, rAll}};
        int rc = bus_->msrWrite(0u, kMsrTurboRatio1Ad, pack8Ratios(ratioPack));
        if (rc != 0) { res.status.error = rc; return res; }
        res.wroteMsr1Ad = true;
        res.wroteMsr1Ae = false;
        ++res.hwWritesPerformed;

        // Exact ELF _Z13set_avxoffsetj (0x37fcd0..0x37fce6):
        // AVX2 offset resides in bits [9:5] ((offset & 0x1f) << 5), cmd 0x8000001b on MSR 0x150.
        const std::uint64_t avxCmd = (0x8000001bULL << 32u) |
                                     static_cast<std::uint64_t>((res.predictedAvxOffset & 0x1f) << 5u);
        rc = bus_->msrWrite(0u, kMsrOcMailbox, avxCmd);
        if (rc != 0) { res.status.error = rc; return res; }
        ++res.hwWritesPerformed;

        res.outputDisplay = "Applied AI Optimized Settings to MSR 0x1AD (2c/4c/8c/allcore) & MSR 0x150 (AVX2).";
        res.status.detail = "HEDT X2999 mode 1 hardware write applied";
        return res;
    }

    // Mode 2: Read-only BIOS audit (check_bios_button1, 0x836040:2262-2296)
    const std::uint8_t expected = (ctx.expectedBiosRecog != 0u)
                                      ? ctx.expectedBiosRecog
                                      : r84HedtExpectedBiosRecog(ctx.cpuBrand, ctx.logicalCpus);
    res.biosEcRam45Match = (ctx.ecRam45Actual == expected);
    std::ostringstream audit;
    audit << (res.biosEcRam45Match ? "BIOS is correct in ECRAM 45.\n"
                                   : "BIOS is WRONG in ECRAM 45!!!\n")
          << "Predicted All-Core: " << res.predictedAllCoreMhz << "MHz\n"
          << "Predicted AVX Offset: " << res.predictedAvxOffset
          << " (Live: " << ctx.avxOffsetLive << ")";
    res.biosAuditDisplay = audit.str();
    res.status.detail = res.biosEcRam45Match ? "BIOS ECRAM 45 verified" : "BIOS ECRAM 45 mismatch";
    return res;
}

// ============================================================================
// S08 Class 5: intel_client (0x83f9f0)
// ============================================================================

R84IntelClientMeanResult r84IntelClientSortit(const std::vector<double> &vidSamples,
                                              R84S08S09Policy policy) {
    R84IntelClientMeanResult res;
    if (vidSamples.empty()) {
        if (policy == R84S08S09Policy::FaithfulElfReplay) {
            // Original 0x83ee70 executes 0.0 / 0.0 = NaN. Witness cleanly without
            // letting an unchecked NaN silently corrupt downstream integers.
            res.error = -EDOM;
            res.legacyEmptyMeanNanWitnessed = true;
            res.nonAvxMean = 0.0;
            res.avxMean = 0.0;
        } else {
            res.error = -ENODATA;
            res.emptyMeanGuarded = true;
            res.nonAvxMean = 0.0;
            res.avxMean = 0.0;
        }
        return res;
    }
    const double sum = r84SumRows(vidSamples);
    res.nonAvxMean = sum / static_cast<double>(vidSamples.size());
    res.avxMean = res.nonAvxMean + 20.0;
    return res;
}

R84IntelClientController::R84IntelClientController(R8LowLevelBus &bus,
                                                   R8SampleSource &sampler,
                                                   const R84IntelClientConfig &config,
                                                   R84S08S09Policy policy)
    : bus_(bus),
      sampler_(sampler),
      config_(config),
      policy_(policy) {
    initDefaultMatrices();
}

void R84IntelClientController::initDefaultMatrices() {
    matrices_.clear();
    matrices_.resize(kMatrixCount);
    // Clean default piecewise-linear matrices aligned to the exact 37-row ELF query layout
    // (pseudo-0x848610.json:287-310). Callers may inject trained ASUS matrices via setMatrix().
    for (std::size_t m = 0; m < kMatrixCount; ++m) {
        std::vector<std::vector<double>> mat(
            kMatrixRows, std::vector<double>(kMatrixCols, 0.0));
        for (std::size_t c = 0; c < kMatrixCols; ++c) {
            mat[0][c] = 10000.0;
            mat[1][c] = -10000.0;
            mat[2][c] = 10000.0;
            mat[3][c] = -10000.0;
            mat[4][c] = 10000.0;
            mat[5][c] = -10000.0;
            if (m == 0u) {        // 3-core max freq (MHz): P0 + cooler bonus
                mat[20][c] = 1.00;
                mat[22][c] = 0.60;
            } else if (m == 1u) { // 5-core max freq (MHz)
                mat[20][c] = 0.98;
                mat[22][c] = 0.50;
            } else if (m == 2u) { // 8-core max freq (MHz)
                mat[21][c] = 0.98;
                mat[22][c] = 0.40;
            } else if (m == 3u) { // Max Non-AVX freq (MHz)
                mat[21][c] = 1.02;
                mat[22][c] = 0.55;
            } else if (m == 4u) { // Max AVX freq (MHz)
                mat[21][c] = 0.96;
                mat[22][c] = 0.45;
            } else if (m == 5u) { // Max Cache freq (MHz)
                mat[21][c] = 0.90;
                mat[22][c] = 0.30;
            } else if (m == 6u) { // Non-AVX VMin curve (mV) vs q[7] freq & q[16] nonAvxMean
                mat[7][c] = 0.15;
                mat[16][c] = 0.45;
            } else if (m == 7u) { // AVX VMin curve (mV) vs q[7] freq & q[17] avxMean
                mat[7][c] = 0.16;
                mat[17][c] = 0.46;
            } else if (m == 8u) { // Cache VMin curve (mV) vs q[7] freq & q[16] nonAvxMean
                mat[7][c] = 0.13;
                mat[16][c] = 0.42;
            } else {              // Auxiliary matrices 9..11
                mat[7][c] = 0.15;
                mat[16][c] = 0.45;
            }
        }
        matrices_[m] = mat;
    }
}

int R84IntelClientController::setMatrix(std::size_t index,
                                        const std::vector<std::vector<double>> &mat) {
    if (index >= matrices_.size() || mat.size() < 7u || mat[0].empty()) {
        return -EINVAL;
    }
    matrices_[index] = mat;
    return 0;
}

R84S08S09Status R84IntelClientController::checkPlatformSupported() const {
    R84S08S09Status st;
    if (config_.isAmd) {
        st.error = -ENOTSUP;
        st.showsDialog = true;
        st.dialogTitle = "Error";
        st.dialogText = "Not Supported!";
        st.detail = "intel_client rejected AMD host (on_actionIntel_Client_triggered)";
    } else {
        st.detail = "Intel client host supported";
    }
    return st;
}

R84IntelClientGetResult R84IntelClientController::runGet() {
    R84IntelClientGetResult res;
    const R84S08S09Status plat = checkPlatformSupported();
    if (plat.error != 0) {
        res.status = plat;
        res.amdRejected = true;
        return res;
    }

    if (!std::isfinite(config_.coolerScore) || !std::isfinite(config_.loadline)) {
        res.status.error = -EINVAL;
        res.status.detail = "Non-finite intel_client coolerScore/loadline";
        return res;
    }
    int acloChecked = 0;
    if (std::fabs(config_.coolerScore) > 100000.0 ||
        std::fabs(config_.loadline) > 1000.0 ||
        !tryDoubleToInt(config_.loadline * 25.0, acloChecked)) {
        res.status.error = -ERANGE;
        res.status.detail = "intel_client coolerScore/loadline out of physical range";
        return res;
    }
    {
        std::string vendor;
        const int intelRc = r8RequireIntelCpu(bus_, &vendor);
        if (intelRc != 0) {
            res.amdRejected = true;
            res.status.error = intelRc;
            res.status.showsDialog = true;
            res.status.dialogTitle = "Error";
            res.status.dialogText = "Not Supported!";
            res.status.detail = "Intel Client refused on non-Intel CPU (" +
                                (vendor.empty() ? std::string("unknown") : vendor) + ")";
            return res;
        }
    }

    vidSamples_.clear();
    curveNonAvx_.clear();
    curveAvx_.clear();
    curveCache_.clear();

    // 100ms initial settle (0x84868b / 0x8480d9) + big_loop N x 2000us VID sampling.
    int rc = bus_.clock().delayUs(100000u);
    if (rc != 0) { res.status.error = rc; return res; }
    res.virtualDelayUs += 100000u;

    const std::array<int, 8> &fusedRef =
        (config_.fused1Ad[0] != 0) ? config_.fused1Ad : config_.live1Ad;
    std::array<int, 8> lockRatios;
    lockRatios.fill(fusedRef[0]);

    // RAII MSR 0x1AD restore guard: guarantees live1Ad is ALWAYS restored on
    // mid-loop -ECANCELED or sampler error.
    struct Client1AdRestoreGuard {
        R8LowLevelBus &bus;
        const std::array<int, 8> &live1Ad;
        R84IntelClientGetResult &res;
        bool armed = false;
        bool restored = false;

        Client1AdRestoreGuard(R8LowLevelBus &b,
                              const std::array<int, 8> &live,
                              R84IntelClientGetResult &r)
            : bus(b), live1Ad(live), res(r) {}

        int restore(bool isRollback) {
            if (!armed || restored) return 0;
            restored = true;
            const int r = bus.msrWrite(0u, 0x1ADu, pack8Ratios(live1Ad));
            if (isRollback) {
                res.rollbackRestored = true;
            }
            return r;
        }

        ~Client1AdRestoreGuard() {
            if (armed && !restored) {
                restore(true);
            }
        }
    } guard1Ad(bus_, config_.live1Ad, res);

    rc = bus_.msrWrite(0u, 0x1ADu, pack8Ratios(lockRatios));
    if (rc != 0) { res.status.error = rc; return res; }
    guard1Ad.armed = true;

    for (unsigned i = 0; i < config_.sampleCount; ++i) {
        int vid = 0;
        if ((rc = sampler_.sampleVidMv(i, vid)) != 0 ||
            (rc = bus_.clock().delayUs(2000u)) != 0) {
            res.status.error = rc;
            return res;
        }
        vidSamples_.push_back(static_cast<double>(vid));
        res.virtualDelayUs += 2000u;
    }

    // Restore live 1AD ratios after big_loop.
    rc = guard1Ad.restore(false);
    if (rc != 0) { res.status.error = rc; return res; }

    res.mean = r84IntelClientSortit(vidSamples_, policy_);
    if (res.mean.error != 0) {
        res.status.error = res.mean.error;
        res.status.detail = "intel_client sortit empty VID vector guarded";
        return res;
    }
    if (!std::isfinite(res.mean.nonAvxMean) || !std::isfinite(res.mean.avxMean)) {
        res.status.error = -ERANGE;
        res.status.detail = "Non-finite VID mean rejected";
        return res;
    }

    // Exact ELF intel_client::on_pushButton_clicked 37-row query vector (pseudo-0x848610.json:268-310):
    //   brand contains "0000" -> suffix = 625.0, else intelSuffix;
    //   genFlag = (isAdl || isRkl) ? 2.0 : 1.0;
    //   all rows initialized to 1.0 (npzero(37, 1.0)).
    int allCoreRatio = fusedRef[0];
    for (int i = 7; i >= 0; --i) {
        if (fusedRef[static_cast<std::size_t>(i)] != 0) {
            allCoreRatio = fusedRef[static_cast<std::size_t>(i)];
            break;
        }
    }
    const double p0Mhz = static_cast<double>(fusedRef[0] * 100);
    const double p1Mhz = static_cast<double>(allCoreRatio * 100);
    const double safeNonAvxMean = (std::fabs(res.mean.nonAvxMean) > 1e-9) ? res.mean.nonAvxMean : 1.0;
    const double safeAvxMean = (std::fabs(res.mean.avxMean) > 1e-9) ? res.mean.avxMean : 1.0;
    const double suffixVal = containsStr(config_.brandString, "0000")
                                 ? 625.0
                                 : static_cast<double>(config_.intelSuffix);
    const double genFlag = (config_.isAdl || config_.isRkl) ? 2.0 : 1.0;
    const double htFlag = (config_.logicalThreads > config_.pCoreCount) ? 2.0 : 1.0;

    std::vector<std::vector<double>> q(kMatrixRows, std::vector<double>(1u, 1.0));
    q[0][0] = 4500.0;
    q[1][0] = 4500.0;
    q[4][0] = config_.coolerScore;
    q[5][0] = config_.coolerScore;
    q[7][0] = 4500.0;
    q[8][0] = 4500.0;
    q[9][0] = 4500.0;
    q[10][0] = 4500.0 - p0Mhz;
    q[11][0] = 4500.0 - p0Mhz;
    q[12][0] = p0Mhz / safeNonAvxMean;
    q[13][0] = p0Mhz / safeAvxMean;
    q[16][0] = res.mean.nonAvxMean;
    q[17][0] = res.mean.avxMean;
    q[20][0] = p0Mhz;
    q[21][0] = p1Mhz;
    q[22][0] = config_.coolerScore;
    q[23][0] = static_cast<double>(config_.pCoreCount);
    q[24][0] = htFlag;
    q[29][0] = config_.loadline;
    q[32][0] = static_cast<double>(config_.intelPrefix);
    q[33][0] = suffixVal;
    q[34][0] = genFlag;
    q[35][0] = 1.0;
    q[36][0] = static_cast<double>(config_.eCoreCount);

    // Direct getoutput() evaluation with ELF (v / 100) * 100 step rounding (ZERO % 600 heuristics!).
    auto roundStep100 = [](int v, int floorMhz) -> int {
        const int stepped = (v / 100) * 100;
        return (stepped >= floorMhz) ? stepped : floorMhz;
    };
    const int p0Floor = static_cast<int>(p0Mhz);
    const int p1Floor = static_cast<int>(p1Mhz);

    const int m0 = r84GetOutput(matrices_[0], q);
    const int m1 = r84GetOutput(matrices_[1], q);
    const int m2 = r84GetOutput(matrices_[2], q);
    const int m3 = r84GetOutput(matrices_[3], q);
    const int m4 = r84GetOutput(matrices_[4], q);
    const int m5 = r84GetOutput(matrices_[5], q);

    res.freq3CoreMhz = roundStep100(m0, p0Floor);
    res.freq5CoreMhz = roundStep100(m1, p1Floor);
    res.freq8CoreMhz = roundStep100(m2, p1Floor);
    res.maxNonAvxMhz = roundStep100(m3, p1Floor);
    res.maxAvxMhz = roundStep100(m4, 4000);
    res.maxCacheMhz = roundStep100(m5, config_.cacheRatio * 100);
    res.aclo = acloChecked;

    curveNonAvx_.reserve(15u);
    curveAvx_.reserve(15u);
    curveCache_.reserve(15u);
    for (int step = 0; step < 15; ++step) {
        const int freq = 4000 + step * 100;
        const double fd = static_cast<double>(freq);
        q[0][0] = fd;
        q[1][0] = fd;
        q[7][0] = fd;
        q[10][0] = fd - p0Mhz;
        const int nonAvxMv = std::max(400, std::min(2000, r84GetOutput(matrices_[6], q)));
        const int avxMv = std::max(400, std::min(2000, r84GetOutput(matrices_[7], q)));
        const int cacheMv = std::max(400, std::min(2000, r84GetOutput(matrices_[8], q)));
        curveNonAvx_.push_back(std::make_pair(freq, nonAvxMv));
        curveAvx_.push_back(std::make_pair(freq, avxMv));
        curveCache_.push_back(std::make_pair(freq, cacheMv));
    }

    res.curveNonAvx = curveNonAvx_;
    res.curveAvx = curveAvx_;
    res.curveCache = curveCache_;

    std::ostringstream oss;
    oss << "3core Freq               " << res.freq3CoreMhz << "\n"
        << "5core Freq               " << res.freq5CoreMhz << "\n"
        << "8core Freq               " << res.freq8CoreMhz << "\n"
        << "Max Non AVX              " << res.maxNonAvxMhz << "\n"
        << "Max AVX                  " << res.maxAvxMhz << "\n"
        << "Max Cache                " << res.maxCacheMhz << "\n"
        << "ACLO                     " << res.aclo;
    res.formattedSummary = oss.str();
    res.status.detail = "intel_client Get completed";
    return res;
}

R84IntelClientPlotResult R84IntelClientController::requestPlot() const {
    R84IntelClientPlotResult res;
    res.labels = {"Predicted VMin", "Frequency", "Voltage", "Non-AVX", "AVX", "Cache"};
    const std::array<double, 4> kBounds = {{3800.0, 5700.0, 400.0, 2000.0}};
    res.axisBounds = {{kBounds, kBounds, kBounds}};

    if (vidSamples_.empty()) {
        res.runGetFirstTriggered = true;
        res.status.error = -EAGAIN;
        res.status.showsDialog = true;
        res.status.dialogTitle = "Error";
        res.status.dialogText = "Run Get First!";
        res.status.detail = "Plot blocked until Get populates VID samples";
        return res;
    }

    res.curves = {curveNonAvx_, curveAvx_, curveCache_};
    res.status.detail = "3-curve mainwindow2 plot descriptor ready";
    return res;
}

// ============================================================================
// PART B -- R8.4-S09: Binary Packet Codec & 4 Bluetooth Remote Control Classes
// ============================================================================

R8BtCpuTopology::R8BtCpuTopology() {
    coreIds.fill(0u);
    isSmt.fill(0u);
    groupMap.fill(0u);
    pcoreMap.fill(0u);
    ecoreMap.fill(0u);
    amdFlags.fill(0u);
    intelFlags.fill(0u);
}

std::uint8_t r84BtProbeVrmRailCount(std::uint8_t ecRamFfBank4,
                                    const std::vector<std::uint16_t> &railTemps,
                                    R84S08S09Policy policy) {
    if (ecRamFfBank4 != 4u) {
        return 0u;
    }
    const std::size_t probeMax = std::min<std::size_t>(32u, railTemps.size());
    std::uint8_t count = 0u;
    for (std::size_t i = 0; i < probeMax; ++i) {
        const std::uint16_t t = railTemps[i];
        if (t == 0u || t == 0xffu) {
            break;
        }
        ++count;
    }
    if (count > kR84BtMaxVrmRails) {
        // ELF @ 0x4fa118: if count > 0x13 (19), resets to 0.
        // SafeHardwareWrite caps valid rails cleanly at 19 (0x13).
        return (policy == R84S08S09Policy::FaithfulElfReplay)
                   ? 0u
                   : kR84BtMaxVrmRails;
    }
    return count;
}

std::vector<std::uint8_t> encodeBtProcessorCoresPacket(
    const R8BtCpuTopology &topo,
    R84S08S09Policy policy,
    R8BtCodecDiagnostics *diag) {
    (void)policy;
    std::vector<std::uint8_t> frame(kR84BtOpcode0FrameBytes, 0u);
    writeLe16(frame, 0x0000u, 0u);
    writeLe32(frame, 0x0002u, topo.logicalCores);
    writeLe32(frame, 0x0006u, topo.physicalCores);
    writeLe32(frame, 0x000au, topo.amdCcdCount);
    writeLe32(frame, 0x000eu, topo.amdCcxCount);

    for (std::size_t i = 0; i < kR84BtMaxTopologyCores; ++i) {
        writeLe32(frame, 0x0012u + i * 4u, topo.coreIds[i]);
        frame[0x0812u + i] = topo.isSmt[i] ? 1u : 0u;
        frame[0x0a1au + i] = topo.groupMap[i];
        writeLe32(frame, 0x0c1eu + i * 4u, topo.pcoreMap[i]);
        writeLe32(frame, 0x141eu + i * 4u, topo.ecoreMap[i]);
    }

    writeLe32(frame, 0x0a12u, topo.groupCount);
    writeLe32(frame, 0x0a16u, topo.socketCount);
    writeLe32(frame, 0x0c1au, topo.numGroups);

    frame[0x1e1eu] = topo.isAmd ? 1u : 0u;
    if (topo.isAmd) {
        for (std::size_t i = 0; i < 6u; ++i) {
            frame[0x1e1fu + i] = topo.amdFlags[i];
        }
        // Intel flags explicitly zeroed on AMD (0x4f9dfa..0x4f9e26)
        for (std::size_t i = 0; i < 5u; ++i) {
            frame[0x1e25u + i] = 0u;
        }
    } else {
        // AMD flags explicitly zeroed on Intel (0x4fa020..0x4fa057)
        for (std::size_t i = 0; i < 6u; ++i) {
            frame[0x1e1fu + i] = 0u;
        }
        for (std::size_t i = 0; i < 5u; ++i) {
            frame[0x1e25u + i] = topo.intelFlags[i];
        }
    }

    frame[0x1e2au] = topo.vrmPresent;
    std::uint8_t rails = topo.vrmRailCount;
    if (rails > kR84BtMaxVrmRails) {
        rails = kR84BtMaxVrmRails;
        if (diag) diag->railCountCapped = true;
    }
    frame[0x1e2bu] = (topo.vrmPresent != 0u) ? rails : 0u;
    return frame;
}

int decodeBtProcessorCoresPacket(const std::vector<std::uint8_t> &frame,
                                 R8BtCpuTopology &topoOut) {
    if (frame.size() != kR84BtOpcode0FrameBytes) return -EINVAL;
    if (readLe16(frame.data(), 0u) != 0u) return -EPROTO;

    topoOut = R8BtCpuTopology();
    topoOut.logicalCores = readLe32(frame.data(), 0x0002u);
    topoOut.physicalCores = readLe32(frame.data(), 0x0006u);
    topoOut.amdCcdCount = readLe32(frame.data(), 0x000au);
    topoOut.amdCcxCount = readLe32(frame.data(), 0x000eu);

    for (std::size_t i = 0; i < kR84BtMaxTopologyCores; ++i) {
        topoOut.coreIds[i] = readLe32(frame.data(), 0x0012u + i * 4u);
        topoOut.isSmt[i] = frame[0x0812u + i];
        topoOut.groupMap[i] = frame[0x0a1au + i];
        topoOut.pcoreMap[i] = readLe32(frame.data(), 0x0c1eu + i * 4u);
        topoOut.ecoreMap[i] = readLe32(frame.data(), 0x141eu + i * 4u);
    }

    topoOut.groupCount = readLe32(frame.data(), 0x0a12u);
    topoOut.socketCount = readLe32(frame.data(), 0x0a16u);
    topoOut.numGroups = readLe32(frame.data(), 0x0c1au);
    topoOut.isAmd = (frame[0x1e1eu] != 0u);
    for (std::size_t i = 0; i < 6u; ++i) {
        topoOut.amdFlags[i] = frame[0x1e1fu + i];
    }
    for (std::size_t i = 0; i < 5u; ++i) {
        topoOut.intelFlags[i] = frame[0x1e25u + i];
    }
    topoOut.vrmPresent = frame[0x1e2au];
    topoOut.vrmRailCount = std::min<std::uint8_t>(frame[0x1e2bu], kR84BtMaxVrmRails);
    if (topoOut.logicalCores > kR84BtMaxTopologyCores) {
        topoOut.logicalCores = static_cast<std::uint32_t>(kR84BtMaxTopologyCores);
    }
    if (topoOut.physicalCores > kR84BtMaxTopologyCores) {
        topoOut.physicalCores = static_cast<std::uint32_t>(kR84BtMaxTopologyCores);
    }
    return 0;
}

std::vector<std::uint8_t> encodeBtCoreUtilizationPacket(
    const std::vector<R8BtCoreTelemetry> &cores,
    R84S08S09Policy policy,
    R8BtCodecDiagnostics *diag) {
    (void)policy;
    std::vector<std::uint8_t> frame(2u + cores.size(), 0u);
    writeLe16(frame, 0u, 1u);
    for (std::size_t i = 0; i < cores.size(); ++i) {
        // BUG S09-B5 (0x4fb873): Original ELF divides (eff * 255) / freq without
        // checking freq == 0 -> SIGFPE! Always guard freq == 0 and clamp to [0, 255].
        if (cores[i].freqMhz == 0u) {
            frame[2u + i] = 0u;
            if (diag) diag->zeroFreqDivGuarded = true;
        } else {
            const std::uint32_t scaled =
                (static_cast<std::uint32_t>(cores[i].effClkMhz) * 255u) /
                static_cast<std::uint32_t>(cores[i].freqMhz);
            frame[2u + i] = static_cast<std::uint8_t>(std::min<std::uint32_t>(255u, scaled));
        }
    }
    return frame;
}

int decodeBtCoreUtilizationPacket(const std::vector<std::uint8_t> &frame,
                                  std::vector<std::uint8_t> &utilOut) {
    utilOut.clear();
    if (frame.size() > kR84BtMaxSafeFrameBytes) return -EMSGSIZE;
    if (frame.size() < 2u) return -EINVAL;
    if (readLe16(frame.data(), 0u) != 1u) return -EPROTO;
    utilOut.assign(frame.begin() + 2, frame.end());
    return 0;
}

std::vector<std::uint8_t> encodeBtCoreMonitorPacket(
    const std::vector<R8BtCoreTelemetry> &cores,
    R84S08S09Policy policy,
    R8BtCodecDiagnostics *diag) {
    std::vector<std::uint8_t> frame(2u + 7u * cores.size(), 0u);
    writeLe16(frame, 0u, 2u);
    for (std::size_t i = 0; i < cores.size(); ++i) {
        const std::size_t base = 2u + 7u * i;
        writeLe16(frame, base + 0u, cores[i].freqMhz);
        std::uint8_t tempByte = cores[i].tempC;
        if (cores[i].useIntelDts) {
            // BUG S09-B6 (0x4fc0b5): Original ELF masks (msr19c >> 16) with 0xFE
            // instead of 0x7F (dropping LSB bit 0 and retaining bit 7).
            std::uint32_t dts = 0u;
            if (policy == R84S08S09Policy::FaithfulElfReplay) {
                dts = (cores[i].msr19c >> 16u) & 0xfeu;
                if (diag) diag->legacyDtsMask0xFeWitnessed = true;
            } else {
                dts = (cores[i].msr19c >> 16u) & 0x7fu;
            }
            // F-01: compute in int64_t to eliminate signed 32-bit underflow UB when tccTempC near INT_MIN.
            const std::int64_t computed =
                static_cast<std::int64_t>(cores[i].tccTempC) - static_cast<std::int64_t>(dts);
            if (policy == R84S08S09Policy::FaithfulElfReplay) {
                tempByte = static_cast<std::uint8_t>(static_cast<std::uint64_t>(computed) & 0xffu);
            } else {
                const std::int64_t clamped = std::max<std::int64_t>(0, std::min<std::int64_t>(255, computed));
                tempByte = static_cast<std::uint8_t>(clamped);
            }
        }
        frame[base + 2u] = tempByte;
        writeLe16(frame, base + 3u, cores[i].voltMv);
        writeLe16(frame, base + 5u, cores[i].effClkMhz);
    }
    return frame;
}

int decodeBtCoreMonitorPacket(const std::vector<std::uint8_t> &frame,
                              std::vector<R8BtCoreTelemetry> &coresOut) {
    coresOut.clear();
    if (frame.size() > kR84BtMaxSafeFrameBytes) return -EMSGSIZE;
    if (frame.size() < 2u || ((frame.size() - 2u) % 7u) != 0u) return -EINVAL;
    if (readLe16(frame.data(), 0u) != 2u) return -EPROTO;
    const std::size_t count = (frame.size() - 2u) / 7u;
    coresOut.resize(count);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t base = 2u + 7u * i;
        coresOut[i].freqMhz = readLe16(frame.data(), base + 0u);
        coresOut[i].tempC = frame[base + 2u];
        coresOut[i].voltMv = readLe16(frame.data(), base + 3u);
        coresOut[i].effClkMhz = readLe16(frame.data(), base + 5u);
    }
    return 0;
}

std::vector<std::uint8_t> encodeBtVrmPacket(
    const std::vector<R8BtVrmRail> &rails,
    R84S08S09Policy policy,
    R8BtCodecDiagnostics *diag) {
    std::size_t count = rails.size();
    if (policy == R84S08S09Policy::SafeHardwareWrite && count > kR84BtMaxVrmRails) {
        count = kR84BtMaxVrmRails;
        if (diag) diag->railCountCapped = true;
    }
    std::vector<std::uint8_t> frame(2u + 8u * count, 0u);
    writeLe16(frame, 0u, 3u);
    for (std::size_t r = 0; r < count; ++r) {
        const std::size_t base = 2u + 8u * r;
        writeLe16(frame, base + 0u, rails[r].voltage);
        writeLe16(frame, base + 2u, rails[r].current);
        writeLe16(frame, base + 4u, rails[r].power);
        writeLe16(frame, base + 6u, rails[r].temperature);
    }
    return frame;
}

int decodeBtVrmPacket(const std::vector<std::uint8_t> &frame,
                      std::vector<R8BtVrmRail> &railsOut) {
    railsOut.clear();
    if (frame.size() > kR84BtMaxSafeFrameBytes) return -EMSGSIZE;
    if (frame.size() < 2u || ((frame.size() - 2u) % 8u) != 0u) return -EINVAL;
    if (readLe16(frame.data(), 0u) != 3u) return -EPROTO;
    const std::size_t count = (frame.size() - 2u) / 8u;
    if (count > kR84BtMaxVrmRails) return -ERANGE;
    railsOut.resize(count);
    for (std::size_t r = 0; r < count; ++r) {
        const std::size_t base = 2u + 8u * r;
        railsOut[r].voltage = readLe16(frame.data(), base + 0u);
        railsOut[r].current = readLe16(frame.data(), base + 2u);
        railsOut[r].power = readLe16(frame.data(), base + 4u);
        railsOut[r].temperature = readLe16(frame.data(), base + 6u);
    }
    return 0;
}

// ----------------------------------------------------------------------------
// S09 Class 4: R84BtRemoteSelector (RemoteSelector2, 0x501540)
// ----------------------------------------------------------------------------

R84BtRemoteSelector::R84BtRemoteSelector(R8BluetoothTransport &transport,
                                         const std::string &localAddress)
    : transport_(transport),
      localAddress_(localAddress.empty() ? std::string(kR84BtNullAddress) : localAddress),
      discovering_(false),
      found_(false),
      done_(false) {}

void R84BtRemoteSelector::setLocalAddress(const std::string &localAddress) {
    localAddress_ = localAddress.empty() ? std::string(kR84BtNullAddress) : localAddress;
}

int R84BtRemoteSelector::startDiscovery(const std::string &uuidFilter) {
    if (discovering_) {
        transport_.stopDiscovery();
        discovering_ = false;
    }
    const int rc = transport_.startDiscovery(localAddress_, uuidFilter);
    if (rc == 0) {
        discovering_ = true;
    }
    return rc;
}

void R84BtRemoteSelector::stopDiscovery() {
    if (discovering_) {
        transport_.stopDiscovery();
        discovering_ = false;
    }
}

void R84BtRemoteSelector::reset() {
    stopDiscovery();
    entries_.clear(); // S09-B8: RAII vector destroys all entries cleanly, zero leaks.
    found_ = false;
    done_ = false;
    selectedService_ = R8BtServiceRecord();
}

bool R84BtRemoteSelector::onServiceDiscovered(const R8BtServiceRecord &service) {
    // Deduplicate by deviceAddress (mirrors RemoteSelector2::serviceDiscovered 0x501760).
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].service.deviceAddress == service.deviceAddress) {
            return false;
        }
    }
    DiscoveredEntry entry;
    // Exact RemoteSelector2::serviceDiscovered (0x501760:79-148): fallback to deviceAddress if deviceName empty.
    const std::string &peerLabel =
        service.deviceName.empty() ? service.deviceAddress : service.deviceName;
    entry.displayLabel = peerLabel + " " + service.serviceName;
    entry.service = service;
    entries_.push_back(entry);

    // Auto-activate the very first discovered service (0x501420).
    if (!found_) {
        selectedService_ = service;
        found_ = true;
        done_ = true;
        stopDiscovery();
        return true;
    }
    return false;
}

// ----------------------------------------------------------------------------
// S09 Class 3: R84BtChatServer (ChatServer, 0x4ff140)
// ----------------------------------------------------------------------------

R84BtChatServer::R84BtChatServer(R8BluetoothTransport &transport, R84S08S09Policy policy)
    : transport_(transport),
      policy_(policy),
      running_(false),
      sdpRegistered_(false) {}

R84BtChatServer::~R84BtChatServer() {
    stopServer();
}

R8BtSdpRecord R84BtChatServer::buildDefaultSdpRecord(std::uint16_t rfcommPort) {
    R8BtSdpRecord sdp;
    sdp.serviceUuid = kR84BtServiceUuid;
    sdp.serviceName = kR84BtSdpServiceName;
    sdp.serviceDescription = kR84BtSdpServiceDescription;
    sdp.serviceProvider = kR84BtSdpServiceProvider;
    sdp.serviceClassUuid = kR84BtServiceClassSerialPort;
    sdp.profileVersion = kR84BtProfileVersion;
    sdp.browseGroupUuid = kR84BtBrowseGroupPublic;
    sdp.l2capProtocolUuid = kR84BtProtocolL2cap;
    sdp.rfcommProtocolUuid = kR84BtProtocolRfcomm;
    sdp.rfcommPort = rfcommPort;
    return sdp;
}

int R84BtChatServer::startServer(const std::string &localAddress, std::uint16_t rfcommPort) {
    if (running_) return 0;
    const std::string addr = localAddress.empty() ? std::string(kR84BtNullAddress) : localAddress;
    sdpRecord_ = buildDefaultSdpRecord(rfcommPort);
    const int rc = transport_.startRfcommServer(addr, sdpRecord_);
    if (rc != 0) {
        lastWarning_ = "Cannot bind chat server to " + addr;
        sdpRegistered_ = false;
        running_ = false;
        return rc;
    }
    running_ = true;
    sdpRegistered_ = true;
    lastWarning_.clear();
    return 0;
}

void R84BtChatServer::stopServer() {
    if (running_) {
        transport_.stopRfcommServer();
        running_ = false;
        sdpRegistered_ = false;
    }
    clients_.clear();
}

void R84BtChatServer::onClientConnected(std::uint32_t sessionId, const std::string &peerName) {
    if (sessionId == 0u) return;
    for (std::size_t i = 0; i < clients_.size(); ++i) {
        if (clients_[i].sessionId == sessionId) return;
    }
    PeerEntry e;
    e.sessionId = sessionId;
    e.peerName = peerName;
    clients_.push_back(e);
}

bool R84BtChatServer::onClientDisconnected(std::uint32_t sessionId, std::string *peerNameOut) {
    // S09-B7: Null/zero/unknown/re-entrant disconnect is a safe no-op.
    if (sessionId == 0u) return false;
    for (std::size_t i = 0; i < clients_.size(); ++i) {
        if (clients_[i].sessionId == sessionId) {
            if (peerNameOut) *peerNameOut = clients_[i].peerName;
            clients_.erase(clients_.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
    }
    return false;
}

int R84BtChatServer::onBytesReceived(std::uint32_t sessionId,
                                     const std::uint8_t *data,
                                     std::size_t len,
                                     std::uint16_t &opcodeOut,
                                     bool *legacyOverflowWitnessed) {
    opcodeOut = 0u;
    if (legacyOverflowWitnessed) *legacyOverflowWitnessed = false;
    // S09-B7: reject null/unknown sessionId or null buffer safely.
    if (sessionId == 0u || !data) return -EINVAL;
    bool knownPeer = false;
    for (std::size_t i = 0; i < clients_.size(); ++i) {
        if (clients_[i].sessionId == sessionId) {
            knownPeer = true;
            break;
        }
    }
    if (!knownPeer) return -ENOENT;

    // S09-B2: reject oversized frames (original ELF read up to 0xc350 = 50,000 B
    // into an undersized buffer -> heap buffer overflow!).
    if (len > kR84BtMaxSafeFrameBytes) {
        if (legacyOverflowWitnessed) *legacyOverflowWitnessed = true;
        return -EMSGSIZE;
    }
    if (len < 2u) return -EINVAL;
    opcodeOut = readLe16(data, 0u);
    return 0;
}

int R84BtChatServer::sendTextMessage(const std::string &text) {
    std::string line = text;
    line.push_back('\n');
    return sendRawFrame(reinterpret_cast<const std::uint8_t *>(line.data()), line.size());
}

int R84BtChatServer::sendBinaryMessage(const std::vector<std::uint8_t> &payload) {
    // S09-B3: write directly from payload.data() with ZERO fixed stack copy.
    if (payload.empty()) return 0;
    return sendRawFrame(payload.data(), payload.size());
}

int R84BtChatServer::sendRawFrame(const std::uint8_t *data,
                                  std::size_t len,
                                  std::size_t *legacyReportedLenOut) {
    if (!data && len > 0u) return -EINVAL;
    // S09-B4: ALWAYS pass exact `len` to transport_.writeFrame -- NEVER hardcode 0x4fb3!
    // In FaithfulElfReplay, report the buggy 0x4fb3 length via diagnostic out-param ONLY
    // without ever reading past `len` bytes of `data`.
    if (legacyReportedLenOut) {
        *legacyReportedLenOut = (policy_ == R84S08S09Policy::FaithfulElfReplay)
                                    ? kR84BtLegacySend3Bytes
                                    : len;
    }
    int firstErr = 0;
    for (std::size_t i = 0; i < clients_.size(); ++i) {
        const int rc = transport_.writeFrame(clients_[i].sessionId, data, len);
        if (rc != 0 && firstErr == 0) {
            firstErr = rc;
        }
    }
    return firstErr;
}

// ----------------------------------------------------------------------------
// S09 Class 2: R84BtChatClient (ChatClient, 0x4fe4e0)
// ----------------------------------------------------------------------------

R84BtChatClient::R84BtChatClient(R8BluetoothTransport &transport, R84S08S09Policy policy)
    : transport_(transport),
      policy_(policy),
      connected_(false),
      sessionId_(0u) {}

R84BtChatClient::~R84BtChatClient() {
    stopClient();
}

int R84BtChatClient::startClient(const R8BtServiceRecord &service) {
    stopClient();
    std::uint32_t sid = 0u;
    const int rc = transport_.connectClient(service, sid);
    if (rc != 0) {
        return rc;
    }
    connected_ = true;
    sessionId_ = sid;
    peerName_ = service.deviceName;
    peerAddress_ = service.deviceAddress;
    return 0;
}

void R84BtChatClient::stopClient() {
    if (connected_) {
        transport_.disconnectClient(sessionId_);
        connected_ = false;
        sessionId_ = 0u;
    }
}

int R84BtChatClient::onBytesReceived(const std::uint8_t *data,
                                     std::size_t len,
                                     std::uint16_t &opcodeOut,
                                     bool *legacyOverflowWitnessed) {
    opcodeOut = 0u;
    if (legacyOverflowWitnessed) *legacyOverflowWitnessed = false;
    if (!connected_ || !data) return -EINVAL;
    // S09-B2: bounded receive check rejecting > 16 KB / 50 KB overflow attacks.
    if (len > kR84BtMaxSafeFrameBytes) {
        if (legacyOverflowWitnessed) *legacyOverflowWitnessed = true;
        return -EMSGSIZE;
    }
    if (len < 2u) return -EINVAL;
    opcodeOut = readLe16(data, 0u);
    return 0;
}

int R84BtChatClient::sendTextMessage(const std::string &text) {
    if (!connected_) return -ENOTCONN;
    std::string line = text;
    line.push_back('\n');
    return sendRawFrame(reinterpret_cast<const std::uint8_t *>(line.data()), line.size());
}

int R84BtChatClient::sendBinaryMessage(const std::vector<std::uint8_t> &payload) {
    // S09-B3: direct write from payload.data() without stack buffer copy.
    if (!connected_) return -ENOTCONN;
    if (payload.empty()) return 0;
    return sendRawFrame(payload.data(), payload.size());
}

int R84BtChatClient::sendRawFrame(const std::uint8_t *data, std::size_t len) {
    if (!connected_) return -ENOTCONN;
    if (!data && len > 0u) return -EINVAL;
    return transport_.writeFrame(sessionId_, data, len);
}

// ----------------------------------------------------------------------------
// S09 Class 1: R84BtRemoteSession (Chat, 0x4fd480)
// ----------------------------------------------------------------------------

R84BtRemoteSession::R84BtRemoteSession(R8BluetoothTransport &transport,
                                       R8Clock &clock,
                                       const R8BtSessionConfig &config,
                                       R84S08S09Policy policy)
    : transport_(transport),
      clock_(clock),
      config_(config),
      policy_(policy),
      state_(R8BtSessionState::Idle),
      activeAdapterAddr_(kR84BtNullAddress),
      noAdapterFallback_(false),
      discoverableRequested_(false),
      timerArmed_(false),
      lastTickUs_(0u),
      server_(transport, policy),
      selector_(transport, kR84BtNullAddress),
      legacyLeakedClients_(0u),
      legacyOverflowWitnessed_(false) {}

R84BtRemoteSession::~R84BtRemoteSession() {
    clients_.clear();
    selector_.reset();
    server_.stopServer();
}

int R84BtRemoteSession::initialize() {
    localAdapters_ = transport_.listLocalAdapters();
    discoverableRequested_ = false;

    if (localAdapters_.empty()) {
        noAdapterFallback_ = true;
        activeAdapterAddr_ = kR84BtNullAddress;
    } else {
        noAdapterFallback_ = false;
        activeAdapterAddr_ = localAdapters_[0].address.empty()
                                 ? std::string(kR84BtNullAddress)
                                 : localAdapters_[0].address;
        // Original Chat::Chat (0x4fd480) sets HostDiscoverable ONLY when
        // localAdapters.size() > 2 (NOT >= 1!). In SafeHardwareWrite, callers
        // can enable discoverableOnSingleAdapter; default keeps explicit policy.
        const bool shouldSetDiscoverable =
            (policy_ == R84S08S09Policy::FaithfulElfReplay)
                ? (localAdapters_.size() > 2u)
                : (localAdapters_.size() > 2u || config_.discoverableOnSingleAdapter);
        if (shouldSetDiscoverable) {
            const int drc = transport_.setDiscoverable(activeAdapterAddr_, true);
            if (drc == 0) {
                discoverableRequested_ = true;
            }
        }
    }

    selector_.setLocalAddress(activeAdapterAddr_);
    const int srvRc = server_.startServer(activeAdapterAddr_, config_.serverRfcommPort);
    timerArmed_ = true;
    lastTickUs_ = clock_.nowUs();
    state_ = R8BtSessionState::Idle;
    return srvRc;
}

int R84BtRemoteSession::selectAdapter(std::size_t adapterIndex) {
    if (adapterIndex >= localAdapters_.size()) {
        return -EINVAL;
    }
    server_.stopServer();
    selector_.reset();
    activeAdapterAddr_ = localAdapters_[adapterIndex].address.empty()
                             ? std::string(kR84BtNullAddress)
                             : localAdapters_[adapterIndex].address;
    // newAdapterSelected (0x4fdc10) always requests HostDiscoverable on selected adapter.
    if (transport_.setDiscoverable(activeAdapterAddr_, true) == 0) {
        discoverableRequested_ = true;
    }
    selector_.setLocalAddress(activeAdapterAddr_);
    const int srvRc = server_.startServer(activeAdapterAddr_, config_.serverRfcommPort);
    timerArmed_ = true;
    lastTickUs_ = clock_.nowUs();
    state_ = R8BtSessionState::Idle;
    return srvRc;
}

int R84BtRemoteSession::tick() {
    if (state_ == R8BtSessionState::Closed || !timerArmed_) {
        return 0;
    }
    // Advance/check 500 ms interval via R8Clock.
    const std::uint64_t now = clock_.nowUs();
    if (now < lastTickUs_ + config_.pollIntervalUs) {
        const std::uint32_t remain = static_cast<std::uint32_t>(
            (lastTickUs_ + config_.pollIntervalUs) - now);
        const int drc = clock_.delayUs(remain);
        if (drc != 0) return drc;
    }
    lastTickUs_ = clock_.nowUs();

    if (state_ == R8BtSessionState::Idle || state_ == R8BtSessionState::Reconnecting) {
        const int rc = selector_.startDiscovery(kR84BtServiceUuid);
        if (rc != 0) return rc;
        state_ = R8BtSessionState::Discovering;
        return 0;
    }

    if (state_ == R8BtSessionState::ServiceReady && selector_.isFound()) {
        // Disconnect timer, instantiate RAII ChatClient, connect to auto-selected service.
        timerArmed_ = false;
        state_ = R8BtSessionState::Connecting;
        std::unique_ptr<R84BtChatClient> client(new R84BtChatClient(transport_, policy_));
        const int crc = client->startClient(selector_.selectedService());
        if (crc != 0) {
            // Re-arm reconnect cleanly without leaking client.
            selector_.reset();
            timerArmed_ = true;
            state_ = R8BtSessionState::Reconnecting;
            return crc;
        }
        const std::string peer = client->peerName();
        chatLog_.push_back("Connected with " + peer + ".\n");
        clients_.push_back(std::move(client));
        state_ = R8BtSessionState::Connected;
        return 0;
    }

    return 0;
}

bool R84BtRemoteSession::onServiceDiscovered(const R8BtServiceRecord &service) {
    const bool activated = selector_.onServiceDiscovered(service);
    if (activated) {
        state_ = R8BtSessionState::ServiceReady;
    }
    return activated;
}

int R84BtRemoteSession::onIncomingClientFrame(std::uint32_t sessionId,
                                              const std::uint8_t *data,
                                              std::size_t len,
                                              const R8BtTelemetryProvider &telemetry,
                                              std::vector<std::uint8_t> *responseOut,
                                              R8BtCodecDiagnostics *codecDiag) {
    if (responseOut) responseOut->clear();
    if (sessionId == 0u || !data) return -EINVAL;

    R84BtChatClient *targetClient = nullptr;
    for (std::size_t i = 0; i < clients_.size(); ++i) {
        if (clients_[i] && clients_[i]->sessionId() == sessionId) {
            targetClient = clients_[i].get();
            break;
        }
    }
    if (!targetClient) return -ENOENT;

    std::uint16_t opcode = 0u;
    bool overflow = false;
    const int rxRc = targetClient->onBytesReceived(data, len, opcode, &overflow);
    if (overflow) {
        legacyOverflowWitnessed_ = true;
    }
    if (rxRc != 0) {
        return rxRc;
    }

    std::vector<std::uint8_t> reply;
    switch (opcode) {
    case 0u:
        reply = encodeBtProcessorCoresPacket(telemetry.topology, policy_, codecDiag);
        break;
    case 1u:
        reply = encodeBtCoreUtilizationPacket(telemetry.cores, policy_, codecDiag);
        break;
    case 2u:
        reply = encodeBtCoreMonitorPacket(telemetry.cores, policy_, codecDiag);
        break;
    case 3u:
        reply = encodeBtVrmPacket(telemetry.vrmRails, policy_, codecDiag);
        break;
    default:
        return -ENOTSUP;
    }

    const int txRc = targetClient->sendRawFrame(reply.data(), reply.size());
    if (responseOut) *responseOut = reply;
    return txRc;
}

int R84BtRemoteSession::onClientDisconnected(std::uint32_t sessionId,
                                             const std::string &peerName) {
    if (sessionId == 0u) return -EINVAL;
    bool removed = false;
    for (std::size_t i = 0; i < clients_.size(); ++i) {
        if (clients_[i] && clients_[i]->sessionId() == sessionId) {
            clients_[i]->stopClient();
            clients_.erase(clients_.begin() + static_cast<std::ptrdiff_t>(i));
            removed = true;
            break;
        }
    }
    if (!removed) return -ENOENT;

    chatLog_.push_back(peerName + " has disconnected.\n");
    selector_.reset();
    timerArmed_ = true;
    lastTickUs_ = clock_.nowUs();
    state_ = R8BtSessionState::Reconnecting;
    return 0;
}

int R84BtRemoteSession::onSocketError(std::uint32_t sessionId, const std::string &errorText) {
    chatLog_.push_back(errorText + "\n");

    // BUG S09-B9 (0x4fcbf0): Original Chat::reactOnSocketError resets discovery
    // and restarts timer WITHOUT removing/deleting the errored ChatClient from
    // m_clients -> leaks one ChatClient per socket error!
    // SafeHardwareWrite destroys & removes the errored client immediately.
    for (std::size_t i = 0; i < clients_.size(); ++i) {
        if (clients_[i] && (sessionId == 0u || clients_[i]->sessionId() == sessionId)) {
            if (policy_ == R84S08S09Policy::FaithfulElfReplay) {
                // Witness leak count while retaining unique_ptr ownership so
                // ASan/LSan remain 100% leak-free on session destruction.
                ++legacyLeakedClients_;
            } else {
                clients_[i]->stopClient();
                clients_.erase(clients_.begin() + static_cast<std::ptrdiff_t>(i));
            }
            break;
        }
    }

    selector_.reset();
    timerArmed_ = true;
    lastTickUs_ = clock_.nowUs();
    state_ = R8BtSessionState::Reconnecting;
    return 0;
}

R8BtCloseResult R84BtRemoteSession::closePanel() {
    R8BtCloseResult res;
    clients_.clear();
    selector_.reset();
    server_.stopServer();
    timerArmed_ = false;
    state_ = R8BtSessionState::Closed;

    res.panelClosed = true;
    res.amClosedEmitted = true;
    // BUG S09-B1 (0x9075c4): Original MainWindow::on_actionBT_Control_triggered
    // connected Chat::am_closed() directly to QCoreApplication::quit()!
    // SafeHardwareWrite NEVER requests application quit on BT window close.
    if (policy_ == R84S08S09Policy::FaithfulElfReplay) {
        res.requestsApplicationQuit = true;
        res.legacyQuitOnCloseWitnessed = true;
    } else {
        res.requestsApplicationQuit = false;
        res.legacyQuitOnCloseWitnessed = false;
    }
    return res;
}

std::uint32_t R84BtRemoteSession::activeClientSessionId() const {
    for (std::size_t i = clients_.size(); i > 0u; --i) {
        if (clients_[i - 1u] && clients_[i - 1u]->isConnected()) {
            return clients_[i - 1u]->sessionId();
        }
    }
    return 0u;
}

// ============================================================================
// PART C -- Offline Capture Decoders & Registry Tables (r84S08Actions / r84S09Actions)
// ============================================================================

namespace {

using capture_json::Json;
using capture_json::check;

void addPanelField(BoardPanelResult &r,
                   const std::string &control,
                   const std::string &label,
                   const std::string &value) {
    r.fields.emplace_back(control, label, value, value);
}

void checkAllowedKeys(const Json &obj, std::initializer_list<const char *> allowed) {
    check(obj.kind == Json::Object, "Expected JSON object for R8.4 S08/S09 capture");
    for (const auto &member : obj.members) {
        check(std::find(allowed.begin(), allowed.end(), member.first) != allowed.end(),
              "Unknown member in R8.4 S08/S09 capture");
    }
}

const std::string &asStr(const Json &v) {
    check(v.kind == Json::String, "Expected JSON string");
    return v.text;
}

bool asBoolVal(const Json &v) {
    check(v.kind == Json::Boolean, "Expected JSON boolean");
    return v.text == "true";
}

bool parseStrictBoolEdit(const std::string &raw, const char *errMsg) {
    const std::string t = trimAscii(raw);
    if (t == "true" || t == "1") return true;
    if (t == "false" || t == "0") return false;
    check(false, errMsg);
    return false;
}

double asDoubleVal(const Json &v) {
    check(v.kind == Json::Number && !v.text.empty(), "Expected JSON number");
    char *endPtr = nullptr;
    const double d = std::strtod(v.text.c_str(), &endPtr);
    check(endPtr == v.text.c_str() + v.text.size() && std::isfinite(d), "Expected finite JSON number");
    return d;
}

R84S08S09Policy parsePolicyField(const Json &inputs) {
    if (!inputs.has("policy")) return R84S08S09Policy::SafeHardwareWrite;
    const std::string &p = asStr(inputs.at("policy"));
    if (p == "safe") return R84S08S09Policy::SafeHardwareWrite;
    if (p == "replay") return R84S08S09Policy::FaithfulElfReplay;
    check(false, "Expected policy \"safe\" or \"replay\"");
    return R84S08S09Policy::SafeHardwareWrite;
}

class OfflineVirtualClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        return 0;
    }
private:
    std::uint64_t now_ = 0u;
};

class OfflineMockBus final : public R8LowLevelBus {
public:
    OfflineMockBus() : domain0_(0x12345678u), domain5_(0x22334455u), domain2_(0x33445566u), misc18_(0x00000003u) {}
    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0; return -ENOTSUP; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return -ENOTSUP; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return -ENOTSUP; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return -ENOTSUP; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0; return -ENOTSUP; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return -ENOTSUP; }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override { out = 0; return -ENOTSUP; }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { return -ENOTSUP; }
    int msrRead(unsigned, std::uint32_t reg, std::uint64_t &out) override {
        out = 0;
        if (reg == 0x150u) {
            out = lastReadVal_;
            return 0;
        }
        return 0;
    }
    int msrWrite(unsigned, std::uint32_t reg, std::uint64_t value) override {
        if (reg == 0x150u) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(value >> 32u);
            const std::uint32_t dat = static_cast<std::uint32_t>(value & 0xffffffffu);
            if (cmd == 0x80000010u) lastReadVal_ = domain0_;
            else if (cmd == 0x80000011u) domain0_ = dat;
            else if (cmd == 0x80000510u) lastReadVal_ = domain5_;
            else if (cmd == 0x80000511u) domain5_ = dat;
            else if (cmd == 0x80000210u) lastReadVal_ = domain2_;
            else if (cmd == 0x80000211u) domain2_ = dat;
            else if (cmd == 0x80000018u) lastReadVal_ = misc18_;
            else if (cmd == 0x80000019u) misc18_ = dat;
        }
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override {
        CpuIdReply r;
        r.error = -ENOTSUP;
        return r;
    }
    R8Clock &clock() override { return clock_; }

    OfflineVirtualClock clock_;
    std::uint32_t domain0_;
    std::uint32_t domain5_;
    std::uint32_t domain2_;
    std::uint32_t misc18_;
    std::uint32_t lastReadVal_ = 0u;
};

class OfflineMockEc final : public R8EcTransport {
public:
    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        if (bank == 0u && offset == 0xf1u) { out = 0x10u; return 0; }
        if (bank == 1u && offset == 0x45u) { out = 0x10u; return 0; }
        if (bank == 4u && offset == 5u) { out = 1u; return 0; }
        out = 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t, std::uint8_t, std::uint8_t) override { return 0; }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0; return 0; }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return 0; }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }
};

class OfflineConstSampler final : public R8SampleSource {
public:
    OfflineConstSampler(int vid, int curr) : vid_(vid), curr_(curr) {}
    int sampleVidMv(unsigned, int &vidMvOut) override { vidMvOut = vid_; return 0; }
    int sampleCurrentA(unsigned, int &currentAOut) override { currentAOut = curr_; return 0; }
private:
    int vid_;
    int curr_;
};

class OfflineHedtCsv final : public R8CsvFileSource {
public:
    int loadMatrix(const std::string &path,
                   std::vector<std::vector<double>> &out) const override {
        if (path.compare(0u, 8u, "HEDT_EQ/") != 0) {
            return -ENOENT;
        }
        if (path == "HEDT_EQ/scaler.csv") {
            out.assign(8u, std::vector<double>(21u, 1.0));
            out[0].assign(21u, 0.0);
            out[2].assign(21u, 0.0);
            out[4].assign(21u, 0.0);
            out[6].assign(21u, 0.0);
            return 0;
        }
        out.assign(24u, std::vector<double>(1u, 0.0));
        out[0][0] = 10000.0; out[1][0] = -10000.0;
        out[2][0] = 10000.0; out[3][0] = -10000.0;
        out[4][0] = 10000.0; out[5][0] = -10000.0;
        if (path == "HEDT_EQ/allcore_freq.csv") {
            out[7][0] = 1.0;
        } else if (path == "HEDT_EQ/AVX.csv") {
            out[7][0] = 0.92;
        } else if (path == "HEDT_EQ/percore_freq.csv") {
            out[7][0] = 1.0;
            out[12][0] = 50.0;
        } else if (path == "HEDT_EQ/V.csv") {
            out[7][0] = 0.20;
            out[11][0] = 0.25;
        } else if (path == "HEDT_EQ/SP.csv") {
            out[12][0] = 25.0;
        } else {
            out[15][0] = 0.04;
        }
        return 0;
    }
};

class OfflineBtTransport final : public R8BluetoothTransport {
public:
    std::vector<R8BtAdapterInfo> listLocalAdapters() override { return adapters_; }
    int setDiscoverable(const std::string &, bool) override { return 0; }
    int startRfcommServer(const std::string &, const R8BtSdpRecord &) override { return 0; }
    void stopRfcommServer() override {}
    int startDiscovery(const std::string &, const std::string &) override { return 0; }
    void stopDiscovery() override {}
    int connectClient(const R8BtServiceRecord &, std::uint32_t &sessionIdOut) override {
        sessionIdOut = ++nextId_;
        return 0;
    }
    void disconnectClient(std::uint32_t) override {}
    int writeFrame(std::uint32_t, const std::uint8_t *, std::size_t) override { return 0; }

    std::vector<R8BtAdapterInfo> adapters_;
    std::uint32_t nextId_ = 0u;
};

void decodeR84DieSense(const Json &inputs,
                       BoardPanelResult &result,
                       const std::map<std::string, std::string> *edits) {
    checkAllowedKeys(inputs, {"policy", "freq_mhz", "vid_mv", "acdc_ll", "vrm_ll",
                              "cores", "threads_per_core", "cooler_score"});
    result.panel = "diesense";
    const R84S08S09Policy pol = parsePolicyField(inputs);
    R84DieSenseStringInputs s;
    if (inputs.has("freq_mhz")) s.freqMhz = asStr(inputs.at("freq_mhz"));
    if (inputs.has("vid_mv")) s.vidMv = asStr(inputs.at("vid_mv"));
    if (inputs.has("acdc_ll")) s.acdcLoadlineMohm = asStr(inputs.at("acdc_ll"));
    if (inputs.has("vrm_ll")) s.vrmLoadlineMohm = asStr(inputs.at("vrm_ll"));
    if (inputs.has("cores")) s.cores = asStr(inputs.at("cores"));
    if (inputs.has("threads_per_core")) s.threadsPerCore = asStr(inputs.at("threads_per_core"));
    if (inputs.has("cooler_score")) s.coolerScore = asStr(inputs.at("cooler_score"));
    if (edits) {
        for (const auto &kv : *edits) {
            if (kv.first == "lineEdit") s.freqMhz = kv.second;
            else if (kv.first == "lineEdit_2") s.vidMv = kv.second;
            else if (kv.first == "lineEdit_3") s.acdcLoadlineMohm = kv.second;
            else if (kv.first == "lineEdit_4") s.vrmLoadlineMohm = kv.second;
            else if (kv.first == "lineEdit_5") s.cores = kv.second;
            else if (kv.first == "lineEdit_6") s.threadsPerCore = kv.second;
            else if (kv.first == "lineEdit_7") s.coolerScore = kv.second;
            else check(false, "Unknown diesense edit control");
        }
    }
    const R84DieSensePredictor pred(pol);
    const R84DieSenseResult out = pred.predictFromStrings(s);
    result.error = out.status.error;
    result.detail = out.status.detail;
    addPanelField(result, "branch", "Branch", std::to_string(out.branchTaken));
    addPanelField(result, "current_a", "Predicted Current (A)", std::to_string(out.predictedCurrentA));
    addPanelField(result, "die_sense_mv", "Predicted Die Sense (mV)", std::to_string(out.predictedDieSenseMv));
    addPanelField(result, "legacy_b2", "Legacy Empty C2 Halving", out.legacyEmptyC2HalvingWitnessed ? "true" : "false");
}

void decodeR84EffEval(const Json &inputs,
                      BoardPanelResult &result,
                      const std::map<std::string, std::string> *edits) {
    checkAllowedKeys(inputs, {"policy", "benchmark", "vendor", "cores", "freq_mhz",
                              "score", "minutes", "seconds"});
    result.panel = "eff_cal";
    const R84S08S09Policy pol = parsePolicyField(inputs);
    R84EffInputs in;
    if (inputs.has("benchmark")) {
        in.benchmark = static_cast<R84EffBenchmark>(capture_json::uint(inputs.at("benchmark"), 9u));
    }
    if (inputs.has("vendor")) {
        in.vendor = static_cast<R84EffVendor>(capture_json::uint(inputs.at("vendor"), 1u));
    }
    if (inputs.has("cores")) {
        in.cores = capture_json::uint(inputs.at("cores"), 512u);
        in.hasCoresField = true;
    }
    if (inputs.has("freq_mhz")) {
        in.freqMhz = capture_json::uint(inputs.at("freq_mhz"), 20000u);
        in.hasFreqField = true;
    }
    if (inputs.has("score")) {
        in.score = asDoubleVal(inputs.at("score"));
        check(std::fabs(in.score) <= 1e12, "score out of physical range");
        in.hasScoreField = true;
    }
    if (inputs.has("minutes")) {
        in.minutes = asDoubleVal(inputs.at("minutes"));
        check(std::fabs(in.minutes) <= 1e9, "minutes out of physical range");
        in.hasMinutesField = true;
    }
    if (inputs.has("seconds")) {
        in.seconds = asDoubleVal(inputs.at("seconds"));
        check(std::fabs(in.seconds) <= 1e9, "seconds out of physical range");
        in.hasSecondsField = true;
    }
    if (edits) {
        for (const auto &kv : *edits) {
            if (kv.first == "freq_mhz") {
                unsigned f = 0u;
                check(parseUnsignedOrDefault(kv.second, 0u, f), "Invalid freq_mhz edit");
                in.freqMhz = f;
                in.hasFreqField = !trimAscii(kv.second).empty();
            } else if (kv.first == "score") {
                double sc = 0.0;
                check(parseDoubleOrDefault(kv.second, 0.0, sc), "Invalid score edit");
                in.score = sc;
                in.hasScoreField = !trimAscii(kv.second).empty();
            } else {
                check(false, "Unknown eff_cal edit control");
            }
        }
    }
    const R84EffEvaluator eval(pol);
    const R84EffResult out = eval.evaluate(in);
    result.error = out.status.error;
    result.detail = out.status.detail;
    addPanelField(result, "computed", "Computed", out.computed ? "true" : "false");
    addPanelField(result, "amd_noop", "AMD No-Op", out.amdUnimplementedNoOp ? "true" : "false");
    addPanelField(result, "zero_freq_guarded", "Zero Freq Guarded", out.zeroFreqGuarded ? "true" : "false");
    addPanelField(result, "efficiency", "Efficiency", formatDoubleG6(out.efficiency));
}

void decodeR84IntelVf(const Json &inputs,
                      BoardPanelResult &result,
                      const std::map<std::string, std::string> *edits) {
    checkAllowedKeys(inputs, {"policy", "is_adl", "avx", "vid_mv", "current_a",
                              "ac_ll", "dc_ll", "vrm_level"});
    result.panel = "intelvf";
    const R84S08S09Policy pol = parsePolicyField(inputs);
    R84IntelVfConfig cfg;
    if (inputs.has("is_adl")) cfg.isAdl = asBoolVal(inputs.at("is_adl"));
    if (inputs.has("ac_ll")) {
        cfg.acLlMohm = asDoubleVal(inputs.at("ac_ll"));
        check(std::fabs(cfg.acLlMohm) <= 100.0, "ac_ll out of physical range");
    }
    if (inputs.has("dc_ll")) {
        cfg.dcLlMohm = asDoubleVal(inputs.at("dc_ll"));
        check(std::fabs(cfg.dcLlMohm) <= 100.0, "dc_ll out of physical range");
    }
    if (inputs.has("vrm_level")) cfg.vrmDirectLevel = static_cast<int>(capture_json::uint(inputs.at("vrm_level"), 8u));
    bool avx = inputs.has("avx") ? asBoolVal(inputs.at("avx")) : false;
    int vid = inputs.has("vid_mv") ? static_cast<int>(capture_json::uint(inputs.at("vid_mv"), 3000u)) : 1200;
    int curr = inputs.has("current_a") ? static_cast<int>(capture_json::uint(inputs.at("current_a"), 1000u)) : 100;
    if (edits) {
        for (const auto &kv : *edits) {
            if (kv.first == "avx") avx = parseStrictBoolEdit(kv.second, "Invalid avx boolean edit");
            else check(false, "Unknown intelvf edit control");
        }
    }
    OfflineMockBus bus;
    OfflineMockEc ec;
    OfflineConstSampler sampler(vid, curr);
    R84IntelVfController ctl(bus, &ec, sampler, cfg, pol);
    const R84IntelVfPlotResult out = ctl.plotCurve(avx);
    result.error = out.status.error;
    result.detail = out.status.detail;
    addPanelField(result, "domain5_cmd", "Domain 5 Restore Cmd", formatHex32(out.pass2.restoredDomain5Cmd));
    addPanelField(result, "domain5_intact", "Domain 5 Intact", out.pass2.domain5RestoredIntact ? "true" : "false");
    addPanelField(result, "curve_points", "Curve Points", std::to_string(out.curve.size()));
    addPanelField(result, "delay_us", "Virtual Delay (us)", std::to_string(out.totalVirtualDelayUs));
}

void decodeR84HedtQuery(const Json &inputs,
                        BoardPanelResult &result,
                        const std::map<std::string, std::string> *edits) {
    checkAllowedKeys(inputs, {"policy", "mobo", "cpu_brand", "mode", "armed", "target_freq_mhz",
                              "cooler_score", "cores", "ecram45"});
    result.panel = "hedt_query";
    const R84S08S09Policy pol = parsePolicyField(inputs);
    const std::string mobo = inputs.has("mobo") ? asStr(inputs.at("mobo")) : std::string("ROG RAMPAGE VI EXTREME ENCORE");
    const std::string cpuBrand = inputs.has("cpu_brand") ? asStr(inputs.at("cpu_brand")) : std::string("Intel Core i9-10980XE");
    int modeInt = inputs.has("mode") ? static_cast<int>(capture_json::uint(inputs.at("mode"), 2u)) : 0;
    bool armed = inputs.has("armed") ? asBoolVal(inputs.at("armed")) : false;
    R84HedtQueryInputs in;
    if (inputs.has("target_freq_mhz")) in.targetFreqMhz = static_cast<int>(capture_json::uint(inputs.at("target_freq_mhz"), 8000u));
    if (inputs.has("cooler_score")) in.coolerScore = static_cast<int>(capture_json::uint(inputs.at("cooler_score"), 1000u));
    if (inputs.has("cores")) in.numberCores = static_cast<int>(capture_json::uint(inputs.at("cores"), 64u));
    if (edits) {
        for (const auto &kv : *edits) {
            if (kv.first == "armed") armed = parseStrictBoolEdit(kv.second, "Invalid armed boolean edit");
            else if (kv.first == "mode") {
                unsigned m = 0u;
                check(!trimAscii(kv.second).empty() &&
                      parseUnsignedOrDefault(kv.second, 0u, m) && m <= 2u,
                      "Invalid mode edit");
                modeInt = static_cast<int>(m);
            } else {
                check(false, "Unknown hedt_query edit control");
            }
        }
    }
    R84HedtX2999Context ctx;
    ctx.moboName = mobo;
    ctx.cpuBrand = cpuBrand;
    ctx.coreCount = in.numberCores;
    ctx.logicalCpus = in.numberCores * 2;
    ctx.coreVidsMv = {1120, 1135, 1110};
    ctx.ecRam45Actual = inputs.has("ecram45")
                            ? static_cast<std::uint8_t>(capture_json::uint(inputs.at("ecram45"), 255u))
                            : r84HedtExpectedBiosRecog(ctx.cpuBrand, ctx.logicalCpus);
    OfflineHedtCsv csv;
    OfflineMockBus bus;
    R84HedtQueryController ctl(csv, &bus, pol);
    const R84HedtX2999Result out = ctl.runX2999(
        static_cast<R84HedtX2999Mode>(modeInt), in, ctx, armed);
    result.error = out.status.error;
    result.detail = out.status.detail;
    addPanelField(result, "mode", "X2999 Mode", std::to_string(modeInt));
    addPanelField(result, "max_non_avx_mhz", "Max Non-AVX (MHz)", std::to_string(out.predictedAllCoreMhz));
    addPanelField(result, "write_blocked", "Write Blocked", out.writeBlockedBySafeGuard ? "true" : "false");
    addPanelField(result, "bios_match", "BIOS ECRAM 45 Match", out.biosEcRam45Match ? "true" : "false");
}

void decodeR84IntelClient(const Json &inputs,
                          BoardPanelResult &result,
                          const std::map<std::string, std::string> *edits) {
    checkAllowedKeys(inputs, {"policy", "is_amd", "run_get", "sample_count", "vid_mv", "cooler_score", "loadline"});
    result.panel = "intel_client";
    const R84S08S09Policy pol = parsePolicyField(inputs);
    R84IntelClientConfig cfg;
    if (inputs.has("is_amd")) cfg.isAmd = asBoolVal(inputs.at("is_amd"));
    if (inputs.has("sample_count")) cfg.sampleCount = capture_json::uint(inputs.at("sample_count"), 500u);
    if (inputs.has("cooler_score")) {
        cfg.coolerScore = asDoubleVal(inputs.at("cooler_score"));
        check(std::fabs(cfg.coolerScore) <= 10000.0, "cooler_score out of physical range");
    }
    if (inputs.has("loadline")) {
        cfg.loadline = asDoubleVal(inputs.at("loadline"));
        check(std::fabs(cfg.loadline) <= 100.0, "loadline out of physical range");
    }
    bool doGet = inputs.has("run_get") ? asBoolVal(inputs.at("run_get")) : true;
    const int vid = inputs.has("vid_mv") ? static_cast<int>(capture_json::uint(inputs.at("vid_mv"), 3000u)) : 1220;
    if (edits) {
        for (const auto &kv : *edits) {
            if (kv.first == "run_get") doGet = parseStrictBoolEdit(kv.second, "Invalid run_get boolean edit");
            else check(false, "Unknown intel_client edit control");
        }
    }
    OfflineMockBus bus;
    OfflineConstSampler sampler(vid, 80);
    R84IntelClientController ctl(bus, sampler, cfg, pol);
    if (doGet) {
        const R84IntelClientGetResult g = ctl.runGet();
        result.error = g.status.error;
        result.detail = g.status.detail;
        addPanelField(result, "amd_rejected", "AMD Rejected", g.amdRejected ? "true" : "false");
        addPanelField(result, "mean_non_avx", "Mean Non-AVX (mV)", formatDoubleG6(g.mean.nonAvxMean));
        addPanelField(result, "curve_points", "Curve Points", std::to_string(g.curveNonAvx.size()));
    } else {
        const R84IntelClientPlotResult p = ctl.requestPlot();
        result.error = p.status.error;
        result.detail = p.status.detail;
        addPanelField(result, "run_get_first", "Run Get First Guard", p.runGetFirstTriggered ? "true" : "false");
        addPanelField(result, "dialog_text", "Dialog Text", p.status.dialogText);
    }
}

void decodeR84BtLifecycle(const Json &inputs,
                          BoardPanelResult &result,
                          const std::map<std::string, std::string> *edits) {
    checkAllowedKeys(inputs, {"policy", "adapter_count", "discoverable_single", "close_panel"});
    result.panel = "bt_remote";
    const R84S08S09Policy pol = parsePolicyField(inputs);
    unsigned adapterCount = inputs.has("adapter_count") ? capture_json::uint(inputs.at("adapter_count"), 8u) : 0u;
    bool discSingle = inputs.has("discoverable_single") ? asBoolVal(inputs.at("discoverable_single")) : false;
    bool closeNow = inputs.has("close_panel") ? asBoolVal(inputs.at("close_panel")) : true;
    if (edits) {
        for (const auto &kv : *edits) {
            if (kv.first == "adapter_count") {
                check(!trimAscii(kv.second).empty() &&
                      parseUnsignedOrDefault(kv.second, 0u, adapterCount) && adapterCount <= 8u,
                      "Invalid adapter_count edit");
            } else if (kv.first == "close_panel") {
                closeNow = parseStrictBoolEdit(kv.second, "Invalid close_panel boolean edit");
            } else {
                check(false, "Unknown bt_remote edit control");
            }
        }
    }
    OfflineBtTransport tx;
    for (unsigned i = 0; i < adapterCount; ++i) {
        R8BtAdapterInfo a;
        a.address = "AA:BB:CC:DD:EE:0" + std::to_string(i);
        a.name = "hci" + std::to_string(i);
        tx.adapters_.push_back(a);
    }
    OfflineVirtualClock clk;
    R8BtSessionConfig cfg;
    cfg.discoverableOnSingleAdapter = discSingle;
    R84BtRemoteSession session(tx, clk, cfg, pol);
    const int initRc = session.initialize();
    result.error = initRc;
    addPanelField(result, "adapter_addr", "Adapter Address", session.activeAdapterAddress());
    addPanelField(result, "no_adapter_fallback", "No-Adapter Fallback", session.noAdapterFallbackUsed() ? "true" : "false");
    addPanelField(result, "discoverable", "Discoverable Requested", session.discoverableRequested() ? "true" : "false");
    addPanelField(result, "sdp_uuid", "SDP UUID", session.server().sdpRecord().serviceUuid);
    if (closeNow) {
        const R8BtCloseResult cr = session.closePanel();
        addPanelField(result, "requests_app_quit", "Requests App Quit", cr.requestsApplicationQuit ? "true" : "false");
        result.detail = cr.requestsApplicationQuit ? "Legacy quit-on-close witnessed" : "BT panel closed safely";
    } else {
        result.detail = "BT session initialized";
    }
}

void decodeR84BtPackets(const Json &inputs,
                        BoardPanelResult &result,
                        const std::map<std::string, std::string> *edits) {
    check(edits == nullptr || edits->empty(), "r84-bt-packet-codec is not editable");
    checkAllowedKeys(inputs, {"policy", "opcode", "core_count", "vrm_rails", "zero_freq", "msr19c"});
    result.panel = "bt_remote_codec";
    const R84S08S09Policy pol = parsePolicyField(inputs);
    const unsigned opcode = inputs.has("opcode") ? capture_json::uint(inputs.at("opcode"), 3u) : 0u;
    const unsigned coreCount = inputs.has("core_count") ? capture_json::uint(inputs.at("core_count"), 64u) : 4u;
    const unsigned vrmRails = inputs.has("vrm_rails") ? capture_json::uint(inputs.at("vrm_rails"), 32u) : 4u;
    const bool zeroFreq = inputs.has("zero_freq") ? asBoolVal(inputs.at("zero_freq")) : false;
    const std::uint32_t msr19c = inputs.has("msr19c") ? capture_json::word(inputs.at("msr19c")) : 0x00150000u;

    R8BtCodecDiagnostics diag;
    std::vector<std::uint8_t> frame;
    if (opcode == 0u) {
        R8BtCpuTopology topo;
        topo.logicalCores = coreCount;
        topo.physicalCores = coreCount;
        topo.vrmPresent = 1u;
        topo.vrmRailCount = static_cast<std::uint8_t>(vrmRails);
        frame = encodeBtProcessorCoresPacket(topo, pol, &diag);
    } else if (opcode == 1u) {
        std::vector<R8BtCoreTelemetry> cores(coreCount);
        for (std::size_t i = 0; i < cores.size(); ++i) {
            cores[i].freqMhz = zeroFreq ? 0u : 5000u;
            cores[i].effClkMhz = 2500u;
        }
        frame = encodeBtCoreUtilizationPacket(cores, pol, &diag);
    } else if (opcode == 2u) {
        std::vector<R8BtCoreTelemetry> cores(coreCount);
        for (std::size_t i = 0; i < cores.size(); ++i) {
            cores[i].freqMhz = 5000u;
            cores[i].effClkMhz = 4800u;
            cores[i].voltMv = 1225u;
            cores[i].useIntelDts = true;
            cores[i].msr19c = msr19c;
            cores[i].tccTempC = 100;
        }
        frame = encodeBtCoreMonitorPacket(cores, pol, &diag);
    } else {
        std::vector<R8BtVrmRail> rails(vrmRails);
        frame = encodeBtVrmPacket(rails, pol, &diag);
    }

    result.error = 0;
    result.detail = "BT opcode " + std::to_string(opcode) + " packet encoded";
    addPanelField(result, "opcode", "Opcode", std::to_string(opcode));
    addPanelField(result, "frame_bytes", "Frame Bytes", std::to_string(frame.size()));
    addPanelField(result, "zero_freq_guarded", "Zero Freq Guarded", diag.zeroFreqDivGuarded ? "true" : "false");
    addPanelField(result, "rail_capped", "VRM Rail Count Capped", diag.railCountCapped ? "true" : "false");
}

} // namespace

PanelActionTable r84S08Actions() {
    static const PanelAction kActions[] = {
        {"global", "r84-diesense-predict", true, decodeR84DieSense},
        {"global", "r84-eff-eval",         true, decodeR84EffEval},
        {"global", "r84-intel-vf-sample",  true, decodeR84IntelVf},
        {"global", "r84-hedt-query",       true, decodeR84HedtQuery},
        {"global", "r84-intel-client",     true, decodeR84IntelClient}
    };
    return PanelActionTable{kActions, sizeof(kActions) / sizeof(kActions[0])};
}

PanelActionTable r84S09Actions() {
    static const PanelAction kActions[] = {
        {"global", "r84-bt-session-lifecycle", true,  decodeR84BtLifecycle},
        {"global", "r84-bt-packet-codec",      false, decodeR84BtPackets}
    };
    return PanelActionTable{kActions, sizeof(kActions) / sizeof(kActions[0])};
}

} } // namespace octool::core
