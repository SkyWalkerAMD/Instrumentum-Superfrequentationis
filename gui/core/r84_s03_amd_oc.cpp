// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s03_amd_oc.h"

#include "board_panel.h"
#include "bounded_json.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <limits>
#include <map>
#include <new>
#include <sstream>
#include <string>
#include <vector>

namespace octool { namespace core {

// C++11 out-of-class definitions for static constexpr members
constexpr std::size_t R8AmdAm3View::kThrottleCap;
constexpr std::size_t ClkStretchDetector::kTargetSamples;

namespace {

float floatFromBits(std::uint32_t bits) {
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(float));
    return out;
}

std::string trimAscii(const std::string &s) {
    std::size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    std::size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

bool parseStrictSignedInt(const std::string &text, int &out) {
    out = 0;
    const std::string t = trimAscii(text);
    if (t.empty()) return false;
    std::size_t pos = 0;
    bool neg = false;
    if (t[pos] == '+') {
        ++pos;
    } else if (t[pos] == '-') {
        neg = true;
        ++pos;
    }
    if (pos >= t.size()) return false;
    std::uint64_t val = 0;
    const std::uint64_t limit = neg ? UINT64_C(2147483648) : UINT64_C(2147483647);
    for (; pos < t.size(); ++pos) {
        if (t[pos] < '0' || t[pos] > '9') return false;
        val = val * 10u + static_cast<std::uint64_t>(t[pos] - '0');
        if (val > limit) return false;
    }
    if (neg) {
        out = (val == UINT64_C(2147483648))
            ? std::numeric_limits<int>::min()
            : -static_cast<int>(val);
    } else {
        out = static_cast<int>(val);
    }
    return true;
}

bool parseStrictUint32(const std::string &text, int base, std::uint32_t &out) {
    out = 0;
    std::string t = trimAscii(text);
    if (t.empty()) return false;
    if (base == 16 && t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
        t = t.substr(2);
    }
    if (t.empty()) return false;
    std::uint64_t acc = 0;
    for (std::size_t i = 0; i < t.size(); ++i) {
        const char c = t[i];
        unsigned d = 255u;
        if (c >= '0' && c <= '9') d = static_cast<unsigned>(c - '0');
        else if (base == 16 && c >= 'a' && c <= 'f') d = static_cast<unsigned>(c - 'a' + 10);
        else if (base == 16 && c >= 'A' && c <= 'F') d = static_cast<unsigned>(c - 'A' + 10);
        if (d >= static_cast<unsigned>(base)) return false;
        acc = acc * static_cast<std::uint64_t>(base) + d;
        if (acc > UINT64_C(0xffffffff)) return false;
    }
    out = static_cast<std::uint32_t>(acc);
    return true;
}

int parseLenientQtInt(const std::string &text) {
    int v = 0;
    return parseStrictSignedInt(text, v) ? v : 0;
}

std::string formatHexU32(std::uint32_t v) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::nouppercase << v;
    return oss.str();
}

std::string formatHexU8(std::uint8_t v) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::nouppercase << std::setw(2) << std::setfill('0')
        << static_cast<unsigned>(v);
    return oss.str();
}

std::string formatDoubleFixed(double v, int prec = 3) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(prec) << v;
    return oss.str();
}

// ============================================================================
// Verified Regression Tables (Decoded Directly from octool-linux/octool)
// empirical_model_unverified = true on ALL regression outputs!
// ============================================================================

// xfr_sim::calculate_vid >8 cores (0x168b2a0, 41 entries)
const std::array<double, 41> kXfrVidGt8Table{{
    1.137272005, 0.018027431, -0.03127495, 0.000241493, 0.000334802,
    0.033452752, -0.030583984, 0.022943622, -0.015238462, 0.008021511,
    0.007634285, 0.004162172, -0.000323863, 0.000378063, -0.013824421,
    -3.67e-06, -0.000451828, -0.010136461, -0.000982209, 0.001877977,
    0.000365293, 0.304311291, 0.478001758, -0.199261045, -0.041159673,
    0.007344509, -0.011665199, 0.014279475, -0.014680079, 0.022372928,
    0.034558268, 0.005076828, 0.044049364, -0.000288656, 0.000774746,
    -0.000128606, 0.000964478, -0.000745667, -0.001757519, 0.002070696,
    0.000707971
}};

// xfr_sim::calculate_vid <=8 cores (0x168b540, 29 entries)
const std::array<double, 29> kXfrVidLe8Table{{
    1.065721051501, 0.015775664555, -0.034150468346, 0.000626992882,
    0.000210222048, 0.035088496969, -0.027425302137, 0.02446943108,
    -0.016455073214, 0.006705945233, 0.007257567625, 0.002432462238,
    -0.000512632892, 0.004310540188, 0.013519857649, 2.3176642e-05,
    4.3008845e-05, -0.020974954151, 0.00619420867, 0.427198987266,
    0.398590920626, 0.016872049455, -0.021811779805, 0.021808622652,
    0.029106822053, -0.00094550308, 0.00082154138, -0.00135335521,
    -0.00133304828
}};

// xfr_sim::calculate_freqc (0x168abc0, 20 entries)
const std::array<double, 20> kXfrFreqcTable{{
    9.975492207, -0.032646284, 0.072941389, -0.01399742, 0.011715422,
    0.030493163, -0.166016307, -0.030612409, -0.001781593, -0.035218062,
    -4.498964824, 5.11865282, -0.294206057, -4.834447788, -0.091188385,
    0.002466994, 0.018683528, -0.00198838, -0.000315977, 0.009512667
}};

// xfr_sim::calculate_voltc (0x168ad00, 21 entries)
const std::array<double, 21> kXfrVoltcTable{{
    0.379062572, -0.03540261, 0.063021765, 0.000350098, -0.002304638,
    0.034609267, 0.057044197, -0.012394412, -0.000812016, -0.043681167,
    -7.453606336, 7.411230462, 0.019304106, 0.614103656, -0.075247499,
    0.012328391, 0.005263133, -0.000621233, 0.079814195, -0.000430845,
    -0.000805867
}};

// xfr_sim::calculate_freq2 (0x168bbd8, 5 entries)
const std::array<double, 5> kXfrFreq2Table{{
    3.619163235818419, 0.0125468408602778, -0.01303608440381065,
    0.004370650311832591, -0.002373264374078587
}};

// amdvf::get_current_threshc (0x166dd28, 5 entries)
const std::array<double, 5> kAmdVfCurrentThreshTable{{
    -21.62246743, 2.282550709, -18.80205569, -0.423222148, 1.405590112
}};

// amdvf::calculate_freq2c (0x166dd58..0x166ddb8)
const std::array<double, 12> kAmdVfFreq2cCoeffs{{
    2875.177328, 7.635677881, -28.04680736, -13.99956791, 9.604765745,
    7.728829563, 0.8868855, -0.009081672, -4.666522638, -1.999938274,
    -0.032181625, 5.12e-05
}};

// amdvf::calculate_voltc (0x166ddc0..0x166de30)
const std::array<double, 13> kAmdVfVoltcCoeffs{{
    211.1379958, 0.455090349, -0.549634723, 0.821573659, 0.472654611,
    3.138733909, 3.999953089, -0.442537471, -9.891648753, -0.069561599,
    0.000808241, 1.333317696, 0.57142187
}};

// amdvf::calculate_sil_qualityc LD[21] @ 0x166bec0
const std::array<double, 21> kAmdVfSilQualityTable{{
    1.421671348, -0.17237455, 0.630295021, 0.088899816, 0.086489358,
    17.44751226, -0.047652121, -66.2805892, -0.126604245, 0.000469785,
    -0.117511779, -0.066672356, 1.007421102, 31.84149567, -0.181155367,
    0.998012723, -0.001795353, 3.15e-06, -0.07774628, 0.332670911,
    0.142573247
}};

// 16-entry Phoenix/GPT/Strix Halo MP1_C2PMSG LUT (indices 0x40..0x4f)
const std::array<std::uint8_t, 16> kMp1GptOpcodeLut{{
    0x17, 0x18, 0x19, 0x1a, 0x1b, 0x31, 0x32, 0x33,
    0x34, 0x37, 0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x42
}};

// 12-entry Per-Core CSWTCH.945 LUT (on_smnmailbox_cmd_apply_4_clicked)
const std::array<std::uint8_t, 12> kPerCoreMailboxLut{{
    0x0c, 0x0d, 0x16, 0x17, 0x1a, 0x1b,
    0x1e, 0x1f, 0x15, 0x16, 0x1d, 0x1e
}};

// RW_MMIO_AMD FCH MISC 0x10 [12:4] integer BCLK LUT (56 entries @ 0x1644190, 96..151 MHz)
// Note: kFchBclkIntLut[idx] == 96 + (idx ^ 4)
const std::array<int, 56> kFchBclkIntLut{{
    100, 101, 102, 103,  96,  97,  98,  99,
    108, 109, 110, 111, 104, 105, 106, 107,
    116, 117, 118, 119, 112, 113, 114, 115,
    124, 125, 126, 127, 120, 121, 122, 123,
    132, 133, 134, 135, 128, 129, 130, 131,
    140, 141, 142, 143, 136, 137, 138, 139,
    148, 149, 150, 151, 144, 145, 146, 147
}};

// CSWTCH.1898 @ 0x16485e0: vrm192c/vrm2206::rd_ocp_warn ICCMAX scale LUT (indices 1..7)
const std::array<double, 7> kVrmOcpWarnIccmaxLut{{
    31.96, 63.937, 27.875, 255.0, 510.0, 1020.0, 2040.0
}};

int sendMp1Checked(R8AmdSmuTransport &smu, std::uint8_t cmd, std::uint32_t arg,
                   CpuFunctionsStatus &st) {
    const R8AmdSmuReply rep = smu.mp1SmuCmd(cmd, arg);
    if (rep.transportError != 0) {
        st.error = rep.transportError;
        return st.error;
    }
    if (rep.smuStatus != 0x01u) {
        st.error = -EIO;
        st.dialogTitle = "Response";
        st.dialogBody = "Failure : " + formatAmdSmuFailureCode(rep.smuStatus);
        return st.error;
    }
    st.appliedActions.push_back("mp1_c2pmsg(" + formatHexU8(cmd) + "," + std::to_string(arg) + ")");
    return 0;
}

int sendBiosSmuChecked(R8AmdSmuTransport &smu, std::uint8_t cmd, std::uint64_t arg,
                       CpuFunctionsStatus &st) {
    const R8AmdSmuReply rep = smu.biosSmuCmd(cmd, arg);
    if (rep.transportError != 0) {
        st.error = rep.transportError;
        return st.error;
    }
    if (rep.smuStatus != 0x01u) {
        st.error = -EIO;
        st.dialogTitle = "Response";
        st.dialogBody = "Failure : " + formatAmdSmuFailureCode(rep.smuStatus);
        return st.error;
    }
    st.appliedActions.push_back("smu_cmd2(" + formatHexU8(cmd) + "," + std::to_string(arg) + ")");
    return 0;
}

// RW_MMIO_AMD::Wr_FCH_MISC (0x239c10) + CG1_cfg_update_req (0x239be0)
int writeFchMiscField(R8LowLevelBus &bus, std::uint64_t regOff, std::uint32_t fieldVal,
                      unsigned loBit, unsigned hiBit) {
    static constexpr std::uint64_t kFchMiscBase = UINT64_C(0xfed80e00);
    if (loBit > hiBit || hiBit >= 32u) return -EINVAL;
    std::uint64_t cur = 0;
    int rc = r8MmioRead(bus, kFchMiscBase, regOff, 4, cur);
    if (rc != 0) return rc;

    const unsigned width = (hiBit - loBit) + 1u;
    const std::uint32_t fieldMask = (width == 32u) ? 0xffffffffu : ((1u << width) - 1u);
    const std::uint32_t shiftedMask = fieldMask << loBit;
    const std::uint32_t next =
        (static_cast<std::uint32_t>(cur & UINT64_C(0xffffffff)) & ~shiftedMask) |
        ((fieldVal & fieldMask) << loBit);
    rc = r8MmioWrite(bus, kFchMiscBase, regOff, 4, next);
    if (rc != 0) return rc;

    // CG1_cfg_update_req(): set bit 30 of FCH MISC 0x40
    std::uint64_t reg40 = 0;
    rc = r8MmioRead(bus, kFchMiscBase, 0x40u, 4, reg40);
    if (rc != 0) return rc;
    const std::uint32_t next40 =
        static_cast<std::uint32_t>(reg40 & UINT64_C(0xffffffff)) | 0x40000000u;
    return r8MmioWrite(bus, kFchMiscBase, 0x40u, 4, next40);
}

std::uint32_t findFchBclkLutIndex(int mhzInt) {
    // Exact RW_MMIO_AMD::calculate_bclk (0x239b90): clamp [96, 151], linear scan LUT
    const int clamped = std::min(151, std::max(96, mhzInt));
    for (std::size_t i = 0; i < kFchBclkIntLut.size(); ++i) {
        if (kFchBclkIntLut[i] == clamped) {
            return static_cast<std::uint32_t>(i);
        }
    }
    return 0u;
}

// Helper to read a contiguous array of IEEE-754 binary32 words from PM table
int readPmFloatBlock(R8LowLevelBus &bus, std::uint64_t pmPhysBase,
                     std::uint64_t startOffset, std::size_t count,
                     std::vector<float> &out) {
    out.clear();
    out.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        std::uint64_t raw = 0;
        const std::uint64_t off = startOffset + static_cast<std::uint64_t>(i) * 4u;
        const int rc = r8MmioRead(bus, pmPhysBase, off, 4, raw);
        if (rc != 0) return rc;
        out.push_back(floatFromBits(static_cast<std::uint32_t>(raw & UINT64_C(0xffffffff))));
    }
    return 0;
}

bool queryCpuL3CacheDomain(R8LowLevelBus &bus, unsigned cpu,
                           std::uint64_t &bytesOut, unsigned &sharingShiftOut) {
    bytesOut = 0u;
    sharingShiftOut = 0u;
    for (unsigned subleaf = 0u; subleaf < 8u; ++subleaf) {
        const CpuIdReply r = bus.cpuid(cpu, 0x8000001Du, subleaf);
        if (r.error != 0) return false;
        const unsigned type = r.words[0] & 0x1Fu;
        const unsigned level = (r.words[0] >> 5) & 0x7u;
        if (type == 0u) return false;
        if (level != 3u || type != 3u) continue;

        const std::uint64_t lineBytes = static_cast<std::uint64_t>(r.words[1] & 0xFFFu) + 1u;
        const std::uint64_t partitions = static_cast<std::uint64_t>((r.words[1] >> 12) & 0x3FFu) + 1u;
        const std::uint64_t ways = static_cast<std::uint64_t>((r.words[1] >> 22) & 0x3FFu) + 1u;
        const std::uint64_t sets = static_cast<std::uint64_t>(r.words[2]) + 1u;

        std::uint64_t bytes = sets;
        const std::uint64_t factors[3] = {lineBytes, partitions, ways};
        for (std::size_t i = 0; i < 3u; ++i) {
            if (bytes > std::numeric_limits<std::uint64_t>::max() / factors[i]) {
                return false;
            }
            bytes *= factors[i];
        }
        const unsigned sharingCap = ((r.words[0] >> 14) & 0xFFFu) + 1u;
        unsigned shift = 0u;
        while (shift < 31u && (UINT64_C(1) << shift) < static_cast<std::uint64_t>(sharingCap)) {
            ++shift;
        }
        bytesOut = bytes;
        sharingShiftOut = shift;
        return bytes > 0u;
    }
    return false;
}

bool queryCpuApicId(R8LowLevelBus &bus, unsigned cpu, bool hasLeaf1e, std::uint32_t &apicOut) {
    apicOut = 0u;
    if (hasLeaf1e) {
        const CpuIdReply r1e = bus.cpuid(cpu, 0x8000001Eu, 0u);
        if (r1e.error == 0 &&
            (r1e.words[0] != 0u || r1e.words[1] != 0u || r1e.words[2] != 0u || r1e.words[3] != 0u)) {
            apicOut = r1e.words[0];
            return true;
        }
    }
    const CpuIdReply r1 = bus.cpuid(cpu, 0x00000001u, 0u);
    if (r1.error == 0 && r1.words[1] != 0u) {
        apicOut = (r1.words[1] >> 24) & 0xFFu;
        return true;
    }
    return false;
}

} // namespace

// ============================================================================
// Platform Detection, Helpers & MainWindow Launch Audit
// ============================================================================

bool isAmdZen5Bus(R8LowLevelBus &bus, unsigned cpu) {
    // If leaf 0 reports a populated vendor string, require AuthenticAMD.
    const CpuIdReply r0 = bus.cpuid(cpu, 0x00000000u, 0u);
    if (r0.error == 0 && (r0.words[1] != 0u || r0.words[2] != 0u || r0.words[3] != 0u)) {
        if (r0.words[1] != 0x68747541u || r0.words[3] != 0x69746e65u || r0.words[2] != 0x444d4163u) {
            return false;
        }
    }
    CpuIdReply r1 = bus.cpuid(cpu, 0x00000001u, 0u);
    if ((r1.error != 0 || r1.words[0] == 0u) && cpu != 0u) {
        r1 = bus.cpuid(0u, 0x00000001u, 0u);
    }
    if (r1.error != 0 || r1.words[0] == 0u) {
        return false;
    }
    const std::uint32_t eax = r1.words[0];
    const unsigned baseFam = (eax >> 8) & 0xFu;
    const unsigned extFam = (eax >> 20) & 0xFFu;
    const unsigned family = (baseFam == 0xFu) ? (baseFam + extFam) : baseFam;
    return (family == 0x1Au);
}

int detectAmdPlatformContext(R8LowLevelBus &bus, R8AmdPlatformContext &out) {
    out = R8AmdPlatformContext();
    out.isAmd = false;
    std::uint32_t idReg = 0;
    const int rc = bus.pciRead(0, 0, 0, 0x00, 4, idReg);
    if (rc != 0) return rc;

    const std::uint16_t vendor = static_cast<std::uint16_t>(idReg & 0xffffu);
    const std::uint16_t device = static_cast<std::uint16_t>((idReg >> 16) & 0xffffu);
    out.isAmd = (vendor == 0x1022u || vendor == 0x1002u);
    if (!out.isAmd) {
        out.ccxCount = 0u;
    }

    // Match is_strix_halo (0x228bf0) & is_gpt (0x228b80) & amdvf ctor (0x73e550)
    if (vendor == 0x1022u && device == 0x1507u) {
        out.isStrixHalo = true;
        out.isGpt = true; // is_strix_halo() invokes set_to_gpt()
    } else if (vendor == 0x1022u && device == 0x1122u) {
        out.isGpt = true;
    } else if (vendor == 0x1022u && device == 0x14d8u) {
        out.isRaphael = true;
    } else if (vendor == 0x1022u && device == 0x14a4u) {
        out.isRaphael = true; // word [this+0x1012] = 0x0101
        out.isTr5 = true;
    } else if (vendor == 0x1022u && device == 0x14b5u) {
        out.isPhoenix = true;
    }

    // Refine AMD Zen 4 (19h) vs Zen 5 (1Ah) via CPUID leaf 1 (both Raphael 19h/61h
    // and Granite Ridge 1Ah/44h share PCI 1022:14d8; Shimada Peak 1Ah shares 1022:14a4).
    // Minimal offline mock buses returning error or eax == 0 keep PCI-ID-only flags.
    unsigned cpuFamily = 0u;
    const CpuIdReply r1 = bus.cpuid(0u, 0x00000001u, 0u);
    if (r1.error == 0 && r1.words[0] != 0u) {
        const std::uint32_t eax = r1.words[0];
        const unsigned baseFam = (eax >> 8) & 0xFu;
        const unsigned extFam = (eax >> 20) & 0xFFu;
        const unsigned family = (baseFam == 0xFu) ? (baseFam + extFam) : baseFam;
        const unsigned baseMod = (eax >> 4) & 0xFu;
        const unsigned extMod = (eax >> 16) & 0xFu;
        const unsigned model = (baseFam == 0xFu || baseFam == 0x6u)
            ? ((extMod << 4) | baseMod)
            : baseMod;
        cpuFamily = family;
        out.familyType = static_cast<std::uint8_t>(family & 0xFFu);
        out.cpuModel = static_cast<std::uint8_t>(model & 0xFFu);

        if (out.isAmd) {
            if (family == 0x1Au) {
                if (vendor == 0x1022u && device == 0x14a4u) {
                    out.isShimada = true;
                    out.isTr5 = true;
                    out.isRaphael = false;
                    out.isGranite = false;
                } else if (!out.isStrixHalo && !out.isGpt && !out.isTr5 && !out.isPhoenix) {
                    out.isGranite = true;
                    out.isRaphael = false;
                }
            } else if (family == 0x19u && vendor == 0x1022u && device == 0x14d8u) {
                out.isRaphael = true;
                out.isGranite = false;
            }
        }
    }

    // Query CPUID extended brand string (0x80000002..0x80000004) and AMD core topology
    // (0x80000008 NC logical threads + 0x8000001E ThreadsPerCore).
    const CpuIdReply rExtMax = bus.cpuid(0u, 0x80000000u, 0u);
    if (rExtMax.error == 0 && rExtMax.words[0] >= 0x80000004u) {
        char brandBuf[49];
        std::memset(brandBuf, 0, sizeof(brandBuf));
        bool brandOk = true;
        for (unsigned i = 0; i < 3u; ++i) {
            const CpuIdReply rb = bus.cpuid(0u, 0x80000002u + i, 0u);
            if (rb.error != 0) {
                brandOk = false;
                break;
            }
            for (unsigned w = 0; w < 4u; ++w) {
                const std::uint32_t word = rb.words[w];
                const std::size_t off = static_cast<std::size_t>(i * 16u + w * 4u);
                brandBuf[off + 0u] = static_cast<char>(word & 0xffu);
                brandBuf[off + 1u] = static_cast<char>((word >> 8) & 0xffu);
                brandBuf[off + 2u] = static_cast<char>((word >> 16) & 0xffu);
                brandBuf[off + 3u] = static_cast<char>((word >> 24) & 0xffu);
            }
        }
        if (brandOk) {
            std::string rawBrand;
            rawBrand.reserve(48u);
            for (std::size_t i = 0; i < 48u; ++i) {
                if (brandBuf[i] == '\0') break;
                rawBrand.push_back(brandBuf[i]);
            }
            const std::string trimmed = trimAscii(rawBrand);
            if (!trimmed.empty()) {
                out.cpuBrand = trimmed;
            }
        }
    }

    if (out.isAmd && rExtMax.error == 0 && rExtMax.words[0] >= 0x80000008u) {
        const CpuIdReply r8 = bus.cpuid(0u, 0x80000008u, 0u);
        if (r8.error == 0 && (r8.words[0] != 0u || r8.words[2] != 0u)) {
            const unsigned logical = (r8.words[2] & 0xFFu) + 1u;
            unsigned threadsPerCore = 1u;
            if (rExtMax.words[0] >= 0x8000001Eu) {
                const CpuIdReply r1e = bus.cpuid(0u, 0x8000001Eu, 0u);
                if (r1e.error == 0) {
                    threadsPerCore = ((r1e.words[1] >> 8) & 0xFFu) + 1u;
                }
            }
            out.logicalCpus = logical;
            out.physicalCores = std::max(1u, logical / threadsPerCore);
            const bool eightCoreCcx = out.isGranite || out.isRaphael || out.isShimada ||
                                      out.isStrixHalo || out.isGpt || out.isPhoenix ||
                                      cpuFamily >= 0x19u;
            out.ccxCount = eightCoreCcx
                ? std::max(1u, (out.physicalCores + 7u) / 8u)
                : std::max(1u, (out.physicalCores + 3u) / 4u);
        }
    }

    // Query CPUID 0x8000001D L3 cache topology across CCD domains to detect
    // 3D V-Cache (96 MiB/CCD) and dual-V-Cache (e.g. 9950X3D2: 96 MiB x 2 = 192 MiB).
    if (out.isAmd && rExtMax.error == 0 && rExtMax.words[0] >= 0x8000001Du) {
        static constexpr std::uint64_t kX3dMinL3Bytes =
            UINT64_C(96) * UINT64_C(1024) * UINT64_C(1024);
        std::uint64_t l3Cpu0 = 0u;
        unsigned shift0 = 0u;
        if (queryCpuL3CacheDomain(bus, 0u, l3Cpu0, shift0) && l3Cpu0 > 0u) {
            if (out.ccxCount <= 1u) {
                out.l3PerCcdBytes = l3Cpu0;
                out.l3TotalBytes = l3Cpu0;
                out.isX3d = (l3Cpu0 >= kX3dMinL3Bytes);
                out.isDualX3d = false;
            } else {
                const bool hasLeaf1e = (rExtMax.words[0] >= 0x8000001Eu);
                std::map<std::uint32_t, std::uint64_t> domainsByCacheId;
                std::uint32_t apic0 = 0u;
                if (queryCpuApicId(bus, 0u, hasLeaf1e, apic0)) {
                    domainsByCacheId[apic0 >> shift0] = l3Cpu0;
                }
                const unsigned scanLimit = std::min(out.logicalCpus, 256u);
                for (unsigned cpu = 1u; cpu < scanLimit; ++cpu) {
                    std::uint32_t apic = 0u;
                    if (!queryCpuApicId(bus, cpu, hasLeaf1e, apic)) {
                        continue;
                    }
                    const std::uint32_t cid = apic >> shift0;
                    if (domainsByCacheId.find(cid) != domainsByCacheId.end()) {
                        continue;
                    }
                    std::uint64_t l3Cpu = 0u;
                    unsigned sh = 0u;
                    if (queryCpuL3CacheDomain(bus, cpu, l3Cpu, sh) && l3Cpu > 0u) {
                        domainsByCacheId[cid] = l3Cpu;
                    }
                }

                if (domainsByCacheId.size() >= 2u) {
                    std::uint64_t maxDomain = 0u;
                    std::uint64_t totalBytes = 0u;
                    unsigned x3dDomains = 0u;
                    for (std::map<std::uint32_t, std::uint64_t>::const_iterator it = domainsByCacheId.begin();
                         it != domainsByCacheId.end(); ++it) {
                        if (it->second > maxDomain) maxDomain = it->second;
                        if (totalBytes <= std::numeric_limits<std::uint64_t>::max() - it->second) {
                            totalBytes += it->second;
                        }
                        if (it->second >= kX3dMinL3Bytes) {
                            ++x3dDomains;
                        }
                    }
                    out.l3PerCcdBytes = maxDomain;
                    out.l3TotalBytes = totalBytes;
                    out.isX3d = (x3dDomains >= 1u);
                    out.isDualX3d = (x3dDomains >= 2u);
                } else {
                    // Fallback when mock/capture bus does not differentiate per-CPU APIC IDs:
                    // assume symmetric L3 per CCD across out.ccxCount domains.
                    out.l3PerCcdBytes = l3Cpu0;
                    out.l3TotalBytes = (l3Cpu0 <= std::numeric_limits<std::uint64_t>::max() / out.ccxCount)
                        ? (l3Cpu0 * static_cast<std::uint64_t>(out.ccxCount))
                        : l3Cpu0;
                    out.isX3d = (l3Cpu0 >= kX3dMinL3Bytes);
                    out.isDualX3d = (out.ccxCount >= 2u && l3Cpu0 >= kX3dMinL3Bytes);
                }
            }
        }
    }

    return 0;
}

int lockAmdTscAllThreads(R8LowLevelBus &bus, unsigned logicalCpus) {
    const int amdRc = r8RequireAmdCpu(bus);
    if (amdRc != 0) return amdRc;
    if (logicalCpus > 512u) return -EINVAL;
    const unsigned count = (logicalCpus == 0u) ? 1u : logicalCpus;
    for (unsigned cpu = 0; cpu < count; ++cpu) {
        std::uint64_t hwcr = 0;
        int rc = bus.msrRead(cpu, 0xc0010015u, hwcr);
        if (rc != 0) return rc;
        hwcr |= (UINT64_C(1) << 21); // TscFreqSel (0x200000)
        rc = bus.msrWrite(cpu, 0xc0010015u, hwcr);
        if (rc != 0) return rc;
    }
    return 0;
}

int encodeAmdOcVidCode(const R8AmdPlatformContext &ctx, int mv,
                       R84S03Mode mode, std::uint32_t &vidOut) {
    vidOut = 0;
    if (mv <= 0) return -EINVAL;
    int clamped = mv;
    if (clamped < 700) clamped = 700;
    if (clamped > 2400) clamped = 2400;

    const bool isSvi3 = ctx.isRaphael || ctx.isGranite || ctx.isShimada ||
                        ctx.isPhoenix || ctx.isGpt || ctx.isStrixHalo;
    if (isSvi3) {
        const int code = static_cast<int>((static_cast<double>(clamped) - 245.0) / 5.0);
        vidOut = static_cast<std::uint32_t>(code < 0 ? 0 : code);
        return 0;
    }

    // Legacy Zen 2/3 SVI2: (1550 - mv) / 6.25
    if (mode == R84S03Mode::SafeHardwareWrite) {
        if (clamped > 1550) clamped = 1550;
        const int code = static_cast<int>((1550.0 - static_cast<double>(clamped)) / 6.25);
        vidOut = static_cast<std::uint32_t>(code < 0 ? 0 : code);
        return 0;
    }
    // FaithfulElfReplay: witness ELF lack of upper 1550 mV clamp on SVI2
    const std::int32_t raw = static_cast<std::int32_t>((1550.0 - static_cast<double>(clamped)) / 6.25);
    vidOut = static_cast<std::uint32_t>(raw);
    return 0;
}

R8LiveAmdSmuTransport::R8LiveAmdSmuTransport(R8LowLevelBus &bus,
                                             const R8AmdPlatformContext &ctx,
                                             R84S03Mode mode,
                                             std::size_t flushWords)
    : bus_(bus), ctx_(ctx), mode_(mode), flushWords_(flushWords),
      flushCount_(0), lastFlushChecksum_(0) {}

int R8LiveAmdSmuTransport::checkReply(const R8AmdSmuReply &rep) {
    if (rep.transportError != 0) return rep.transportError;
    return (rep.smuStatus == 0x01u) ? 0 : -EIO;
}

int R8LiveAmdSmuTransport::smnRead(std::uint32_t addr, std::uint32_t &out) {
    out = 0;
    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) return amdRc;
    int rc = bus_.checkpoint();
    if (rc != 0) return rc;
    rc = bus_.pciWrite(0u, 0u, 0u, 0xf8u, 4, addr);
    if (rc != 0) return rc;
    return bus_.pciRead(0u, 0u, 0u, 0xfcu, 4, out);
}

int R8LiveAmdSmuTransport::smnWrite(std::uint32_t addr, std::uint32_t val) {
    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) return amdRc;
    int rc = bus_.checkpoint();
    if (rc != 0) return rc;
    rc = bus_.pciWrite(0u, 0u, 0u, 0xf8u, 4, addr);
    if (rc != 0) return rc;
    return bus_.pciWrite(0u, 0u, 0u, 0xfcu, 4, val);
}

int R8LiveAmdSmuTransport::waitResponse(std::uint32_t respReg, std::uint32_t &respOut) {
    respOut = 0;
    static constexpr unsigned kMaxPolls = 64u;
    for (unsigned poll = 0; poll < kMaxPolls; ++poll) {
        const int rc = smnRead(respReg, respOut);
        if (rc != 0) return rc;
        if (respOut != 0u) return 0;
        if (poll + 1u < kMaxPolls) {
            const int drc = bus_.clock().delayUs(50u);
            if (drc != 0) return drc;
        }
    }
    return -ETIMEDOUT;
}

R8AmdSmuReply R8LiveAmdSmuTransport::sendMailbox(const char *kind,
                                                 std::uint32_t msgReg,
                                                 std::uint32_t respReg,
                                                 std::uint32_t argReg,
                                                 std::uint32_t cmd,
                                                 std::uint64_t arg,
                                                 bool zeroExtraArgs) {
    R8AmdSmuReply rep;
    R8AmdSmuTraceEntry entry;
    entry.kind = kind;
    entry.cmd = cmd;
    entry.arg = arg;

    std::uint32_t preResp = 0;
    int rc = waitResponse(respReg, preResp);
    if (rc == 0) rc = smnWrite(respReg, 0u);
    if (rc == 0) rc = smnWrite(argReg, static_cast<std::uint32_t>(arg & UINT64_C(0xffffffff)));
    if (rc == 0) rc = smnWrite(argReg + 4u, static_cast<std::uint32_t>((arg >> 32) & UINT64_C(0xffffffff)));
    if (zeroExtraArgs) {
        // Exact ELF smu_cmd2 (0x222890): explicitly zero SMU_ARG2..SMU_ARG5
        if (rc == 0) rc = smnWrite(argReg + 8u, 0u);
        if (rc == 0) rc = smnWrite(argReg + 12u, 0u);
        if (rc == 0) rc = smnWrite(argReg + 16u, 0u);
        if (rc == 0) rc = smnWrite(argReg + 20u, 0u);
    }
    if (rc == 0) rc = smnWrite(msgReg, cmd);

    std::uint32_t respVal = 0;
    if (rc == 0) rc = waitResponse(respReg, respVal);
    std::uint32_t retData = 0;
    if (rc == 0) {
        rep.smuStatus = static_cast<std::uint8_t>(respVal & 0xffu);
        rc = smnRead(argReg, retData);
        if (rc == 0) rep.data = retData;
    }
    rep.transportError = rc;

    entry.transportError = rep.transportError;
    entry.smuStatus = rep.smuStatus;
    entry.data = rep.data;
    trace_.push_back(entry);
    return rep;
}

R8AmdSmuReply R8LiveAmdSmuTransport::biosSmuCmd(std::uint8_t cmd, std::uint64_t arg) {
    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) {
        R8AmdSmuReply rep;
        rep.transportError = amdRc;
        return rep;
    }
    // Exact ELF smu_cmd2 (0x222890): calls lock_tsc(), selects family BIOS-SMU mailbox,
    // zeroes SMU_ARG2..ARG5 via PCI 0:0.0 indirect SMN 0xF8/0xFC (Wr_SMU_arg @ 0x222010).
    // ELF .data (0x1c983a0..0x1c983d8) defaults Granite Ridge / Raphael / desktop to
    // SMU_DATAPORT=0x03b10530, SMU_IOPORT=0x03b1057c, SMU_ARG0=0x03b109c4.
    // set_to_shimada (0x2208e0) sets 0x03b10930 / 0x03b1097c / 0x03b109c4.
    // (RSMU 0x03b10524/0x03b10570/0x03b10a40 & 0x03b10924/0x03b10970/0x03b10a40 belong to mp1SmuCmd!)
    const int lrc = lockAmdTscAllThreads(bus_, ctx_.logicalCpus);
    if (lrc != 0) {
        R8AmdSmuReply rep;
        rep.transportError = lrc;
        return rep;
    }
    std::uint32_t msgReg = 0x03b10530u;
    std::uint32_t respReg = 0x03b1057cu;
    std::uint32_t argReg = 0x03b109c4u;
    if (ctx_.isStrixHalo || ctx_.isGpt) {
        msgReg = 0x03b10928u;
        respReg = 0x03b10978u;
        argReg = 0x03b10998u;
    } else if (ctx_.isPhoenix) {
        msgReg = 0x03b10528u;
        respReg = 0x03b10578u;
        argReg = 0x03b10998u;
    } else if (ctx_.isShimada) {
        msgReg = 0x03b10930u;
        respReg = 0x03b1097cu;
        argReg = 0x03b109c4u;
    }
    return sendMailbox("bios_smu", msgReg, respReg, argReg,
                       static_cast<std::uint32_t>(cmd), arg, true);
}

R8AmdSmuReply R8LiveAmdSmuTransport::mp1SmuCmd(std::uint8_t cmd, std::uint32_t arg) {
    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) {
        R8AmdSmuReply rep;
        rep.transportError = amdRc;
        return rep;
    }
    // Exact ELF MP1_C2PMSG (0x222c60):
    // - Phoenix/GPT/Strix Halo (and Renoir/Cezanne): 0x03b10a20 / 0x03b10a80 / 0x03b10a88 (+ 0x50200 wake)
    // - Shimada: 0x03b10924 / 0x03b10970 / 0x03b10a40
    // - Non-Shimada desktop (Granite/Raphael/Vermeer/Matisse): 0x03b10524 / 0x03b10570 / 0x03b10a40
    std::uint32_t msgReg = 0x03b10524u;
    std::uint32_t respReg = 0x03b10570u;
    std::uint32_t argReg = 0x03b10a40u;
    if (ctx_.isPhoenix || ctx_.isGpt || ctx_.isStrixHalo) {
        msgReg = 0x03b10a20u;
        respReg = 0x03b10a80u;
        argReg = 0x03b10a88u;
        const int wrc = smnWrite(0x00050200u, 1u);
        if (wrc != 0) {
            R8AmdSmuReply rep;
            rep.transportError = wrc;
            return rep;
        }
    } else if (ctx_.isShimada) {
        msgReg = 0x03b10924u;
        respReg = 0x03b10970u;
        argReg = 0x03b10a40u;
    }
    return sendMailbox("mp1_smu", msgReg, respReg, argReg,
                       static_cast<std::uint32_t>(cmd),
                       static_cast<std::uint64_t>(arg), true);
}

R8AmdSmuReply R8LiveAmdSmuTransport::testSmcCmd(std::uint32_t arg, std::uint32_t cmd, bool flag) {
    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) {
        R8AmdSmuReply rep;
        rep.transportError = amdRc;
        return rep;
    }
    const std::uint32_t msgReg = flag ? 0x03b10924u : 0x03b10530u;
    const std::uint32_t respReg = flag ? 0x03b10970u : 0x03b1057cu;
    const std::uint32_t argReg = flag ? 0x03b10a40u : 0x03b109c4u;
    return sendMailbox(flag ? "test_smc_rsmu" : "test_smc",
                       msgReg, respReg, argReg, cmd,
                       static_cast<std::uint64_t>(arg), true);
}

int R8LiveAmdSmuTransport::setOcMode(bool enable) {
    // Exact ELF enableocmode (0x2234b0) & amd_disableocmode (0x223060)
    if (enable) {
        if (ctx_.isGpt || ctx_.isStrixHalo) {
            int rc = checkReply(biosSmuCmd(0x57u, 1u));
            if (rc != 0) return rc;
            return checkReply(mp1SmuCmd(0x17u, 1u));
        }
        if (ctx_.isPhoenix) {
            return checkReply(mp1SmuCmd(0x17u, 1u));
        }
        return checkReply(biosSmuCmd(0x24u, 1u));
    }
    if (ctx_.isPhoenix || ctx_.isGpt || ctx_.isStrixHalo) {
        return checkReply(mp1SmuCmd(0x18u, 1u));
    }
    return checkReply(biosSmuCmd(0x25u, 1u));
}

int R8LiveAmdSmuTransport::setOcVidMv(int mv) {
    // Exact ELF Wr_ocvid (0x2235d0): ALWAYS encode SVI3/SVI2 VID, NEVER send raw mV!
    std::uint32_t vid = 0;
    int rc = encodeAmdOcVidCode(ctx_, mv, mode_, vid);
    if (rc != 0) return rc;
    if (ctx_.isPhoenix || ctx_.isGpt || ctx_.isStrixHalo) {
        rc = checkReply(biosSmuCmd(0x5bu, static_cast<std::uint64_t>(vid)));
        if (rc != 0) return rc;
        return checkReply(mp1SmuCmd(0x1bu, vid));
    }
    return checkReply(biosSmuCmd(0x28u, static_cast<std::uint64_t>(vid)));
}

int R8LiveAmdSmuTransport::setAllCoreFreqMhz(int mhz) {
    // Exact ELF Wr_AMD_freq: BIOSSMC_MSG_SetOverclockFreqAllCores (0x26) or GPT/Phoenix 0x59+0x19
    if (mhz <= 0 || mhz > 10000) return -EINVAL;
    const std::uint32_t uMhz = static_cast<std::uint32_t>(mhz);
    if (ctx_.isPhoenix || ctx_.isGpt || ctx_.isStrixHalo) {
        const int rc = checkReply(biosSmuCmd(0x59u, static_cast<std::uint64_t>(uMhz)));
        if (rc != 0) return rc;
        return checkReply(mp1SmuCmd(0x19u, uMhz));
    }
    return checkReply(biosSmuCmd(0x26u, static_cast<std::uint64_t>(uMhz)));
}

int R8LiveAmdSmuTransport::setPerCcxFreqMhz(int ccx, int mhz) {
    // Exact ELF per_ccx_freq (0x223a30) -> amd_per_ccd_vermeer (0x2238c0):
    // lock_tsc() + 8-core loop (Vermeer/Zen4/Zen5/GPT/Phoenix) or 4-core loop (Zen 2).
    if (ccx < 0 || ccx >= 16 || mhz <= 0 || mhz > 10000) return -EINVAL;
    int rc = lockAmdTscAllThreads(bus_, ctx_.logicalCpus);
    if (rc != 0) return rc;

    const bool isPhoenixOrGpt = ctx_.isPhoenix || ctx_.isGpt || ctx_.isStrixHalo;
    const bool isEightCoreCcd = (ctx_.familyType == 0x13u) || ctx_.isRaphael ||
                                ctx_.isGranite || ctx_.isShimada || isPhoenixOrGpt;
    const std::uint32_t mhzField = static_cast<std::uint32_t>(mhz) & 0xfffffu;

    if (isEightCoreCcd) {
        const std::uint32_t ccdField = (static_cast<std::uint32_t>(ccx) & 0xfu) << 28;
        for (unsigned core = 0; core < 8u; ++core) {
            const std::uint32_t packed = ccdField | (core << 20) | mhzField;
            if (isPhoenixOrGpt) {
                rc = checkReply(biosSmuCmd(0x5au, static_cast<std::uint64_t>(packed)));
                if (rc != 0) return rc;
                rc = checkReply(mp1SmuCmd(0x1au, packed));
                if (rc != 0) return rc;
            } else {
                rc = checkReply(biosSmuCmd(0x27u, static_cast<std::uint64_t>(packed)));
                if (rc != 0) return rc;
            }
        }
        return 0;
    }

    // Legacy Zen 2 4-core CCX: 2 CCXs per CCD, 4 cores per CCX
    const std::uint32_t ccdField = (static_cast<std::uint32_t>(ccx / 2) & 0xfu) << 28;
    const std::uint32_t ccxField = (static_cast<std::uint32_t>(ccx % 2) & 0xfu) << 24;
    for (unsigned core = 0; core < 4u; ++core) {
        const std::uint32_t packed = ccdField | ccxField | (core << 20) | mhzField;
        rc = checkReply(biosSmuCmd(0x27u, static_cast<std::uint64_t>(packed)));
        if (rc != 0) return rc;
    }
    return 0;
}

int R8LiveAmdSmuTransport::setPerCoreFreqMhz(int ccd, int ccx, int core, int mhz) {
    // Exact ELF one_core_freq2 (0x2232e0): 0x27 or GPT/Phoenix 0x5a+0x1a
    if (ccd < 0 || ccd >= 16 || ccx < 0 || ccx >= 16 || core < 0 || core >= 16 ||
        mhz <= 0 || mhz > 10000) {
        return -EINVAL;
    }
    int rc = lockAmdTscAllThreads(bus_, ctx_.logicalCpus);
    if (rc != 0) return rc;

    const std::uint32_t packed =
        ((static_cast<std::uint32_t>(ccd) & 0xfu) << 28) |
        ((static_cast<std::uint32_t>(ccx) & 0xfu) << 24) |
        ((static_cast<std::uint32_t>(core) & 0xfu) << 20) |
        (static_cast<std::uint32_t>(mhz) & 0xfffffu);
    if (ctx_.isPhoenix || ctx_.isGpt || ctx_.isStrixHalo) {
        rc = checkReply(biosSmuCmd(0x5au, static_cast<std::uint64_t>(packed)));
        if (rc != 0) return rc;
        return checkReply(mp1SmuCmd(0x1au, packed));
    }
    return checkReply(biosSmuCmd(0x27u, static_cast<std::uint64_t>(packed)));
}

int R8LiveAmdSmuTransport::setPboFmaxOffset(std::uint32_t offsetMhz) {
    const bool isAm5OrNewer = ctx_.isRaphael || ctx_.isGranite || ctx_.isShimada ||
                              ctx_.isGpt || ctx_.isStrixHalo || ctx_.isPhoenix;
    return checkReply(mp1SmuCmd(isAm5OrNewer ? 0x70u : 0x6du, offsetMhz));
}

int R8LiveAmdSmuTransport::setCurveOptAllCore(int value) {
    // Exact ELF AMD_PM_LOG::set_curve_opt (0x240690): sign-extended int64 arg
    const std::uint64_t arg = static_cast<std::uint64_t>(static_cast<std::int64_t>(value));
    const std::uint8_t cmd = (ctx_.isGpt || ctx_.isStrixHalo) ? 0x4cu : 0x36u;
    return checkReply(biosSmuCmd(cmd, arg));
}

int R8LiveAmdSmuTransport::setCurveOptPerCore(int ccd, int core, int value) {
    // Exact ELF AMD_PM_LOG::set_curve_opt_percore (0x240890)
    const std::uint32_t packed = packGptPerCoreCurveOptArg(ccd, core, value);
    const std::uint64_t arg = static_cast<std::uint64_t>(
        static_cast<std::int64_t>(static_cast<std::int32_t>(packed)));
    const std::uint8_t cmd = (ctx_.isGpt || ctx_.isStrixHalo) ? 0x4bu : 0x35u;
    return checkReply(biosSmuCmd(cmd, arg));
}

int R8LiveAmdSmuTransport::toggleDynamicMem(bool enable) {
    return checkReply(biosSmuCmd(0x56u, enable ? 1u : 0u));
}

int R8LiveAmdSmuTransport::flushCacheX3d() {
    std::int32_t checksum = 0;
    const int rc = flushCacheX3dBounded(flushWords_, mode_, checksum);
    if (rc == 0) {
        ++flushCount_;
        lastFlushChecksum_ = checksum;
    }
    return rc;
}

int flushCacheX3dBounded(std::size_t words, R84S03Mode mode, std::int32_t &checksumOut) {
    checksumOut = 0;
    // Original ELF allocates 26,000,000 uint64_t (~198.4 MiB) with unchecked malloc.
    // Cap SafeHardwareWrite at 33,554,432 words (256 MiB / 32 Mi words, supporting
    // dual-V-Cache 192 MiB L3 CPUs such as 9950X3D2) and reject 0.
    static constexpr std::size_t kSafeMaxWords = kAmdX3dFlushSafeMaxWords;
    if (words == 0u) return -EINVAL;
    if (mode == R84S03Mode::SafeHardwareWrite && words > kSafeMaxWords) {
        return -ENOMEM;
    }
    std::uint64_t *buf = new (std::nothrow) std::uint64_t[words];
    if (!buf) {
        return -ENOMEM;
    }
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < words; ++i) {
        buf[i] = (static_cast<std::uint64_t>(i) * UINT64_C(0x9e3779b97f4a7c15) + i) >> 1;
    }
    for (std::size_t i = 0; i < words; ++i) {
        sum += buf[i];
    }
    delete[] buf;
    checksumOut = static_cast<std::int32_t>(sum & UINT64_C(0xffffffff));
    return 0;
}

std::string formatAmdSmuFailureCode(std::uint8_t status) {
    // Exact verified strings from get_amd_smu_failure_code (0x2286c0),
    // preserving trailing space on 0xfd and 0xfe.
    switch (status) {
    case 0x01u: return "BIOSSMC_Result_OK";
    case 0xfcu: return "BIOSSMC_Result_CmdRejectedBusy";
    case 0xfdu: return "BIOSSMC_Result_CmdRejectedPrereq ";
    case 0xfeu: return "BIOSSMC_Result_UnknownCmd ";
    case 0xffu: return "BIOSSMC_Result_Failed";
    default:    return "Unknown Error";
    }
}

std::uint8_t encodeAsusAmdDramVoltageMv(std::uint32_t mv) {
    // Exact verified formula from cpufunctions::on_Write_button_{2,3,4}_clicked
    // (0x77de65..0x77e112): 10 mV/step signed offset around 1200 mV (0x4b0).
    if (mv <= 499u) return 0xc6u; // 0x80 | 70 (-700 mV -> 500 mV)
    if (mv > 2200u) return 0x64u; // +100 (+1000 mV -> 2200 mV)
    if (mv > 1200u) {
        return static_cast<std::uint8_t>((mv - 1200u) / 10u);
    }
    if (mv == 1200u) return 0x00u;
    return static_cast<std::uint8_t>(0x80u | ((1200u - mv) / 10u));
}

R8MainWindowLaunchResult evaluateMainWindowS03Launch(const R8AmdPlatformContext &ctx,
                                                     const std::string &actionName,
                                                     R84S03Mode mode) {
    R8MainWindowLaunchResult res;
    if (actionName == "AMDcpu") {
        res.targetPanel = "cpufunctions";
        res.visibleInMenu = ctx.isAmd;
        res.launched = ctx.isAmd;
        if (!ctx.isAmd) {
            res.error = -ENOTSUP;
            res.warningTitle = "Error";
            res.warningText = "Not Supported!";
        }
        return res;
    }
    if (actionName == "actionAMD_V_F") {
        res.targetPanel = "amdvf";
        res.visibleInMenu = ctx.isAmd;
        res.launched = ctx.isAmd;
        if (!ctx.isAmd) {
            res.error = -ENOTSUP;
            res.warningTitle = "Error";
            res.warningText = "Not Supported!";
        }
        return res;
    }
    if (actionName == "actionClk_Stretch_Detect") {
        res.targetPanel = "clkstretch";
        res.visibleInMenu = ctx.isAmd;
        res.launched = ctx.isAmd;
        if (!ctx.isAmd) {
            res.error = -ENOTSUP;
            res.warningTitle = "Error";
            res.warningText = "Not Supported!";
        }
        return res;
    }
    if (actionName == "actionAMD_Monitor") {
        res.targetPanel = (ctx.isTr5 && ctx.physicalCores > 16u) ? "amd_am4" : "amd_am3";
        res.visibleInMenu = ctx.isAmd;
        res.launched = ctx.isAmd;
        if (!ctx.isAmd) {
            res.error = -ENOTSUP;
            res.warningTitle = "Error";
            res.warningText = "Not Supported!";
        }
        return res;
    }
    if (actionName == "actionAMD_UMC") {
        res.targetPanel = "amd_umc";
        res.visibleInMenu = ctx.isAmd;
        res.launched = ctx.isAmd;
        if (!ctx.isAmd) {
            res.error = -ENOTSUP;
            res.warningTitle = "Error";
            res.warningText = "Not Supported!";
        }
        return res;
    }
    if (actionName == "actionAMD_By_Core_Use" ||
        actionName == "actionAMD_OC_Slipper" ||
        actionName == "actionAMD_XFR_Simulator") {
        if (actionName == "actionAMD_By_Core_Use") res.targetPanel = "amd_bycore";
        else if (actionName == "actionAMD_OC_Slipper") res.targetPanel = "slip";
        else res.targetPanel = "xfr_sim";
        res.visibleInMenu = false; // ALWAYS_HIDDEN in release Linux menu
        if (!ctx.isAmd) {
            res.error = -ENOTSUP;
            res.launched = false;
            res.warningTitle = "Error";
            res.warningText = "Not Supported!";
            // Original ELF allocates widget BEFORE check_if_amd(), leaking on non-AMD!
            res.preallocLeakWitnessed = (mode == R84S03Mode::FaithfulElfReplay);
            return res;
        }
        res.launched = true;
        return res;
    }
    res.error = -EINVAL;
    return res;
}

// ============================================================================
// Strix Halo AMD_PM_LOG (12-Group Raw Decoder) & amd_am3 Projection
// ============================================================================

int readStrixHaloPmTable(R8LowLevelBus &bus, std::uint64_t pmPhysBase, unsigned numCores,
                         R84S03Mode mode, R8StrixHaloPmSnapshot &out,
                         std::uint32_t layoutVersion) {
    out = R8StrixHaloPmSnapshot();
    out.isStrixHalo = true;
    // Non-negotiable integrity flags: never fabricate physical calibration.
    out.same_boot_verified = false;
    out.physical_unit_verified = false;

    const int amdRc = r8RequireAmdCpu(bus);
    if (amdRc != 0) return amdRc;

    if (numCores == 0u || numCores > 256u) {
        return -EINVAL;
    }

    // Legacy quirk pm_log_strix_halo_version_not_stored:
    // Original ELF at 0x2d6c0a jumps to 0x2d5d44, skipping mov [rbx+0xcf0], eax.
    if (mode == R84S03Mode::SafeHardwareWrite) {
        out.versionStoredInCtor = true;
        out.tableVersion = layoutVersion;
    } else {
        out.versionStoredInCtor = false;
        out.tableVersion = 0;
    }

    int rc = 0;
    // Group 1: 69 floats @ 0x000..0x114
    rc = readPmFloatBlock(bus, pmPhysBase, 0x000u, 69u, out.powerThermalRails);
    if (rc != 0) return rc;
    // Group 2: 10 floats @ 0x114..0x13c
    rc = readPmFloatBlock(bus, pmPhysBase, 0x114u, 10u, out.vddCcdTelemetry);
    if (rc != 0) return rc;
    // Group 3: 5 floats @ 0x13c..0x150 (+4 B gap at 0x150)
    rc = readPmFloatBlock(bus, pmPhysBase, 0x13cu, 5u, out.socTelemetry);
    if (rc != 0) return rc;
    // Group 4: 47 floats @ 0x154..0x210 (+0x90 B gap 0x210..0x29f)
    rc = readPmFloatBlock(bus, pmPhysBase, 0x154u, 47u, out.residencyThrottle);
    if (rc != 0) return rc;
    // Group 5: 24 floats @ 0x2a0..0x300
    rc = readPmFloatBlock(bus, pmPhysBase, 0x2a0u, 24u, out.voltageLimits);
    if (rc != 0) return rc;
    // Group 6: 31 floats @ 0x300..0x37c
    rc = readPmFloatBlock(bus, pmPhysBase, 0x300u, 31u, out.dfPstatesFabric);
    if (rc != 0) return rc;
    // Group 7a: 14 target clocks @ 0x4e0..0x518
    rc = readPmFloatBlock(bus, pmPhysBase, 0x4e0u, 14u, out.clocksTarget);
    if (rc != 0) return rc;
    // Group 7b: 14 actual clocks @ 0x544..0x57c
    rc = readPmFloatBlock(bus, pmPhysBase, 0x544u, 14u, out.clocksActual);
    if (rc != 0) return rc;
    // Group 8: 8 GFX DPM @ 0x694..0x6b4
    rc = readPmFloatBlock(bus, pmPhysBase, 0x694u, 8u, out.gfxDpm);
    if (rc != 0) return rc;
    // Group 9: 8 NPUCLK DPM @ 0x6d4..0x6f4
    rc = readPmFloatBlock(bus, pmPhysBase, 0x6d4u, 8u, out.npuclkDpm);
    if (rc != 0) return rc;
    // Group 10: 5 Peak/Aggregate @ 0x8f4..0x908
    rc = readPmFloatBlock(bus, pmPhysBase, 0x8f4u, 5u, out.peakAggregate);
    if (rc != 0) return rc;
    // Group 11: 9 Per-CCX @ 0xb6c..0xb90
    rc = readPmFloatBlock(bus, pmPhysBase, 0xb6cu, 9u, out.perCcx);
    if (rc != 0) return rc;

    // Group 12: 17 rows x numCores contiguous floats starting @ 0xbb0
    out.perCore.clear();
    out.perCore.resize(17u);
    std::uint64_t off = 0xbb0u;
    for (std::size_t metric = 0; metric < 17u; ++metric) {
        rc = readPmFloatBlock(bus, pmPhysBase, off, numCores, out.perCore[metric]);
        if (rc != 0) return rc;
        off += static_cast<std::uint64_t>(numCores) * 4u;
    }

    // Re-assert integrity invariants after decode
    out.same_boot_verified = false;
    out.physical_unit_verified = false;
    return 0;
}

R8AmdAm3View projectAmdAm3View(const R8StrixHaloPmSnapshot &pm) {
    R8AmdAm3View view;
    view.same_boot_verified = false;
    view.physical_unit_verified = false;
    view.isDualRailStrixHalo = pm.isStrixHalo;

    if (pm.isStrixHalo) {
        // Exact 6 dual-rail labels added in R8 amd_am3::amd_am3 (0x6e1e8e..0x6e1fdf)
        view.railLabels = {
            "VDD Voltage", "VDD Current", "VDD Power",
            "CCD Voltage", "CCD Current", "CCD Power"
        };
        // Group 2 layout (10 floats):
        // [0..4] VDD Set Volt, Tele Volt, Tele Current, Tele Power, Tele Temp
        // [5..9] CCD Set Volt, Tele Volt, Tele Current, Tele Power, Tele Temp
        const std::array<std::size_t, 6> kTeleIdx{{1u, 2u, 3u, 6u, 7u, 8u}};
        view.railValues.reserve(6u);
        for (std::size_t i = 0; i < kTeleIdx.size(); ++i) {
            const std::size_t idx = kTeleIdx[i];
            view.railValues.push_back(idx < pm.vddCcdTelemetry.size() ? pm.vddCcdTelemetry[idx] : 0.0f);
        }
    } else {
        view.railLabels = {"Core Voltage", "Core Current", "Core Power"};
        const std::array<std::size_t, 3> kCoreIdx{{1u, 2u, 3u}};
        view.railValues.reserve(3u);
        for (std::size_t i = 0; i < kCoreIdx.size(); ++i) {
            const std::size_t idx = kCoreIdx[i];
            view.railValues.push_back(idx < pm.vddCcdTelemetry.size() ? pm.vddCcdTelemetry[idx] : 0.0f);
        }
    }

    // R8 amd_am3::pm0_monitor (0x6e1150: cmp rbp, 0x1f; je): hard cap at 32 entries
    // (CCD0 0..15 + CCD1 16..31), excluding Strix Halo GFX entries 32..46.
    const std::size_t count = std::min(pm.residencyThrottle.size(), R8AmdAm3View::kThrottleCap);
    view.throttleResidencies.assign(pm.residencyThrottle.begin(),
                                    pm.residencyThrottle.begin() + static_cast<std::ptrdiff_t>(count));
    return view;
}

std::uint32_t packGptPerCoreCurveOptArg(int ccd, int core, int value) {
    // Exact R8 AMD_PM_LOG::set_curve_opt_percore (0x240890):
    // (ccd << 28) | ((core & 0xf) << 20) | (val & 0x0f0fffff)
    const std::uint32_t uCcd = static_cast<std::uint32_t>(ccd) << 28;
    const std::uint32_t uCore = (static_cast<std::uint32_t>(core) & 0xfu) << 20;
    const std::uint32_t uVal = static_cast<std::uint32_t>(value) & 0x0f0fffffu;
    return uCcd | uCore | uVal;
}

R8AmdSmuReply applyGptCurveOptAllCore(const R8AmdPlatformContext &ctx, int value, R8AmdSmuTransport &smu) {
    if (ctx.isGpt || ctx.isStrixHalo) {
        return smu.biosSmuCmd(0x4cu, static_cast<std::uint64_t>(static_cast<std::int64_t>(value)));
    }
    R8AmdSmuReply r;
    r.transportError = smu.setCurveOptAllCore(value);
    r.smuStatus = (r.transportError == 0) ? 0x01u : 0xffu;
    return r;
}

R8AmdSmuReply applyGptCurveOptPerCore(int ccd, int core, int value, R8AmdSmuTransport &smu) {
    const std::uint32_t packed = packGptPerCoreCurveOptArg(ccd, core, value);
    return smu.biosSmuCmd(0x4bu, static_cast<std::uint64_t>(packed));
}

// ============================================================================
// 1. cpufunctions Core Implementation
// ============================================================================

std::vector<std::string> buildCpuFunctionsSmnCmdList(const std::vector<std::string> &rawList) {
    std::vector<std::string> out;
    out.reserve(rawList.size() + 1u);
    for (std::size_t i = 0; i < rawList.size(); ++i) {
        // R8 ctor filters out "GfxVidMargin"
        if (rawList[i].find("GfxVidMargin") != std::string::npos) continue;
        out.push_back(rawList[i]);
    }
    out.push_back("Strix Halo TDC VDD 0x38");
    return out;
}

CpuFunctionsStatus applyPerCcxOcEnable3(const R8AmdPlatformContext &ctx,
                                        R8AmdSmuTransport &smu) {
    // Exact cpufunctions::on_per_ccx_oc_apply_3_clicked (0x76ef90, Unicorn-verified 3/3):
    //   isGpt (incl. Strix Halo) -> smu_cmd2(0x58, 1) + MP1_C2PMSG(0x18, 1)
    //   else if isPhoenix (f88)  -> MP1_C2PMSG(0x18, 1)
    //   else                     -> smu_cmd2(0x25, 1)
    CpuFunctionsStatus st;
    if (ctx.isGpt || ctx.isStrixHalo) {
        if (sendBiosSmuChecked(smu, 0x58u, 1u, st) != 0) return st;
        if (sendMp1Checked(smu, 0x18u, 1u, st) != 0) return st;
    } else if (ctx.isPhoenix) {
        if (sendMp1Checked(smu, 0x18u, 1u, st) != 0) return st;
    } else {
        if (sendBiosSmuChecked(smu, 0x25u, 1u, st) != 0) return st;
    }
    st.dialogTitle = "Status";
    st.dialogBody = "Applied!";
    return st;
}

CpuFunctionsStatus applyPerCcxOcTdcThm(const R8AmdPlatformContext &ctx,
                                       bool isThmPath, std::uint32_t value,
                                       R8AmdSmuTransport &smu) {
    // Exact cpufunctions::on_per_ccx_oc_apply_4_clicked (0x76f140):
    //   TDC (isThmPath == false): scaled by * 1000 (mA);
    //     if isStrixHalo: MP1(0x38, val*1000) AND fall through (never return early!)
    //     if isGpt || isStrixHalo || isPhoenix: MP1(0x39, val*1000) + MP1(0x3a, val*1000)
    //     else: MP1((isRaphael || isGranite) ? 0x57 : 0x54, val*1000)
    //   THM (isThmPath == true): unscaled (degC);
    //     if isGpt || isStrixHalo || isPhoenix: ALWAYS MP1(0x37, val);
    //       if !isStrixHalo: ALSO MP1(0x38, val)
    //     else: MP1((isRaphael || isGranite) ? 0x59 : 0x56, val)
    CpuFunctionsStatus st;
    const bool isGptOrPhoenix = ctx.isGpt || ctx.isPhoenix;
    const bool isAm5 = ctx.isRaphael || ctx.isGranite || ctx.isShimada;

    if (!isThmPath) {
        if (value > 0xffffffffu / 1000u) {
            st.error = -ERANGE;
            return st;
        }
        const std::uint32_t scaled = value * 1000u;
        if (ctx.isStrixHalo) {
            if (sendMp1Checked(smu, 0x38u, scaled, st) != 0) return st;
        }
        if (isGptOrPhoenix) {
            if (sendMp1Checked(smu, 0x39u, scaled, st) != 0) return st;
            if (sendMp1Checked(smu, 0x3au, scaled, st) != 0) return st;
        } else {
            const std::uint8_t cmd = isAm5 ? 0x57u : 0x54u;
            if (sendMp1Checked(smu, cmd, scaled, st) != 0) return st;
        }
        return st;
    }

    if (isGptOrPhoenix) {
        if (sendMp1Checked(smu, 0x37u, value, st) != 0) return st;
        if (!ctx.isStrixHalo) {
            if (sendMp1Checked(smu, 0x38u, value, st) != 0) return st;
        }
    } else {
        const std::uint8_t cmd = isAm5 ? 0x59u : 0x56u;
        if (sendMp1Checked(smu, cmd, value, st) != 0) return st;
    }
    return st;
}

CpuFunctionsStatus applyPerCcxOcLimits(const R8AmdPlatformContext &ctx,
                                       const PerCcxOcLimitsRequest &req,
                                       R8AmdSmuTransport &smu) {
    // Full 6-field PPT/TDC/EDC/THM/Fmax/Scalar handler matching on_per_ccx_oc_apply_4_clicked (0x76f140)
    CpuFunctionsStatus st;
    const bool isGptOrPhoenix = ctx.isGpt || ctx.isStrixHalo || ctx.isPhoenix;
    const bool isAm5 = ctx.isRaphael || ctx.isGranite || ctx.isShimada;

    if (req.hasPpt) {
        if (req.pptW > 0xffffffffu / 1000u) {
            st.error = -ERANGE;
            return st;
        }
        const std::uint32_t scaled = req.pptW * 1000u;
        if (isGptOrPhoenix) {
            for (std::uint8_t op = 0x31u; op <= 0x34u; ++op) {
                if (sendMp1Checked(smu, op, scaled, st) != 0) return st;
            }
        } else {
            if (sendMp1Checked(smu, isAm5 ? 0x56u : 0x53u, scaled, st) != 0) return st;
        }
    }

    if (req.hasTdc) {
        const CpuFunctionsStatus tdcSt = applyPerCcxOcTdcThm(ctx, false, req.tdcA, smu);
        st.appliedActions.insert(st.appliedActions.end(),
                                 tdcSt.appliedActions.begin(), tdcSt.appliedActions.end());
        if (tdcSt.error != 0) {
            st.error = tdcSt.error;
            st.dialogTitle = tdcSt.dialogTitle;
            st.dialogBody = tdcSt.dialogBody;
            return st;
        }
    }

    if (req.hasEdc) {
        if (req.edcA > 0xffffffffu / 1000u) {
            st.error = -ERANGE;
            return st;
        }
        const std::uint32_t scaled = req.edcA * 1000u;
        if (isGptOrPhoenix) {
            if (sendMp1Checked(smu, 0x3au, scaled, st) != 0) return st;
            if (sendMp1Checked(smu, 0x3bu, scaled, st) != 0) return st;
        } else {
            if (sendMp1Checked(smu, isAm5 ? 0x58u : 0x55u, scaled, st) != 0) return st;
        }
    }

    if (req.hasThm) {
        const CpuFunctionsStatus thmSt = applyPerCcxOcTdcThm(ctx, true, req.thmC, smu);
        st.appliedActions.insert(st.appliedActions.end(),
                                 thmSt.appliedActions.begin(), thmSt.appliedActions.end());
        if (thmSt.error != 0) {
            st.error = thmSt.error;
            st.dialogTitle = thmSt.dialogTitle;
            st.dialogBody = thmSt.dialogBody;
            return st;
        }
    }

    // Field 5 (R10-D0708-20, 0x76f140:L196-215): PBO Fmax Boost Clock Override (unscaled)
    if (req.hasFmax && !isGptOrPhoenix) {
        if (sendMp1Checked(smu, isAm5 ? 0x70u : 0x6du, req.fmaxMhz, st) != 0) return st;
    }

    // Field 6 (R10-D0708-20, 0x76f140:L216-235): PBO FIT Limit Scalar (unscaled)
    if (req.hasScalar) {
        if (isAm5) {
            if (sendMp1Checked(smu, 0x5bu, req.scalar, st) != 0) return st;
        } else {
            // BIOSSMC_MSG_SetFITLimitScalar = 0x2f
            if (sendBiosSmuChecked(smu, 0x2fu, static_cast<std::uint64_t>(req.scalar), st) != 0) return st;
        }
    }

    st.dialogTitle = "Status";
    st.dialogBody = "Applied!";
    return st;
}

CpuFunctionsStatus applyPerCcxOcCurveOpt(const R8AmdPlatformContext &ctx,
                                         bool perCore, int ccd, int core, int value,
                                         R8AmdSmuTransport &smu) {
    CpuFunctionsStatus st;
    if (ctx.isGpt || ctx.isStrixHalo) {
        const R8AmdSmuReply rep = perCore
            ? applyGptCurveOptPerCore(ccd, core, value, smu)
            : applyGptCurveOptAllCore(ctx, value, smu);
        if (rep.transportError != 0) {
            st.error = rep.transportError;
            return st;
        }
        if (rep.smuStatus != 0x01u) {
            st.error = -EIO;
            st.dialogTitle = "Response";
            st.dialogBody = "Failure : " + formatAmdSmuFailureCode(rep.smuStatus);
            return st;
        }
        st.appliedActions.push_back(perCore ? "smu_cmd2(0x4b)" : "smu_cmd2(0x4c)");
        return st;
    }
    st.error = perCore ? smu.setCurveOptPerCore(ccd, core, value) : smu.setCurveOptAllCore(value);
    if (st.error == 0) {
        st.appliedActions.push_back(perCore ? "legacy_co_percore" : "legacy_co_allcore");
    }
    return st;
}

CpuFunctionsStatus applyPerCcxOcFmax(const R8AmdPlatformContext &ctx,
                                     std::uint32_t offsetMhz,
                                     R8AmdSmuTransport &smu) {
    // PBO Fmax override helper (preserved for API compatibility; note ELF
    // on_per_ccx_oc_apply_7_clicked @ 0x770370 is readPerCcxOcImaxRailWarn).
    CpuFunctionsStatus st;
    if (ctx.isStrixHalo || ctx.isGpt) {
        if (offsetMhz > 2000u) {
            st.error = -EINVAL;
            return st;
        }
        st.appliedActions.push_back("gpt_fmax_guard");
    }
    st.error = smu.setPboFmaxOffset(offsetMhz);
    if (st.error == 0) {
        st.appliedActions.push_back("set_fmax(" + std::to_string(offsetMhz) + ")");
    }
    return st;
}

int readVrmOcpWarnAmps(std::uint16_t vrmType, std::uint8_t addr,
                       R8SmbusI2cTransport &ecSmb, R8EcTransport *ec,
                       double &ampsOut) {
    ampsOut = 0.0;
    const bool isVrm192c = (vrmType >= 0x781u && vrmType <= 0x784u);
    const bool isVrm2206 = (vrmType == 0x89eu);
    if (!isVrm192c && !isVrm2206) {
        // Matches VRM_PARENT::rd_ocp_warn (0x3d6040): unsupported VRM types return 0.0
        return 0;
    }

    int rc = 0;
    bool ecStopped = false;
    if (ec != nullptr) {
        rc = ec->stopEc();
        if (rc != 0) return rc;
        ecStopped = true;
    }

    const std::uint8_t hiByte = isVrm2206 ? 0x21u : 0x00u;
    const std::uint8_t regFd = 0xfdu;
    const std::uint8_t scaleCmd[4] = {0x00u, 0x09u, 0x00u, hiByte};
    const std::uint8_t warnCmd[4] = {0x00u, 0x28u, 0x00u, hiByte};
    std::uint8_t scaleRx[4] = {0, 0, 0, 0};
    std::uint8_t warnRx[4] = {0, 0, 0, 0};

    // 1. Select page 0
    rc = ecSmb.writeByte(addr, 0x00u, 0x00u);
    // 2. Read ICCMAX scale config (0x00000900 / 0x21000900)
    if (rc == 0) rc = ecSmb.writeBlock(addr, &regFd, 1u, scaleCmd, 4u);
    if (rc == 0) rc = ecSmb.writeByte(addr, 0xfeu, 0x21u);
    if (rc == 0) rc = ecSmb.readBlock(addr, &regFd, 1u, scaleRx, 4u);
    // 3. Read raw OCP warning byte (0x00002800 / 0x21002800)
    if (rc == 0) rc = ecSmb.writeBlock(addr, &regFd, 1u, warnCmd, 4u);
    if (rc == 0) rc = ecSmb.writeByte(addr, 0xfeu, 0x21u);
    if (rc == 0) rc = ecSmb.readBlock(addr, &regFd, 1u, warnRx, 4u);

    if (rc == 0) {
        // Exact vrm192c::rd_ocp_warn (0x3d5cd5..0x3d5ed2) & vrm2206::rd_ocp_warn (0x3d53df..0x3d551e)
        const unsigned idx = static_cast<unsigned>((scaleRx[0] >> 3) & 0x07u);
        const double iccmaxScale = (idx >= 1u && idx <= 7u)
            ? kVrmOcpWarnIccmaxLut[idx - 1u]
            : 512.0;
        ampsOut = static_cast<double>(warnRx[0]) * 4.0 * iccmaxScale * 0.001953125;
    }

    if (ecStopped) {
        const int startRc = ec->startEc();
        if (rc == 0 && startRc != 0) rc = startRc;
    }
    return rc;
}

PerCcxOcImaxWarnResult readPerCcxOcImaxRailWarn(const R8AmdPlatformContext &ctx,
                                                std::uint16_t detectedVrmType,
                                                std::uint8_t primaryAddr,
                                                R8SmbusI2cTransport &ecSmb,
                                                R8EcTransport *ec) {
    // Exact cpufunctions::on_per_ccx_oc_apply_7_clicked (0x770370..0x77068d):
    //   1. checkvrm() == 0 -> return early
    //   2. primary VRM_PARENT::rd_ocp_warn() == 0.0 -> return early
    //   3. if (isTr5 || isShimada): set "OC Mode IMax Rail0", probe EC-SMBus
    //      Rail0 (0x88 -> 0xac -> 0x84) & Rail1 (0xa0 -> 0xb0 -> 0x90) via VRM_PARENT(0x781)
    //   4. else: populate single rail from primary VRM warning
    PerCcxOcImaxWarnResult res;
    if (detectedVrmType == 0u) {
        res.vrmSupported = false;
        return res;
    }
    res.vrmSupported = true;

    double primaryA = 0.0;
    int rc = readVrmOcpWarnAmps(detectedVrmType, primaryAddr, ecSmb, ec, primaryA);
    if (rc != 0) {
        res.error = rc;
        return res;
    }
    res.primaryWarnA = primaryA;
    res.appliedActions.push_back("vrm_rd_ocp_warn(" + formatHexU8(primaryAddr) + ")");
    if (primaryA == 0.0) {
        return res;
    }

    if (ctx.isTr5 || ctx.isShimada) {
        res.dualRail = true;
        res.rail0Label = "OC Mode IMax Rail0";

        // Rail 0 probe: 0x88 -> 0xac -> fallback 0x84 (0x77046f..0x770635)
        if (ecSmb.probeAddress(0x88u) == R8BusProbeStatus::Hit) {
            res.rail0Addr = 0x88u;
        } else if (ecSmb.probeAddress(0xacu) == R8BusProbeStatus::Hit) {
            res.rail0Addr = 0xacu;
        } else {
            res.rail0Addr = 0x84u;
        }
        rc = readVrmOcpWarnAmps(0x781u, res.rail0Addr, ecSmb, ec, res.rail0WarnA);
        if (rc != 0) {
            res.error = rc;
            return res;
        }
        res.appliedActions.push_back("vrm192c_rail0(" + formatHexU8(res.rail0Addr) + ")");

        // Rail 1 probe: 0xa0 -> 0xb0 -> fallback 0x90 (0x7704f1..0x77064d)
        if (ecSmb.probeAddress(0xa0u) == R8BusProbeStatus::Hit) {
            res.rail1Addr = 0xa0u;
        } else if (ecSmb.probeAddress(0xb0u) == R8BusProbeStatus::Hit) {
            res.rail1Addr = 0xb0u;
        } else {
            res.rail1Addr = 0x90u;
        }
        rc = readVrmOcpWarnAmps(0x781u, res.rail1Addr, ecSmb, ec, res.rail1WarnA);
        if (rc != 0) {
            res.error = rc;
            return res;
        }
        res.appliedActions.push_back("vrm192c_rail1(" + formatHexU8(res.rail1Addr) + ")");
        return res;
    }

    res.dualRail = false;
    res.rail0Addr = primaryAddr;
    res.rail0WarnA = primaryA;
    return res;
}

CpuFunctionsStatus toggleCpuFunctionsDynamicMem(bool &currentState, R8AmdSmuTransport &smu) {
    CpuFunctionsStatus st;
    const bool nextState = !currentState;
    st.error = smu.toggleDynamicMem(nextState);
    if (st.error == 0) {
        currentState = nextState;
        st.appliedActions.push_back(nextState ? "toggle_dynamic_mem(1)" : "toggle_dynamic_mem(0)");
    }
    return st;
}

CpuFunctionsStatus applyOneCoreValid(int ccd, int ccx, int core, int freqMhz,
                                     bool setVid, int vidMv, R8AmdSmuTransport &smu) {
    CpuFunctionsStatus st;
    if (ccd < 0 || ccx < 0 || core < 0 || freqMhz <= 0) {
        st.error = -EINVAL;
        return st;
    }
    st.error = smu.setPerCoreFreqMhz(ccd, ccx, core, freqMhz);
    if (st.error != 0) return st;
    st.appliedActions.push_back("one_core_freq2");
    if (setVid) {
        if (vidMv <= 0) {
            st.error = -EINVAL;
            return st;
        }
        st.error = smu.setOcVidMv(vidMv);
        if (st.error != 0) return st;
        st.appliedActions.push_back("Wr_ocvid");
    }
    return st;
}

static void formatSmuDialog(const R8AmdSmuReply &rep, CpuFunctionsStatus &st) {
    st.dialogTitle = "Response";
    if (rep.transportError != 0) {
        st.error = rep.transportError;
        st.dialogBody = "Transport error";
        return;
    }
    if (rep.smuStatus == 0x01u) {
        st.dialogBody = "Success! \n Data is " + std::to_string(rep.data);
    } else {
        st.error = -EIO;
        st.dialogBody = "Failure : " + formatAmdSmuFailureCode(rep.smuStatus) +
                        std::to_string(static_cast<unsigned>(rep.smuStatus)) +
                        "\n Data is " + std::to_string(rep.data);
    }
}

CpuFunctionsStatus applySmnMailbox(int tabSubpanel, int comboIdx, const std::string &customCmdHex,
                                   std::uint64_t arg, bool flag, int ccd, int ccx, int core,
                                   R8AmdSmuTransport &smu, R84S03Mode mode) {
    CpuFunctionsStatus st;
    if (tabSubpanel == 0) {
        // Subpanel 0: BIOS SMU smu_cmd2 (on_smnmailbox_cmd_apply_clicked)
        std::uint8_t cmd = 0;
        if (!customCmdHex.empty()) {
            std::uint32_t parsed = 0;
            if (!parseStrictUint32(customCmdHex, 16, parsed) || parsed > 0xffu) {
                st.error = -EINVAL;
                return st;
            }
            cmd = static_cast<std::uint8_t>(parsed);
        } else {
            if (comboIdx < 0 || comboIdx > 0xff) {
                st.error = -EINVAL;
                return st;
            }
            cmd = static_cast<std::uint8_t>(comboIdx);
        }
        const R8AmdSmuReply rep = smu.biosSmuCmd(cmd, arg);
        formatSmuDialog(rep, st);
        st.appliedActions.push_back("smu_cmd2(" + formatHexU8(cmd) + ")");
        return st;
    }
    if (tabSubpanel == 1) {
        // Subpanel 1: MP1_C2PMSG / TEST_SMC_MSG (on_smnmailbox_cmd_apply_2_clicked, 0x774210)
        const std::uint32_t arg32 = static_cast<std::uint32_t>(arg & UINT64_C(0xffffffff));
        if (!customCmdHex.empty()) {
            std::uint32_t parsed = 0;
            if (!parseStrictUint32(customCmdHex, 16, parsed) || parsed > 0xffu) {
                st.error = -EINVAL;
                return st;
            }
            const std::uint8_t opcode = static_cast<std::uint8_t>(parsed);
            const R8AmdSmuReply rep = smu.mp1SmuCmd(opcode, arg32);
            formatSmuDialog(rep, st);
            st.appliedActions.push_back("mp1_c2pmsg(" + formatHexU8(opcode) + ")");
            return st;
        }

        static const std::array<std::uint8_t, 10> kSub1Mp1Lo{{
            0x53u, 0x54u, 0x55u, 0x56u, 0x58u, 0x06u, 0x05u, 0x08u, 0x01u, 0x02u
        }};
        static const std::array<std::uint8_t, 10> kSub1TestSmcLo{{
            0x0eu, 0x0fu, 0x12u, 0x13u, 0x14u, 0x15u, 0x18u, 0x19u, 0x1cu, 0x1du
        }};
        static const std::array<std::uint8_t, 18> kSub1TestSmcMid{{
            0x1du, 0x20u, 0x21u, 0x22u, 0x23u, 0x3eu, 0x3fu, 0x40u, 0x41u,
            0x42u, 0x43u, 0x38u, 0x39u, 0x44u, 0x45u, 0x46u, 0x47u, 0x48u
        }};
        static const std::array<std::uint8_t, 7> kSub1TestSmcHi{{
            0x49u, 0x43u, 0x33u, 0x32u, 0x31u, 0x35u, 0x38u
        }};
        static const std::array<std::uint8_t, 26> kSub1Mp1Hi{{
            0x0au, 0x0bu, 0x17u, 0x18u, 0x11u, 0x12u, 0x05u, 0x1du, 0x1eu,
            0x89u, 0x8au, 0x56u, 0x57u, 0x58u, 0x59u, 0x5bu, 0x5du, 0x5eu,
            0x70u, 0x6eu, 0x92u, 0xd5u, 0xd9u, 0xdbu, 0xdcu, 0xdeu
        }};

        if (comboIdx >= 0x00 && comboIdx <= 0x09) {
            const std::uint8_t opcode = kSub1Mp1Lo[static_cast<std::size_t>(comboIdx)];
            const R8AmdSmuReply rep = smu.mp1SmuCmd(opcode, arg32);
            formatSmuDialog(rep, st);
            st.appliedActions.push_back("mp1_c2pmsg(" + formatHexU8(opcode) + ")");
            return st;
        }
        if (comboIdx >= 0x0a && comboIdx <= 0x13) {
            const std::size_t idx = static_cast<std::size_t>(comboIdx - 0x0a);
            const std::uint8_t opcode = kSub1TestSmcLo[idx];
            const std::uint32_t effArg = ((idx & 1u) == 0u) ? arg32 : 0u;
            const R8AmdSmuReply rep = smu.testSmcCmd(effArg, opcode, false);
            formatSmuDialog(rep, st);
            st.appliedActions.push_back("test_smc(" + formatHexU8(opcode) + ")");
            return st;
        }
        if (comboIdx >= 0x14 && comboIdx <= 0x25) {
            const std::uint8_t opcode = kSub1TestSmcMid[static_cast<std::size_t>(comboIdx - 0x14)];
            const bool oddFlag = ((comboIdx & 1) != 0);
            const R8AmdSmuReply rep = smu.testSmcCmd(arg32, opcode, oddFlag);
            formatSmuDialog(rep, st);
            st.appliedActions.push_back("test_smc_generic(" + formatHexU8(opcode) + ")");
            return st;
        }
        if (comboIdx >= 0x26 && comboIdx <= 0x2c) {
            const std::uint8_t opcode = kSub1TestSmcHi[static_cast<std::size_t>(comboIdx - 0x26)];
            const R8AmdSmuReply rep = smu.testSmcCmd(arg32, opcode, false);
            formatSmuDialog(rep, st);
            st.appliedActions.push_back("test_smc(" + formatHexU8(opcode) + ")");
            return st;
        }
        if (comboIdx >= 0x2d && comboIdx <= 0x46) {
            const std::uint8_t opcode = kSub1Mp1Hi[static_cast<std::size_t>(comboIdx - 0x2d)];
            const R8AmdSmuReply rep = smu.mp1SmuCmd(opcode, arg32);
            formatSmuDialog(rep, st);
            st.appliedActions.push_back("mp1_c2pmsg(" + formatHexU8(opcode) + ")");
            return st;
        }
        if (comboIdx >= 0x47 && comboIdx <= 0x4f) {
            const std::uint8_t opcode = kMp1GptOpcodeLut[static_cast<std::size_t>(comboIdx - 0x40)];
            const R8AmdSmuReply rep = smu.mp1SmuCmd(opcode, arg32);
            formatSmuDialog(rep, st);
            st.appliedActions.push_back("mp1_c2pmsg(" + formatHexU8(opcode) + ")");
            return st;
        }

        if (mode == R84S03Mode::SafeHardwareWrite) {
            st.error = -EINVAL;
            return st;
        }
        // FaithfulElfReplay: R8 deterministic default r15d = 0x0f on out-of-range
        const std::uint8_t fallbackOpcode = 0x0fu;
        st.legacyQuirkWitnessed = true;
        st.legacyQuirkId = "smn_mailbox_r15d_fallback_0xf";
        const R8AmdSmuReply rep = smu.mp1SmuCmd(fallbackOpcode, arg32);
        formatSmuDialog(rep, st);
        st.appliedActions.push_back("mp1_c2pmsg(" + formatHexU8(fallbackOpcode) + ")");
        return st;
    }
    if (tabSubpanel == 2) {
        // Subpanel 2: Generic TEST_SMC_MSG (on_smnmailbox_cmd_apply_3_clicked)
        std::uint32_t cmd = 0;
        if (!parseStrictUint32(customCmdHex, 16, cmd)) {
            st.error = -EINVAL;
            return st;
        }
        const R8AmdSmuReply rep = smu.testSmcCmd(static_cast<std::uint32_t>(arg & UINT64_C(0xffffffff)), cmd, flag);
        formatSmuDialog(rep, st);
        st.appliedActions.push_back("test_smc_generic(" + formatHexU32(cmd) + ")");
        return st;
    }
    if (tabSubpanel == 3) {
        // Subpanel 3: Per-Core CSWTCH.945 (on_smnmailbox_cmd_apply_4_clicked)
        if (comboIdx < 0 || static_cast<std::size_t>(comboIdx) >= kPerCoreMailboxLut.size()) {
            st.error = -EINVAL;
            return st;
        }
        if (ccd < 0 || ccd > 15 || ccx < 0 || ccx > 15 || core < 0 || core > 15) {
            st.error = -EINVAL;
            return st;
        }
        const std::uint8_t opcode = kPerCoreMailboxLut[static_cast<std::size_t>(comboIdx)];
        const std::uint32_t payload =
            (static_cast<std::uint32_t>(ccd) << 28) |
            (static_cast<std::uint32_t>(ccx) << 24) |
            (static_cast<std::uint32_t>(core) << 20) |
            static_cast<std::uint32_t>(arg & UINT64_C(0xfffff));
        const R8AmdSmuReply rep = (comboIdx <= 7)
            ? smu.testSmcCmd(payload, opcode, flag)
            : smu.mp1SmuCmd(opcode, payload);
        formatSmuDialog(rep, st);
        st.appliedActions.push_back((comboIdx <= 7 ? "percore_test_smc(" : "percore_mp1(") +
                                    formatHexU8(opcode) + ")");
        return st;
    }
    st.error = -EINVAL;
    return st;
}

CpuFunctionsStatus triggerAmdHotkey(AmdHotkeyId key, int freqMhz,
                                    R8AmdSmuTransport &smu, R84S03Mode mode) {
    CpuFunctionsStatus st;
    const char *keyName = (key == AmdHotkeyId::AltA) ? "ALT+A"
                        : (key == AmdHotkeyId::AltB) ? "ALT+B" : "ALT+C";
    if (mode == R84S03Mode::FaithfulElfReplay) {
        // R8 on_amdhk_start_clicked (0x76eb80) starts 50ms QTimer connected to
        // 5-byte no-op on_amdhk_hotkeyslot (0x76ec00): zero HW writes on Linux!
        st.legacyQuirkWitnessed = true;
        st.legacyQuirkId = "cpufunctions_amdhk_linux_noop_timer";
        st.appliedActions.push_back(std::string("linux_noop_timer_50ms(") + keyName + ")");
        return st;
    }
    if (freqMhz <= 0 || freqMhz > 10000) {
        st.error = -EINVAL;
        return st;
    }
    st.error = smu.setAllCoreFreqMhz(freqMhz);
    if (st.error == 0) {
        st.appliedActions.push_back(std::string("hotkey_") + keyName + "_Wr_AMD_freq(" +
                                    std::to_string(freqMhz) + ")");
    }
    return st;
}

std::vector<PerfBiasMsrWrite> perfBiasMsrSequence(const R8AmdPlatformContext &ctx,
                                                  PerfBiasPreset preset,
                                                  bool &needsX3dFlush,
                                                  R84S03Mode mode) {
    needsX3dFlush = false;
    const bool isShimadaOrStrix = ctx.isShimada || ctx.isStrixHalo;
    const bool isZen5 = isShimadaOrStrix || ctx.isGranite;
    std::vector<PerfBiasMsrWrite> seq;

    switch (preset) {
    case PerfBiasPreset::Aida:
        // NEW IN R8 (0x7768fc..0x776956)
        seq = {
            {0xc00110e9u, UINT64_C(0x0000006085010000)},
            {0xc00110eau, UINT64_C(0x000030640000002e)}
        };
        break;
    case PerfBiasPreset::Defaults:
        if (isShimadaOrStrix) {
            // Updated Shimada/Strix Halo Defaults (0x776bcf..0x77701c)
            seq = {
                {0xc0011020u, UINT64_C(0x4004400000000000)},
                {0xc0011021u, UINT64_C(0x0020000000000040)},
                {0xc0011022u, UINT64_C(0x0370000000000000)},
                {0xc0011023u, UINT64_C(0x810202c000000000)},
                {0xc0011024u, UINT64_C(0x0000000000000000)},
                {0xc0011029u, UINT64_C(0x8080050300e08003)},
                {0xc001102au, UINT64_C(0x0000000000008080)},
                {0xc001102bu, UINT64_C(0x000000000050cc15)},
                {0xc001102cu, UINT64_C(0x0100058c00000000)},
                {0xc001102du, UINT64_C(0x0000102c10000020)},
                {0xc001102eu, UINT64_C(0x0000040000420000)},
                {0xc0011030u, UINT64_C(0x0000000000000000)},
                {0xc0011033u, UINT64_C(0x0000000000000000)},
                {0xc00110e9u, UINT64_C(0x0000023304ce0002)},
                {0xc00110eau, UINT64_C(0x0000107400650053)}
            };
        } else if (ctx.isGranite) {
            // Exact Granite Ridge Wr_perf_bias_chunk(local_3d8) (0x37d4c0..0x37d620) + 0x10e9/0x10ea
            seq = {
                {0xc0011020u, UINT64_C(0x4004400000000000)},
                {0xc0011021u, UINT64_C(0x2020000000000040)},
                {0xc001102du, UINT64_C(0x0100102c00000020)},
                {0xc0011022u, UINT64_C(0x0370000000000000)},
                {0xc001102bu, UINT64_C(0x000000000050cc15)},
                {0xc0011023u, UINT64_C(0x010202c000000000)},
                {0xc001102au, UINT64_C(0x0000000010008080)},
                {0xc0011024u, UINT64_C(0x0000000000000000)},
                {0xc0011025u, UINT64_C(0x0000000000000000)},
                {0xc0011026u, UINT64_C(0x0000000000000000)},
                {0xc0011027u, UINT64_C(0x0000000000000000)},
                {0xc0011028u, UINT64_C(0x001301383fc00060)},
                {0xc0011029u, UINT64_C(0x8080050200e08003)},
                {0xc00110e9u, UINT64_C(0x0000023304ce0002)},
                {0xc00110eau, UINT64_C(0x0000107400650053)}
            };
        } else {
            // Pre-Zen5 baseline defaults (0x7757af..0x7759e9) + 0x10e9/0x10ea (0x775760:748-807)
            seq = {
                {0xc0011020u, UINT64_C(0x4004400000000000)},
                {0xc0011021u, UINT64_C(0x2020000000000040)},
                {0xc001102du, UINT64_C(0x0100102c00000020)},
                {0xc0011022u, UINT64_C(0x0370000000000000)},
                {0xc0011023u, UINT64_C(0x010202c000000000)},
                {0xc0011028u, UINT64_C(0x001301383fc00060)},
                {0xc0011029u, UINT64_C(0x8080050200e08003)},
                {0xc00110e9u, UINT64_C(0x0000023304ce0002)},
                {0xc00110eau, UINT64_C(0x0000107400650053)}
            };
        }
        break;
    case PerfBiasPreset::CinebenchGentle:
        if (ctx.isTr5 && !isZen5) {
            // tr5_cbbias (0x39b696)
            seq = {{0xc0011021u, UINT64_C(0x8e0f277420000002)}};
        } else {
            // 0x777247..0x777291
            seq = {
                {0xc0011024u, UINT64_C(0x0000000000000402)},
                {0xc0011029u, UINT64_C(0x80820b02b0e08003)}
            };
        }
        break;
    case PerfBiasPreset::CinebenchAggressive:
        if (ctx.isTr5 && !isZen5) {
            seq = {{0xc0011021u, UINT64_C(0x8e0f277420000002)}};
        } else {
            // 0x7774b1..0x7774fb
            seq = {
                {0xc0011024u, UINT64_C(0x0000000000000402)},
                {0xc0011029u, UINT64_C(0x80820b02b0e08003)}
            };
        }
        break;
    case PerfBiasPreset::GeekBench3:
        if (ctx.isTr5 && !isZen5) {
            // tr5_gb3bias (0x39bc3b..0x39bec3)
            seq = {
                {0xc0011020u, UINT64_C(0x000c400200001800)},
                {0xc0011021u, UINT64_C(0x0004000800040040)},
                {0xc0011022u, UINT64_C(0x8680000401500000)},
                {0xc0011023u, UINT64_C(0x8102000000004000)},
                {0xc0011024u, UINT64_C(0x0000000000000000)},
                {0xc0011028u, UINT64_C(0x00000200201020c0)},
                {0xc0011029u, UINT64_C(0x0200700004208002)},
                {0xc001102au, UINT64_C(0x0010000000018082)},
                {0xc001102bu, UINT64_C(0x000000002040cc15)},
                {0xc001102cu, UINT64_C(0x0000000000000000)},
                {0xc001102du, UINT64_C(0x0000001800000000)}
            };
        } else if (ctx.isGranite && !isShimadaOrStrix) {
            // Dedicated Granite Ridge 3-MSR GeekBench3 branch (0x775760:1347-1409)
            seq = {
                {0xc0011020u, UINT64_C(0x4004400010c00800)},
                {0xc0011021u, UINT64_C(0x202b0c0000000040)},
                {0xc0011022u, UINT64_C(0x0370000010080000)}
            };
        } else {
            // 0x777721..0x777988
            seq = {
                {0xc0011020u, UINT64_C(0x4004400000440000)},
                {0xc0011021u, UINT64_C(0x02a047f002400048)},
                {0xc0011022u, UINT64_C(0x0370000000280400)},
                {0xc0011023u, UINT64_C(0x810202c000000000)},
                {0xc0011024u, UINT64_C(0x0000000000000000)},
                {0xc0011029u, UINT64_C(0x8080050300e08003)},
                {0xc001102au, UINT64_C(0x0000000000008080)},
                {0xc001102bu, UINT64_C(0x000000000050cc15)},
                {0xc001102cu, UINT64_C(0x0100058c00000000)},
                {0xc001102du, UINT64_C(0x0000102c10000020)},
                {0xc001102eu, UINT64_C(0x0000540000420000)},
                {0xc0011030u, UINT64_C(0x000000000000000b)},
                {0xc0011033u, UINT64_C(0x0000000000e00000)}
            };
        }
        break;
    case PerfBiasPreset::FinalFantasy14:
        // x3d_dawntrail_bias (0x39b916..0x39b9c0) wrapped by flush_cache_x3d
        needsX3dFlush = true;
        seq = {
            {0xc0011020u, UINT64_C(0x401c400001801800)},
            {0xc0011021u, UINT64_C(0x0825250000000040)},
            {0xc0011022u, UINT64_C(0x0370000020200000)}
        };
        break;
    case PerfBiasPreset::Wukong:
        // wukong_bias (0x39c6c6..0x39c9b6) wrapped by flush_cache_x3d
        needsX3dFlush = true;
        seq = {
            {0xc0011020u, UINT64_C(0x4004400000200000)},
            {0xc0011021u, UINT64_C(0x0020000000000040)},
            {0xc0011022u, UINT64_C(0x0370000000000000)},
            {0xc0011023u, UINT64_C(0x010202c000000000)},
            {0xc0011024u, UINT64_C(0x0000000000000000)},
            {0xc0011028u, UINT64_C(0x001301383fc00060)},
            {0xc0011029u, UINT64_C(0x8080050300e08003)},
            {0xc001102au, UINT64_C(0x0000000010008080)},
            {0xc001102bu, UINT64_C(0x000000000050cc15)},
            {0xc001102cu, UINT64_C(0x0100058c00000000)},
            {0xc001102du, UINT64_C(0x0100102c10000020)},
            {0xc001102eu, UINT64_C(0x0000040000420000)},
            {0xc0011030u, UINT64_C(0x0000000000000000)},
            {0xc0011033u, UINT64_C(0x0000000000000000)}
        };
        break;
    case PerfBiasPreset::Cyberpunk:
        // cyberpunk_bias (0x39c146..0x39c436) wrapped by flush_cache_x3d
        needsX3dFlush = true;
        seq = {
            {0xc0011020u, UINT64_C(0x4006401000201000)},
            {0xc0011021u, UINT64_C(0x0020000000000040)},
            {0xc0011022u, UINT64_C(0x0370000000000000)},
            {0xc0011023u, UINT64_C(0x010202c000000000)},
            {0xc0011024u, UINT64_C(0x0000000000000000)},
            {0xc0011028u, UINT64_C(0x001301383fc00060)},
            {0xc0011029u, UINT64_C(0x8080050300e08003)},
            {0xc001102au, UINT64_C(0x0000000010008080)},
            {0xc001102bu, UINT64_C(0x000000000050cc15)},
            {0xc001102cu, UINT64_C(0x0100058c00000000)},
            {0xc001102du, UINT64_C(0x0100102c10000020)},
            {0xc001102eu, UINT64_C(0x0000040000420000)},
            {0xc0011030u, UINT64_C(0x0000000000000000)},
            {0xc0011033u, UINT64_C(0x0000000000000000)}
        };
        break;
    case PerfBiasPreset::GpuPi:
        // 0x777d46..0x778164 (Safe sanitizes ELF rbx-reuse quirk; Replay witnesses exact ELF)
        needsX3dFlush = true;
        if (mode == R84S03Mode::FaithfulElfReplay) {
            seq = {
                {0xc0011020u, UINT64_C(0x4008400000060000)},
                {0xc0011021u, UINT64_C(0x0020004806000040)},
                {0xc0011022u, UINT64_C(0x0370000000000000)},
                {0xc0011023u, UINT64_C(0x810202c000000000)},
                {0xc0011024u, UINT64_C(0x810202c000000000)}, // ELF rbx-reuse quirk
                {0xc0011029u, UINT64_C(0x8080050300e08003)},
                {0xc001102au, UINT64_C(0x0000000000008080)},
                {0xc001102bu, UINT64_C(0x000000000050cc15)},
                {0xc001102cu, UINT64_C(0x0100058c00000000)},
                {0xc001102du, UINT64_C(0x0000102c10000020)},
                {0xc001102eu, UINT64_C(0x0000102c10000020)}, // ELF rbx-reuse quirk
                {0xc0011030u, UINT64_C(0x0000102c10000020)}, // ELF rbx-reuse quirk
                {0xc0011033u, UINT64_C(0x0000102c10000020)}  // ELF rbx-reuse quirk
            };
        } else {
            seq = {
                {0xc0011020u, UINT64_C(0x4008400000060000)},
                {0xc0011021u, UINT64_C(0x0020004806000040)},
                {0xc0011022u, UINT64_C(0x0370000000000000)},
                {0xc0011023u, UINT64_C(0x810202c000000000)},
                {0xc0011024u, UINT64_C(0x0000000000000000)},
                {0xc0011029u, UINT64_C(0x8080050300e08003)},
                {0xc001102au, UINT64_C(0x0000000000008080)},
                {0xc001102bu, UINT64_C(0x000000000050cc15)},
                {0xc001102cu, UINT64_C(0x0100058c00000000)},
                {0xc001102du, UINT64_C(0x0000102c10000020)},
                {0xc001102eu, UINT64_C(0x0000000000420000)},
                {0xc0011030u, UINT64_C(0x0000000000000000)},
                {0xc0011033u, UINT64_C(0x0000000000000000)}
            };
        }
        break;
    case PerfBiasPreset::YCruncher25B4Dimm:
        // Active overwritten vector at 0x77a444 (D06-R10-03)
        needsX3dFlush = true;
        seq = {
            {0xc0011020u, UINT64_C(0x4404400000620000)},
            {0xc0011021u, UINT64_C(0x0020000000000040)},
            {0xc0011022u, UINT64_C(0x0370000000000000)},
            {0xc0011023u, UINT64_C(0x810202c000000000)},
            {0xc0011024u, UINT64_C(0x0000000000000000)},
            {0xc0011029u, UINT64_C(0x8080050300e09003)},
            {0xc001102au, UINT64_C(0x0000000000008080)},
            {0xc001102bu, UINT64_C(0x000000000050cc15)},
            {0xc001102cu, UINT64_C(0x0000058c00000000)},
            {0xc001102du, UINT64_C(0x0000102c12280020)},
            {0xc001102eu, UINT64_C(0x0000000000420000)},
            {0xc0011030u, UINT64_C(0x0000000000000000)},
            {0xc0011033u, UINT64_C(0x0000000000000000)}
        };
        break;
    case PerfBiasPreset::YCruncher25B8Dimm:
        // 0x7794be..0x7798e4
        needsX3dFlush = true;
        seq = {
            {0xc0011020u, UINT64_C(0x4004400000000000)},
            {0xc0011021u, UINT64_C(0x0020000000000040)},
            {0xc0011022u, UINT64_C(0x0370000000000000)},
            {0xc0011023u, UINT64_C(0x810202c000000000)},
            {0xc0011024u, UINT64_C(0x0000000000000000)},
            {0xc0011029u, UINT64_C(0x8080050300e08003)},
            {0xc001102au, UINT64_C(0x0000020000008080)},
            {0xc001102bu, UINT64_C(0x000000000050cc15)},
            {0xc001102cu, UINT64_C(0x0000058c00000000)},
            {0xc001102du, UINT64_C(0x0000102c10000020)},
            {0xc001102eu, UINT64_C(0x0000000000420000)},
            {0xc0011030u, UINT64_C(0x0000000000000000)},
            {0xc0011033u, UINT64_C(0x0000000000000000)}
        };
        break;
    case PerfBiasPreset::SevenZip4Dimm:
        // 0x778201..0x77863c
        needsX3dFlush = true;
        seq = {
            {0xc0011020u, UINT64_C(0x5004400008000000)},
            {0xc0011021u, UINT64_C(0x0020000000000040)},
            {0xc0011022u, UINT64_C(0x0370000000000000)},
            {0xc0011023u, UINT64_C(0x810202c000000000)},
            {0xc0011024u, UINT64_C(0x0000000000000000)},
            {0xc0011029u, UINT64_C(0x8080050300e08003)},
            {0xc001102au, UINT64_C(0x0000000000008080)},
            {0xc001102bu, UINT64_C(0x000000000050cc15)},
            {0xc001102cu, UINT64_C(0x0000058c00000000)},
            {0xc001102du, UINT64_C(0x0000102c14010030)},
            {0xc001102eu, UINT64_C(0x00000400004a0000)},
            {0xc0011030u, UINT64_C(0x0000000000000000)},
            {0xc0011033u, UINT64_C(0x0000000000000000)}
        };
        break;
    case PerfBiasPreset::SevenZip8Dimm:
        // NEW IN R8 (0x779966..0x779d7c)
        needsX3dFlush = true;
        seq = {
            {0xc0011020u, UINT64_C(0x4001400000000000)},
            {0xc0011021u, UINT64_C(0x0020000000000040)},
            {0xc0011022u, UINT64_C(0x0370000000000000)},
            {0xc0011023u, UINT64_C(0x810202c000000000)},
            {0xc0011024u, UINT64_C(0x0000000000000000)},
            {0xc0011029u, UINT64_C(0x8080010300e08003)},
            {0xc001102au, UINT64_C(0x0000000000c08080)},
            {0xc001102bu, UINT64_C(0x000000000050cc15)},
            {0xc001102cu, UINT64_C(0x0000058c00000000)},
            {0xc001102du, UINT64_C(0x0000102c10100030)},
            {0xc001102eu, UINT64_C(0x0000000000420000)},
            {0xc0011030u, UINT64_C(0x0000000000000000)},
            {0xc0011033u, UINT64_C(0x0000000000000000)}
        };
        break;
    case PerfBiasPreset::ThreeDMarkCpu:
        // 0x7786be..0x778aec
        needsX3dFlush = true;
        seq = {
            {0xc0011020u, UINT64_C(0x4008410003041000)},
            {0xc0011021u, UINT64_C(0x00200c0000000040)},
            {0xc0011022u, UINT64_C(0x0370000000000000)},
            {0xc0011023u, UINT64_C(0x810202c000000000)},
            {0xc0011024u, UINT64_C(0x0000000000000000)},
            {0xc0011029u, UINT64_C(0x8080050300e08003)},
            {0xc001102au, UINT64_C(0x0000000000008080)},
            {0xc001102bu, UINT64_C(0x000000000050cc15)},
            {0xc001102cu, UINT64_C(0x0100058c00000000)},
            {0xc001102du, UINT64_C(0x0000102c10000020)},
            {0xc001102eu, UINT64_C(0x0000040000420000)},
            {0xc0011030u, UINT64_C(0x0000000000000000)},
            {0xc0011033u, UINT64_C(0x0000000000000000)}
        };
        break;
    case PerfBiasPreset::YCruncher1B8Dimm:
        // 0x778b6e..0x778f9c
        needsX3dFlush = true;
        seq = {
            {0xc0011020u, UINT64_C(0x400c400000000000)},
            {0xc0011021u, UINT64_C(0x0020000000008040)},
            {0xc0011022u, UINT64_C(0x0370000000000000)},
            {0xc0011023u, UINT64_C(0x810202c000000000)},
            {0xc0011024u, UINT64_C(0x0000000000000000)},
            {0xc0011029u, UINT64_C(0x8080050300e08003)},
            {0xc001102au, UINT64_C(0x0000000000008080)},
            {0xc001102bu, UINT64_C(0x000000000050cc15)},
            {0xc001102cu, UINT64_C(0x0000058c00000000)},
            {0xc001102du, UINT64_C(0x0000102c10200020)},
            {0xc001102eu, UINT64_C(0x0000000000420000)},
            {0xc0011030u, UINT64_C(0x0000000000000000)},
            {0xc0011033u, UINT64_C(0x0000000000000000)}
        };
        break;
    case PerfBiasPreset::YCruncher1B4Dimm:
        // 0x77901e..0x77943c
        needsX3dFlush = true;
        seq = {
            {0xc0011020u, UINT64_C(0x5004401002641400)},
            {0xc0011021u, UINT64_C(0x002a000000000042)},
            {0xc0011022u, UINT64_C(0x0370000000000010)},
            {0xc0011023u, UINT64_C(0x810202c000000000)},
            {0xc0011024u, UINT64_C(0x0000000000000000)},
            {0xc0011029u, UINT64_C(0x8080050300e08003)},
            {0xc001102au, UINT64_C(0x0000000000008080)},
            {0xc001102bu, UINT64_C(0x000000000050cc15)},
            {0xc001102cu, UINT64_C(0x0000058c00000000)},
            {0xc001102du, UINT64_C(0x0000102c10000020)},
            {0xc001102eu, UINT64_C(0x0000000000420000)},
            {0xc0011030u, UINT64_C(0x0000000000000000)},
            {0xc0011033u, UINT64_C(0x0000000000000000)}
        };
        break;
    }
    return seq;
}

static bool isInlineBenchWithShimada102dGuard(PerfBiasPreset preset) {
    // Raw ELF cpufunctions::on_pushButton_clicked (0x778108..0x77aa90):
    // These 8 inline benchmark loops write MSR 0xC001102d ONLY when GLOBAL_IS_SHIMADA != 0
    // (skipping 0xC001102d when !isShimada). Standalone helpers wukong_bias & cyberpunk_bias
    // write 0xC001102d unconditionally.
    switch (preset) {
    case PerfBiasPreset::GpuPi:
    case PerfBiasPreset::YCruncher25B4Dimm:
    case PerfBiasPreset::YCruncher25B8Dimm:
    case PerfBiasPreset::SevenZip4Dimm:
    case PerfBiasPreset::SevenZip8Dimm:
    case PerfBiasPreset::ThreeDMarkCpu:
    case PerfBiasPreset::YCruncher1B8Dimm:
    case PerfBiasPreset::YCruncher1B4Dimm:
        return true;
    default:
        return false;
    }
}

CpuFunctionsStatus applyPerfBiasPreset(const R8AmdPlatformContext &ctx, PerfBiasPreset preset,
                                       R8LowLevelBus &bus, R8AmdSmuTransport &smu, R84S03Mode mode) {
    CpuFunctionsStatus st;
    const int amdRc = r8RequireAmdCpu(bus);
    if (amdRc != 0) {
        st.error = amdRc;
        return st;
    }
    if (ctx.logicalCpus == 0u || ctx.logicalCpus > 512u) {
        st.error = -EINVAL;
        return st;
    }
    bool needsFlush = false;
    const std::vector<PerfBiasMsrWrite> seq = perfBiasMsrSequence(ctx, preset, needsFlush, mode);
    if (seq.empty()) {
        st.error = -EINVAL;
        return st;
    }
    if (preset == PerfBiasPreset::GpuPi && mode == R84S03Mode::FaithfulElfReplay) {
        st.legacyQuirkWitnessed = true;
        st.legacyQuirkId = "perfbias_gpupi_rbx_reuse";
    }

    if (needsFlush) {
        const int rc = smu.flushCacheX3d();
        if (rc != 0) {
            st.error = rc;
            return st;
        }
        st.appliedActions.push_back("flush_cache_x3d_pre");
    }

    const bool shimadaGuard102d = isInlineBenchWithShimada102dGuard(preset);
    std::size_t writtenPerCpu = 0;
    for (unsigned cpu = 0; cpu < ctx.logicalCpus; ++cpu) {
        writtenPerCpu = 0;
        for (std::size_t i = 0; i < seq.size(); ++i) {
            // Raw ELF: cmp rdi, 0xc001102d; jne write; cmp [GLOBAL_IS_SHIMADA], 0; je skip
            if (shimadaGuard102d && !ctx.isShimada && seq[i].msr == 0xc001102du) {
                continue;
            }
            const int rc = bus.msrWrite(cpu, seq[i].msr, seq[i].value);
            if (rc != 0) {
                st.error = rc;
                return st;
            }
            ++writtenPerCpu;
        }
    }
    st.appliedActions.push_back("msr_writes(" + std::to_string(writtenPerCpu) + "x" +
                                std::to_string(ctx.logicalCpus) + ")");

    if (needsFlush) {
        const int rc = smu.flushCacheX3d();
        if (rc != 0) {
            st.error = rc;
            return st;
        }
        st.appliedActions.push_back("flush_cache_x3d_post");
    }

    st.dialogTitle = "Status";
    st.dialogBody = "Settings Applied!";
    return st;
}

CpuFunctionsStatus applyQuadrantSkewRatios(const std::array<int, 4> &quadrantMhz,
                                           unsigned ccxCount, R8AmdSmuTransport &smu) {
    CpuFunctionsStatus st;
    if (ccxCount == 0u || ccxCount > 16u) {
        st.error = -EINVAL;
        return st;
    }
    // Exact R8 cpufunctions::on_pushButton_2_clicked (0x76cd53..0x76cd5d):
    // enableocmode() + Wr_ocvid(0x4e2 = 1250 mV; lowered from 1450 mV / 0x5aa in 44598dc8)
    int rc = smu.setOcMode(true);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    st.appliedActions.push_back("enableocmode");
    rc = smu.setOcVidMv(kCpuFunctionsSafeEntryOcVidMv);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    st.appliedActions.push_back("Wr_ocvid(1250)");

    // Exact ELF cpufunctions::on_pushButton_2_clicked (0x76cd20): floor division q = ccxCount / 4.
    // Q0=[0, q), Q1=[q, 2q), Q2=[2q, 3q), Q3=[3q, ccxCount).
    const unsigned q = ccxCount / 4u;
    for (unsigned ccx = 0; ccx < ccxCount; ++ccx) {
        std::size_t quadIdx = 3u;
        if (q > 0u) {
            if (ccx < q) quadIdx = 0u;
            else if (ccx < 2u * q) quadIdx = 1u;
            else if (ccx < 3u * q) quadIdx = 2u;
            else quadIdx = 3u;
        }
        if (quadrantMhz[quadIdx] <= 0) continue;
        rc = smu.setPerCcxFreqMhz(static_cast<int>(ccx), quadrantMhz[quadIdx]);
        if (rc != 0) {
            st.error = rc;
            return st;
        }
        st.appliedActions.push_back("ccx" + std::to_string(ccx) + "=" + std::to_string(quadrantMhz[quadIdx]));
    }
    return st;
}

CpuFunctionsStatus applyCcxProfile(const std::array<int, 16> &ccxMhz,
                                   R8AmdSmuTransport &smu, R84S03Mode mode) {
    CpuFunctionsStatus st;
    if (mode == R84S03Mode::SafeHardwareWrite) {
        for (int ccx = 0; ccx < 16; ++ccx) {
            if (ccxMhz[static_cast<std::size_t>(ccx)] < 0) {
                st.error = -EINVAL;
                return st;
            }
        }
    }
    // Exact R8 cpufunctions::on_apply_1_clicked (0x76d555..0x76d55f):
    // enableocmode() + Wr_ocvid(0x4e2 = 1250 mV; lowered from 1450 mV / 0x5aa in 44598dc8)
    int rc = smu.setOcMode(true);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    st.appliedActions.push_back("enableocmode");
    rc = smu.setOcVidMv(kCpuFunctionsSafeEntryOcVidMv);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    st.appliedActions.push_back("Wr_ocvid(1250)");

    for (int ccx = 0; ccx < 16; ++ccx) {
        const int mhz = ccxMhz[static_cast<std::size_t>(ccx)];
        if (mhz < 0) {
            continue;
        }
        if (mhz > 0) {
            rc = smu.setPerCcxFreqMhz(ccx, mhz);
            if (rc != 0) {
                st.error = rc;
                return st;
            }
            st.appliedActions.push_back("ccx" + std::to_string(ccx) + "=" + std::to_string(mhz));
        }
        // Legacy quirk cpufunctions_ccx0_double_write (0x76d530):
        // calls per_ccx_freq(0, cx0) a SECOND time between CCX6 and CCX7!
        if (mode == R84S03Mode::FaithfulElfReplay && ccx == 6 && ccxMhz[0] > 0) {
            rc = smu.setPerCcxFreqMhz(0, ccxMhz[0]);
            if (rc != 0) {
                st.error = rc;
                return st;
            }
            st.appliedActions.push_back("ccx0_dup=" + std::to_string(ccxMhz[0]));
            st.legacyQuirkWitnessed = true;
            st.legacyQuirkId = "cpufunctions_ccx0_double_write";
        }
    }
    return st;
}

int parseCcxProfileLines(const std::vector<std::string> &lines, R84S03Mode mode,
                         std::array<int, 16> &outMhz) {
    outMhz.fill(0);
    if (mode == R84S03Mode::SafeHardwareWrite && lines.size() > 16u) {
        return -EINVAL;
    }
    const std::size_t limit = std::min<std::size_t>(lines.size(), 16u);
    for (std::size_t i = 0; i < limit; ++i) {
        int val = 0;
        if (mode == R84S03Mode::SafeHardwareWrite) {
            if (!parseStrictSignedInt(lines[i], val) || val < 0) return -EINVAL;
        } else {
            val = parseLenientQtInt(lines[i]);
        }
        outMhz[i] = val;
    }
    return 0;
}

std::vector<std::string> serializeCcxProfileLines(const std::array<int, 16> &ccxMhz) {
    std::vector<std::string> out;
    out.reserve(16u);
    for (std::size_t i = 0; i < 16u; ++i) {
        out.push_back(ccxMhz[i] > 0 ? std::to_string(ccxMhz[i]) : "0");
    }
    return out;
}

int readEcClkgenN(R8EcTransport &ec, int &nOut) {
    // Exact rd_ec_clkgen_n (0x3b01c0): 12-bit EC RAM Bank 2 (0xc3 & 0x0f) << 8 | 0xc4
    nOut = 0;
    std::uint8_t hi = 0;
    std::uint8_t lo = 0;
    int rc = ec.readEcRamByte(2u, 0xc3u, hi);
    if (rc != 0) return rc;
    rc = ec.readEcRamByte(2u, 0xc4u, lo);
    if (rc != 0) return rc;
    nOut = ((static_cast<int>(hi) & 0x0f) << 8) | static_cast<int>(lo);
    return 0;
}

int writeEcClkgenN(R8EcTransport &ec, int n, R84S03Mode mode) {
    // Exact wr_ec_clkgen_n (0x3b0250): RMW EC[2,0xc3] preserving upper nibble & 0xf0,
    // then write EC[2,0xc4] TWICE (0x3b02bc + 0x3b02d1).
    if (mode == R84S03Mode::SafeHardwareWrite && (n < 0 || n > 4095)) {
        return -ERANGE;
    }
    std::uint8_t hiOld = 0;
    int rc = ec.readEcRamByte(2u, 0xc3u, hiOld);
    if (rc != 0) return rc;
    const std::uint8_t hiNew = static_cast<std::uint8_t>(
        (hiOld & 0xf0u) | (static_cast<unsigned>(n >> 8) & 0x0fu));
    const std::uint8_t loNew = static_cast<std::uint8_t>(n & 0xff);
    rc = ec.writeEcRamByte(2u, 0xc3u, hiNew);
    if (rc != 0) return rc;
    rc = ec.writeEcRamByte(2u, 0xc4u, loNew);
    if (rc != 0) return rc;
    return ec.writeEcRamByte(2u, 0xc4u, loNew);
}

int readFchBclk(int backendMode, R8LowLevelBus &bus, R8SmbusI2cTransport *ecSmb,
                R84S03Mode mode, double &mhzOut, unsigned logicalCpus) {
    mhzOut = 0.0;
    const int amdRc = r8RequireAmdCpu(bus);
    if (amdRc != 0) return amdRc;
    if (backendMode == 0) {
        // Exact cpufunctions::refresh_bclk (0x7730b0:133): lock_tsc() before FCH MISC BCLK read
        const int lrc = lockAmdTscAllThreads(bus, logicalCpus);
        if (lrc != 0) return lrc;
        // Exact RW_MMIO_AMD::get_bclk (0x23a970):
        // FCH MISC 0x10 [12:4] -> 56-entry LUT (96..151 MHz, OOB -> 151.0)
        //              + [28:25] * 0.0625 MHz
        std::uint64_t raw = 0;
        const int rc = r8MmioRead(bus, UINT64_C(0xfed80e00), 0x10u, 4, raw);
        if (rc != 0) return rc;
        const std::uint32_t reg = static_cast<std::uint32_t>(raw & UINT64_C(0xffffffff));
        const std::uint32_t idx = (reg >> 4) & 0x1ffu;
        const std::uint32_t fracCode = (reg >> 25) & 0x0fu;
        const double baseMhz = (idx < kFchBclkIntLut.size())
            ? static_cast<double>(kFchBclkIntLut[idx])
            : 151.0;
        mhzOut = baseMhz + static_cast<double>(fracCode) * 0.0625;
        return 0;
    }
    if (backendMode == 1) {
        // Exact rd_cg_bclk_fd0 (0x3affc0, called by refresh_bclk @ 0x7732a0):
        // EC-SMBus 0xd2 page 0xfd=1, bytes 0xe7..0xe4 (28-bit frac) & 0xe0 (int div)
        // freq = 10000.0 / (b_e0 + frac32 / 2^28)
        if (!ecSmb) return -ENODEV;
        int rc = ecSmb->writeByte(0xd2u, 0xfdu, 0x01u);
        if (rc != 0) return rc;
        std::uint8_t b7 = 0, b6 = 0, b5 = 0, b4 = 0, b0 = 0;
        rc = ecSmb->readByte(0xd2u, 0xe7u, b7);
        if (rc == 0) rc = ecSmb->readByte(0xd2u, 0xe6u, b6);
        if (rc == 0) rc = ecSmb->readByte(0xd2u, 0xe5u, b5);
        if (rc == 0) rc = ecSmb->readByte(0xd2u, 0xe4u, b4);
        if (rc == 0) rc = ecSmb->readByte(0xd2u, 0xe0u, b0);
        if (rc != 0) return rc;
        const std::uint64_t frac32 =
            (static_cast<std::uint64_t>(b7) << 24) |
            (static_cast<std::uint64_t>(b6) << 16) |
            (static_cast<std::uint64_t>(b5) << 8) |
            static_cast<std::uint64_t>(b4);
        const double divTotal = static_cast<double>(b0) +
                                (static_cast<double>(frac32) * 3.7252902984619140625e-9);
        if (divTotal <= 0.0) {
            if (mode == R84S03Mode::SafeHardwareWrite) return -EINVAL;
            mhzOut = 0.0;
            return -EDOM;
        }
        mhzOut = 10000.0 / divTotal;
        return 0;
    }
    if (backendMode == 2) {
        // Exact cpufunctions::refresh_bclk (0x77310c..0x773190):
        // Rd_ECSMB_Block(0xd2, 0x10, 2); div = buf[0] & 0x1f;
        // num = ((buf[0] >> 6) << 8) | ((buf[1] & 0x3f) << 2)  [0x773162: and dh, 0xfc]
        if (!ecSmb) return -ENODEV;
        const std::uint8_t cmd = 0x10u;
        std::uint8_t buf[2] = {0, 0};
        const int rc = ecSmb->readBlock(0xd2u, &cmd, 1u, buf, 2u);
        if (rc != 0) return rc;
        const unsigned div = static_cast<unsigned>(buf[0] & 0x1fu);
        if (div == 0u) {
            if (mode == R84S03Mode::SafeHardwareWrite) return -EINVAL;
            mhzOut = 0.0;
            return -EDOM;
        }
        const unsigned num = (static_cast<unsigned>(buf[0] >> 6) << 8) |
                             ((static_cast<unsigned>(buf[1]) & 0x3fu) << 2);
        mhzOut = static_cast<double>(num) / static_cast<double>(div);
        return 0;
    }
    return -EINVAL;
}

CpuFunctionsStatus applyFchBclk(int backendMode, double targetMhz, double currentMhz,
                                R8LowLevelBus &bus, R8EcTransport *ec, R8SmbusI2cTransport *ecSmb,
                                R84S03Mode mode, unsigned logicalCpus) {
    CpuFunctionsStatus st;
    const int amdRc = r8RequireAmdCpu(bus);
    if (amdRc != 0) {
        st.error = amdRc;
        return st;
    }
    if (mode == R84S03Mode::SafeHardwareWrite) {
        if (!std::isfinite(targetMhz) || !std::isfinite(currentMhz) ||
            targetMhz < 50.0 || targetMhz > 200.0) {
            st.error = -EINVAL;
            return st;
        }
    }
    if (backendMode != 0 && backendMode != 1 && backendMode != 2) {
        st.error = -EINVAL;
        return st;
    }
    if (backendMode == 0) {
        // Exact cpufunctions::on_pushButton_3_clicked (0x773670:43): lock_tsc() before BCLK write
        int rc = lockAmdTscAllThreads(bus, logicalCpus);
        if (rc != 0) {
            st.error = rc;
            return st;
        }
        // Exact RW_MMIO_AMD::set_bclk (0x23a930):
        //   disable_SSC() -> Wr_FCH_MISC(0x08, 0, 0, 0)
        //   CG1_FBDIV_LoadEn() -> Wr_FCH_MISC(0x40, 1, 25, 25)
        //   CG1PLL_fcw0_int_Override(targetMhz):
        //     Wr_FCH_MISC(0x10, lutIdx, 4, 12)
        //     Wr_FCH_MISC(0x10, fracCode, 25, 28)
        rc = writeFchMiscField(bus, 0x08u, 0u, 0u, 0u);
        if (rc == 0) rc = writeFchMiscField(bus, 0x40u, 1u, 25u, 25u);
        const int intPart = static_cast<int>(targetMhz);
        const std::uint32_t lutIdx = findFchBclkLutIndex(intPart);
        if (rc == 0) rc = writeFchMiscField(bus, 0x10u, lutIdx, 4u, 12u);
        const double frac = targetMhz - static_cast<double>(intPart);
        const std::uint32_t fracCode = (frac > 0.0)
            ? (static_cast<std::uint32_t>(static_cast<int>(frac * 16.0)) & 0x0fu)
            : 0u;
        if (rc == 0) rc = writeFchMiscField(bus, 0x10u, fracCode, 25u, 28u);
        st.error = rc;
        if (st.error == 0) st.appliedActions.push_back("fch_cgpll_set_bclk");
        return st;
    }
    if (backendMode == 1) {
        // Exact wr_cg_bclk_fd0 (0x3b0ce0):
        //   Wr_ECSMB_Byte(0xd2, 0xfd, 1)
        //   div = 10000.0 / targetMhz; packet[8] = {intPart, 0, 0, 0, frac[0..3]}
        //   Wr_EC_I2C_Cmd(0xd2, 0xe0, packet, 8)
        if (!ecSmb) {
            st.error = -ENODEV;
            return st;
        }
        if (!std::isfinite(targetMhz) || targetMhz <= 0.0) {
            st.error = -EINVAL;
            return st;
        }
        const double divTotal = 10000.0 / targetMhz;
        if (mode == R84S03Mode::SafeHardwareWrite &&
            (!std::isfinite(divTotal) || divTotal <= 0.0 || divTotal >= 256.0)) {
            st.error = -ERANGE;
            return st;
        }
        int rc = lockAmdTscAllThreads(bus, logicalCpus);
        if (rc != 0) {
            st.error = rc;
            return st;
        }
        const int intPart = static_cast<int>(divTotal);
        const double fracScaled = (divTotal - static_cast<double>(intPart)) * 268435456.0;
        const std::uint64_t frac32 = (fracScaled > 0.0)
            ? static_cast<std::uint64_t>(fracScaled)
            : UINT64_C(0);
        const std::array<std::uint8_t, 8> pkt{{
            static_cast<std::uint8_t>(intPart & 0xff),
            0x00u,
            0x00u,
            0x00u,
            static_cast<std::uint8_t>(frac32 & 0xffu),
            static_cast<std::uint8_t>((frac32 >> 8) & 0xffu),
            static_cast<std::uint8_t>((frac32 >> 16) & 0xffu),
            static_cast<std::uint8_t>((frac32 >> 24) & 0xffu)
        }};
        rc = ecSmb->writeByte(0xd2u, 0xfdu, 0x01u);
        if (rc == 0) {
            const std::uint8_t regE0 = 0xe0u;
            rc = ecSmb->writeBlock(0xd2u, &regE0, 1u, pkt.data(), pkt.size());
            if (rc == -ENOTSUP && ec != nullptr) {
                rc = ec->writeEcI2c(0xd2u, regE0, pkt.data(), pkt.size());
            }
        }
        st.error = rc;
        if (st.error == 0) st.appliedActions.push_back("fd0_clkgen_set_bclk");
        return st;
    }
    if (backendMode == 2) {
        // Exact cpufunctions::on_pushButton_3_clicked (0x773779..0x7737be):
        //   lock_tsc()
        //   delta_steps = int((target - cur) / 0.2)
        //   curN = rd_ec_clkgen_n()   [EC Bank 2 0xc3(&0x0f)/0xc4 12-bit]
        //   wr_ec_clkgen_n(curN + delta_steps)  [RMW 0xc3 & 0xf0, write 0xc4 TWICE]
        //   EC::Wr_ECRAM(reg=0xc0, bank=2, val=1)
        if (!ec) {
            st.error = -ENODEV;
            return st;
        }
        const int lrc = lockAmdTscAllThreads(bus, logicalCpus);
        if (lrc != 0) {
            st.error = lrc;
            return st;
        }
        double liveCur = currentMhz;
        if (liveCur <= 0.0) {
            const int rrc = readFchBclk(2, bus, ecSmb, mode, liveCur, logicalCpus);
            if (rrc != 0) {
                st.error = rrc;
                return st;
            }
        }
        const int deltaSteps = static_cast<int>((targetMhz - liveCur) / 0.2);
        int curN = 0;
        const int rrc = readEcClkgenN(*ec, curN);
        if (rrc != 0) {
            st.error = rrc;
            return st;
        }
        const int nextN = curN + deltaSteps;
        const int wrc = writeEcClkgenN(*ec, nextN, mode);
        if (wrc != 0) {
            st.error = wrc;
            return st;
        }
        const int erc = ec->writeEcRamByte(2u, 0xc0u, 1u);
        if (erc != 0) {
            st.error = erc;
            return st;
        }
        st.appliedActions.push_back("ec_clkgen_delta(" + std::to_string(deltaSteps) + ")");
        st.appliedActions.push_back("ecram_strobe(bank=2,off=0xc0,val=1)");
        return st;
    }
    st.error = -EINVAL;
    return st;
}

CpuFunctionsStatus applyAmdPState(const R8AmdPlatformContext &ctx,
                                  const AmdPStateConfig &cfg, R8LowLevelBus &bus) {
    CpuFunctionsStatus st;
    const int amdRc = r8RequireAmdCpu(bus);
    if (amdRc != 0) {
        st.error = amdRc;
        return st;
    }
    const bool isZen5PState = ctx.isGranite || ctx.isShimada || ctx.isGpt || ctx.isStrixHalo;
    if (cfg.pstateIndex > 7u || cfg.did > 0x3fu ||
        cfg.iddValue < -1 || cfg.iddValue > 255 ||
        ctx.logicalCpus == 0u || ctx.logicalCpus > 512u) {
        st.error = -EINVAL;
        return st;
    }
    if (!isZen5PState) {
        if (cfg.targetFreqMhz == 0u && cfg.did == 0u) {
            st.error = -EINVAL;
            return st;
        }
        if (cfg.targetFreqMhz == 0u && cfg.fid > 0xffu) {
            st.error = -EINVAL;
            return st;
        }
        if (cfg.targetFreqMhz > 0u && (cfg.targetFreqMhz / 25u) > 0xffu) {
            st.error = -ERANGE;
            return st;
        }
        if (cfg.targetVidMv == 0u && cfg.vid > 0xffu) {
            st.error = -EINVAL;
            return st;
        }
    } else {
        if (cfg.targetFreqMhz == 0u && cfg.fid > 0xfffu) {
            st.error = -EINVAL;
            return st;
        }
        if (cfg.targetFreqMhz > 0u && (cfg.targetFreqMhz / 5u) > 0xfffu) {
            st.error = -ERANGE;
            return st;
        }
        if (cfg.targetVidMv == 0u && cfg.vid > 0x1ffu) {
            st.error = -EINVAL;
            return st;
        }
    }

    std::uint32_t encodedVid = static_cast<std::uint32_t>(cfg.vid);
    if (cfg.targetVidMv > 0u) {
        const int vrc = encodeAmdOcVidCode(ctx, static_cast<int>(cfg.targetVidMv),
                                           R84S03Mode::SafeHardwareWrite, encodedVid);
        if (vrc != 0) {
            st.error = vrc;
            return st;
        }
        if (!isZen5PState && encodedVid > 0xffu) {
            st.error = -ERANGE;
            return st;
        }
        if (encodedVid > 0x1ffu) {
            st.error = -ERANGE;
            return st;
        }
    }

    // Pass 1 (D06-R10-04): lock_tsc() (MSR_HWCR bit 21) AND CPB (bit 25 CpbDis)
    // strictly BEFORE modifying MSR 0xC0010064..6B on any CPU!
    for (unsigned cpu = 0; cpu < ctx.logicalCpus; ++cpu) {
        std::uint64_t hwcr = 0;
        int rc = bus.msrRead(cpu, 0xc0010015u, hwcr);
        if (rc != 0) {
            st.error = rc;
            return st;
        }
        hwcr |= (UINT64_C(1) << 21); // TscFreqSel (lock_tsc)
        // Bit 25 = CpbDis (1 disables CPB, 0 enables CPB)
        if (cfg.cpbEnable) hwcr &= ~(UINT64_C(1) << 25);
        else hwcr |= (UINT64_C(1) << 25);
        rc = bus.msrWrite(cpu, 0xc0010015u, hwcr);
        if (rc != 0) {
            st.error = rc;
            return st;
        }
    }

    // Pass 2 (BUG-LS-CPU-02 + D06-R10-04): Rdmsr RMW preserving [62:22] (IddValue/IddDiv/extended bits)
    const std::uint32_t pstateMsr = 0xc0010064u + cfg.pstateIndex;
    const std::uint64_t preserveMask = isZen5PState
        ? ~( (UINT64_C(1) << 63) | (UINT64_C(0xff) << 14) | UINT64_C(0xfff) )
        : ~( (UINT64_C(1) << 63) | (UINT64_C(0xff) << 14) | UINT64_C(0x3fff) );

    for (unsigned cpu = 0; cpu < ctx.logicalCpus; ++cpu) {
        std::uint64_t val = 0;
        int rc = bus.msrRead(cpu, pstateMsr, val);
        if (rc != 0) {
            st.error = rc;
            return st;
        }
        val &= preserveMask;
        if (cfg.iddValue >= 0) {
            val &= ~(UINT64_C(0x3ff) << 22);
            val |= (static_cast<std::uint64_t>(cfg.iddValue & 0xff) << 22) | UINT64_C(0x40000000);
        }
        if (isZen5PState) {
            // Zen 5 SVI3 9-bit VID uses bit 32 for CpuVid[8] (both targetVidMv and raw 9-bit cfg.vid)
            val &= ~(UINT64_C(1) << 32);
            val |= (static_cast<std::uint64_t>((encodedVid >> 8) & 1u) << 32);
        }
        if (cfg.enable) {
            val |= (UINT64_C(1) << 63);
        }
        val |= (static_cast<std::uint64_t>(encodedVid & 0xffu) << 14);
        if (isZen5PState) {
            // Exact Zen 5 12-bit FID encoding (0x772a35 -> 0x772d13): bits [11:0] = MHz / 5
            const std::uint32_t fid12 = (cfg.targetFreqMhz > 0u)
                ? ((cfg.targetFreqMhz / 5u) & 0xfffu)
                : (static_cast<std::uint32_t>(cfg.fid) & 0xfffu);
            val |= static_cast<std::uint64_t>(fid12);
        } else {
            // Pre-Zen 5 8-bit FID [7:0] + 6-bit DID [13:8].
            // Exact ELF (0x7728c0:47): when targetFreqMhz > 0, force DID = 8 (25 MHz step)!
            const std::uint32_t fid8 = (cfg.targetFreqMhz > 0u)
                ? ((cfg.targetFreqMhz / 25u) & 0xffu)
                : (static_cast<std::uint32_t>(cfg.fid) & 0xffu);
            const std::uint32_t effectiveDid = (cfg.targetFreqMhz > 0u) ? 8u : static_cast<std::uint32_t>(cfg.did);
            val |= ((effectiveDid & 0x3fu) << 8) | static_cast<std::uint64_t>(fid8);
        }
        rc = bus.msrWrite(cpu, pstateMsr, val);
        if (rc != 0) {
            st.error = rc;
            return st;
        }
    }
    st.appliedActions.push_back(std::string(isZen5PState ? "pstate_zen5_msr(" : "pstate_msr(") +
                                formatHexU32(pstateMsr) + ")");
    return st;
}

CpuFunctionsStatus applySmuioField(const std::string &valueText,
                                   unsigned busNum, unsigned dev, unsigned fn,
                                   std::uint16_t regOff, unsigned bitPos, unsigned bitWidth,
                                   R8LowLevelBus &bus) {
    CpuFunctionsStatus st;
    const int amdRc = r8RequireAmdCpu(bus);
    if (amdRc != 0) {
        st.error = amdRc;
        return st;
    }
    if (trimAscii(valueText).empty()) {
        st.error = -EINVAL;
        st.dialogTitle = "Status";
        st.dialogBody = "Nothing to Write!";
        return st;
    }
    std::uint32_t fieldVal = 0;
    if (!parseStrictUint32(valueText, 10, fieldVal) ||
        bitPos >= 32u || bitWidth == 0u || bitWidth > 32u - bitPos) {
        st.error = -EINVAL;
        return st;
    }
    std::uint32_t cur = 0;
    int rc = bus.pciRead(busNum, dev, fn, regOff, 4, cur);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    const std::uint32_t mask = (bitWidth == 32u)
        ? 0xffffffffu
        : (((1u << bitWidth) - 1u) << bitPos);
    const std::uint32_t next = (cur & ~mask) | ((fieldVal << bitPos) & mask);
    rc = bus.pciWrite(busNum, dev, fn, regOff, 4, next);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    st.dialogTitle = "Status";
    st.dialogBody = "Settings Applied!";
    st.appliedActions.push_back("smuio_pcicfg_write");
    return st;
}

CpuFunctionsStatus applyCpuSmbusPortOp(int portIndex, bool isWrite, std::uint8_t addr, std::uint8_t reg,
                                       std::uint8_t &value, R8SmbusI2cTransport &smb0, R8SmbusI2cTransport &smb1,
                                       R84S03Mode mode) {
    CpuFunctionsStatus st;
    if (portIndex != 0 && portIndex != 1) {
        if (mode == R84S03Mode::SafeHardwareWrite) {
            st.error = -EINVAL;
            return st;
        }
        // ELF checks currentIndex() == 1 -> port 1, else port 0
        portIndex = 0;
    }
    R8SmbusI2cTransport &bus = (portIndex == 1) ? smb1 : smb0;
    st.error = isWrite ? bus.writeByte(addr, reg, value) : bus.readByte(addr, reg, value);
    if (st.error == 0) {
        st.appliedActions.push_back(std::string(isWrite ? "smb_write_port" : "smb_read_port") +
                                    std::to_string(portIndex));
    }
    return st;
}

CpuFunctionsStatus applyLegacyAsusDramMv(int railKind, std::uint32_t mv, R8SmbusI2cTransport &smb0) {
    CpuFunctionsStatus st;
    std::uint8_t addr = 0;
    std::uint8_t reg = 0;
    if (railKind == 0) {        // Crosshair VIII DRAM Voltage (on_Write_button_2)
        addr = 0x22u; reg = 0x03u;
    } else if (railKind == 1) { // Zenith II DRAM AB Voltage (on_Write_button_3)
        addr = 0x28u; reg = 0x03u;
    } else if (railKind == 2) { // Zenith II DRAM CD Voltage (on_Write_button_4)
        addr = 0x22u; reg = 0x02u;
    } else {
        st.error = -EINVAL;
        return st;
    }
    const std::uint8_t encoded = encodeAsusAmdDramVoltageMv(mv);
    const int rc = smb0.writeByte(addr, reg, encoded);
    if (rc == 0) {
        st.dialogTitle = "Write";
        st.dialogBody = "Applied!";
        st.appliedActions.push_back("smb0(" + formatHexU8(addr) + ":" + formatHexU8(reg) + "=" +
                                    formatHexU8(encoded) + ")");
    } else {
        st.error = rc;
        st.dialogTitle = "Failed";
        st.dialogBody = "SMBUS Write Failed!";
    }
    return st;
}

CpuFunctionsStatus dispatchCpuFunctionsTabRefresh(int tabIndex, R84S03Mode mode) {
    CpuFunctionsStatus st;
    if (mode == R84S03Mode::FaithfulElfReplay) {
        // cpufunctions_tabbar_noop_slot: original connects no-op slot as signal
        st.legacyQuirkWitnessed = true;
        st.legacyQuirkId = "cpufunctions_tabbar_noop_slot";
        return st;
    }
    switch (tabIndex) {
    case 7: st.appliedActions.push_back("refresh_bclk"); break;
    case 8: st.appliedActions.push_back("refresh_pstates"); break;
    case 9: st.appliedActions.push_back("refresh_smuio"); break;
    default: st.appliedActions.push_back("tab_noop"); break;
    }
    return st;
}

// ============================================================================
// 2. percore_cppc (MSR 0xC0010064 & 0xC00102B3)
// ============================================================================

int decodePState0FreqMhz(std::uint64_t msrC0010064, R84S03Mode mode,
                         std::uint32_t &mhzOut, bool *dfsEq9BugOut, bool isZen5) {
    mhzOut = 0;
    if (dfsEq9BugOut) *dfsEq9BugOut = false;

    const std::uint32_t lo = static_cast<std::uint32_t>(msrC0010064 & UINT64_C(0xffffffff));
    if (isZen5) {
        // Zen 5 (Family 0x1A) 12-bit FID (`fid12-x5`): bits [11:0] * 5 MHz (no DFS/DID field)
        const std::uint32_t fid12 = lo & 0xfffu;
        if (fid12 == 0u) {
            return -EINVAL;
        }
        mhzOut = fid12 * 5u;
        return 0;
    }

    const std::uint32_t fid = lo & 0xffu;
    const std::uint32_t dfs = (lo >> 8) & 0x3fu; // bits [13:8]

    // Legacy quirk percore_cppc_div_by_zero: guard dfs == 0!
    if (dfs == 0u) {
        return -EINVAL;
    }
    if (dfs == 8u) {
        mhzOut = fid * 25u;
        return 0;
    }
    if (dfs == 9u && mode == R84S03Mode::FaithfulElfReplay) {
        // Legacy quirk percore_cppc_dfs_eq_9_bug (0x97c48a..0x97c49b):
        // Divides (fid * 25.0) by 1.25 instead of 9 * 0.125 = 1.125!
        if (dfsEq9BugOut) *dfsEq9BugOut = true;
        mhzOut = static_cast<std::uint32_t>((static_cast<double>(fid) * 25.0) / 1.25);
        return 0;
    }
    // Exact AMD BKDG formula: (fid * 25.0) / (dfs * 0.125) = (fid * 200.0) / dfs
    mhzOut = static_cast<std::uint32_t>((static_cast<double>(fid) * 25.0) /
                                        (static_cast<double>(dfs) * 0.125));
    return 0;
}

int readPercoreCppc(unsigned cpu, R8LowLevelBus &bus, R84S03Mode mode, PercoreCppcState &out) {
    out = PercoreCppcState();
    const int amdRc = r8RequireAmdCpu(bus);
    if (amdRc != 0) return amdRc;
    std::uint64_t pstate0 = 0;
    int rc = bus.msrRead(cpu, 0xc0010064u, pstate0);
    if (rc != 0) return rc;

    const bool isZen5 = isAmdZen5Bus(bus, cpu);
    rc = decodePState0FreqMhz(pstate0, mode, out.p0FreqMhz, &out.dfsEq9BugWitnessed, isZen5);
    if (rc != 0) return rc;

    std::uint64_t cppc = 0;
    rc = bus.msrRead(cpu, 0xc00102b3u, cppc);
    if (rc != 0) {
        out = PercoreCppcState();
        return rc;
    }

    const std::uint32_t lo = static_cast<std::uint32_t>(cppc & UINT64_C(0xffffffff));
    out.maxPerf = static_cast<std::uint8_t>(lo & 0xffu);
    out.nomPerf = static_cast<std::uint8_t>((lo >> 8) & 0xffu);
    out.desPerf = static_cast<std::uint8_t>((lo >> 16) & 0xffu);
    out.epp = static_cast<std::uint8_t>((lo >> 24) & 0xffu);

    // Guard nomPerf == 0 (0x97bdac: div ecx would raise SIGFPE) and p0FreqMhz < 25
    if (out.nomPerf == 0u || out.p0FreqMhz < 25u) {
        return -EINVAL;
    }
    const std::uint64_t scaled = (static_cast<std::uint64_t>(out.p0FreqMhz - 25u) *
                                  static_cast<std::uint64_t>(out.maxPerf)) /
                                 static_cast<std::uint64_t>(out.nomPerf);
    // Exact 25 MHz step quantization (0x97bdae..0x97bdbf)
    out.freqMhz = static_cast<std::uint32_t>((scaled / 25u) * 25u);
    return 0;
}

int writePercoreCppc(unsigned cpu, const PercoreCppcState &in, R8LowLevelBus &bus, R84S03Mode mode) {
    const int amdRc = r8RequireAmdCpu(bus);
    if (amdRc != 0) return amdRc;
    std::uint64_t pstate0 = 0;
    int rc = bus.msrRead(cpu, 0xc0010064u, pstate0);
    if (rc != 0) return rc;

    const bool isZen5 = isAmdZen5Bus(bus, cpu);
    std::uint32_t p0Mhz = 0;
    rc = decodePState0FreqMhz(pstate0, mode, p0Mhz, nullptr, isZen5);
    if (rc != 0) return rc;

    std::uint64_t cppc = 0;
    rc = bus.msrRead(cpu, 0xc00102b3u, cppc);
    if (rc != 0) return rc;

    std::uint32_t lo = static_cast<std::uint32_t>(cppc & UINT64_C(0xffffffff));
    const std::uint64_t hi = cppc & UINT64_C(0xffffffff00000000);

    const bool explicitMask = in.hasMaxPerf || in.hasNomPerf || in.hasDesPerf || in.hasEpp;
    const bool updateMaxPerf = explicitMask ? in.hasMaxPerf : true;
    const bool updateNomPerf = explicitMask ? in.hasNomPerf : (in.nomPerf != 0u);
    const bool updateDesPerf = explicitMask ? in.hasDesPerf : (in.desPerf != 0u);
    const bool updateEpp = explicitMask ? in.hasEpp : (in.epp != 0u);

    std::uint8_t newMaxPerf = in.maxPerf;
    if (updateMaxPerf && in.freqMhz > 0u) {
        const std::uint32_t nomPerf = updateNomPerf
            ? static_cast<std::uint32_t>(in.nomPerf)
            : ((lo >> 8) & 0xffu);
        if (nomPerf == 0u || p0Mhz <= 25u) {
            return -EINVAL;
        }
        // Exact 0x97c6d8..0x97c717 rounding: (nomPerf * targetMhz * 10) / (p0Mhz - 25)
        const std::uint64_t q10 = (static_cast<std::uint64_t>(nomPerf) *
                                   static_cast<std::uint64_t>(in.freqMhz) * 10u) /
                                  static_cast<std::uint64_t>(p0Mhz - 25u);
        const std::uint64_t rounded = (q10 / 10u) + ((q10 % 10u) > 4u ? 1u : 0u);
        if (mode == R84S03Mode::SafeHardwareWrite && rounded > 255u) {
            return -ERANGE;
        }
        newMaxPerf = static_cast<std::uint8_t>(rounded & 0xffu);
    }

    if (updateMaxPerf) lo = (lo & 0xffffff00u) | static_cast<std::uint32_t>(newMaxPerf);
    if (updateNomPerf) lo = (lo & 0xffff00ffu) | (static_cast<std::uint32_t>(in.nomPerf) << 8);
    if (updateDesPerf) lo = (lo & 0xff00ffffu) | (static_cast<std::uint32_t>(in.desPerf) << 16);
    if (updateEpp)     lo = (lo & 0x00ffffffu) | (static_cast<std::uint32_t>(in.epp) << 24);

    return bus.msrWrite(cpu, 0xc00102b3u, hi | static_cast<std::uint64_t>(lo));
}

// ============================================================================
// 3. clkstretch (20-Sample Stretch Detector + Untracked QTimer Leak Fix)
// ============================================================================

ClkStretchDetector::ClkStretchDetector(R84S03Mode mode)
    : mode_(mode), state_(State::Idle), stretchDetected_(false),
      activeTimers_(0), leakedTimers_(0),
      windowTicks_(0), consecutiveStretchTicks_(0) {}

void ClkStretchDetector::start() {
    if (mode_ == R84S03Mode::FaithfulElfReplay) {
        // Legacy quirk clkstretch_untracked_qtimer_leak: repeated start leaks QTimers
        if (activeTimers_ > 0u) {
            ++leakedTimers_;
        }
        ++activeTimers_;
    } else {
        // SafeHardwareWrite: single tracked timer handle; zero leaks on restart
        activeTimers_ = 1u;
    }
    deltasGhz_.clear();
    stretchDetected_ = false;
    windowTicks_ = 0u;
    consecutiveStretchTicks_ = 0u;
    state_ = State::Sampling;
}

void ClkStretchDetector::stop() {
    if (mode_ == R84S03Mode::SafeHardwareWrite) {
        activeTimers_ = 0u;
    } else if (activeTimers_ > 0u) {
        --activeTimers_;
    }
    state_ = State::Stopped;
}

void ClkStretchDetector::reset() {
    deltasGhz_.clear();
    stretchDetected_ = false;
    activeTimers_ = 0u;
    leakedTimers_ = 0u;
    windowTicks_ = 0u;
    consecutiveStretchTicks_ = 0u;
    state_ = State::Idle;
}

bool ClkStretchDetector::ingest(const ClkStretchSample &sample) {
    if (deltasGhz_.size() >= kTargetSamples) {
        state_ = State::Complete;
        stretchDetected_ = true;
        return true;
    }
    // Exact thresholds from clkstretch::update (0x758ba0: > 90.0f, 0x758b0b: > eff + 0.025)
    // D06-R10-10: consecutive 20-sample streak; any clean sample resets the streak!
    if (sample.c0Pct > 90.0f &&
        static_cast<double>(sample.setGhz) > static_cast<double>(sample.effGhz) + 0.025) {
        deltasGhz_.push_back(static_cast<double>(sample.setGhz) - static_cast<double>(sample.effGhz));
        consecutiveStretchTicks_ = deltasGhz_.size();
        windowTicks_ = deltasGhz_.size();
    } else {
        deltasGhz_.clear();
        consecutiveStretchTicks_ = 0u;
        windowTicks_ = 0u;
        stretchDetected_ = false;
    }
    if (deltasGhz_.size() >= kTargetSamples) {
        state_ = State::Complete;
        stretchDetected_ = true;
        if (mode_ == R84S03Mode::SafeHardwareWrite) {
            activeTimers_ = 0u;
        }
        return true;
    }
    return false;
}

bool ClkStretchDetector::ingestSnapshot(const std::vector<ClkStretchSample> &perCoreSnapshot) {
    // Exact ELF clkstretch::update (0x7589c0): 20/20 consecutive all-core snapshot window.
    // Declares stretch ONLY if >= 1 core stretches in ALL 20 consecutive snapshots;
    // otherwise clears alert and begins a fresh 20-snapshot window.
    if (state_ == State::Idle || state_ == State::Complete) {
        deltasGhz_.clear();
        windowTicks_ = 0u;
        consecutiveStretchTicks_ = 0u;
        stretchDetected_ = false;
        state_ = State::Sampling;
    }
    bool anyCoreStretched = false;
    double tickMaxDelta = 0.0;
    for (std::size_t i = 0; i < perCoreSnapshot.size(); ++i) {
        const ClkStretchSample &s = perCoreSnapshot[i];
        if (s.c0Pct > 90.0f &&
            static_cast<double>(s.setGhz) > static_cast<double>(s.effGhz) + 0.025) {
            anyCoreStretched = true;
            const double d = static_cast<double>(s.setGhz) - static_cast<double>(s.effGhz);
            if (d > tickMaxDelta) tickMaxDelta = d;
        }
    }
    ++windowTicks_;
    if (anyCoreStretched) {
        ++consecutiveStretchTicks_;
        deltasGhz_.push_back(tickMaxDelta);
    }

    if (windowTicks_ >= kTargetSamples) {
        if (consecutiveStretchTicks_ == kTargetSamples) {
            stretchDetected_ = true;
            state_ = State::Complete;
            if (mode_ == R84S03Mode::SafeHardwareWrite) {
                activeTimers_ = 0u;
            }
            return true;
        }
        // Fewer than 20/20 snapshots stretched: clear alert and start fresh window
        stretchDetected_ = false;
        windowTicks_ = 0u;
        consecutiveStretchTicks_ = 0u;
        deltasGhz_.clear();
        return false;
    }
    return false;
}

double ClkStretchDetector::averageStretchMhz() const {
    if (deltasGhz_.empty()) return 0.0;
    double sum = 0.0;
    for (std::size_t i = 0; i < deltasGhz_.size(); ++i) {
        sum += deltasGhz_[i];
    }
    return (sum / static_cast<double>(deltasGhz_.size())) * 1000.0;
}

// ============================================================================
// 4. slip (16-CCX OC Slipper: Linux Load Hook + 18-vs-19 Line .sav Fix)
// ============================================================================

std::vector<std::string> serializeSlipProfileLines(const SlipProfile &cfg, bool includeTempLine) {
    std::vector<std::string> lines;
    lines.reserve(includeTempLine ? 20u : 19u);
    for (std::size_t i = 0; i < 16u; ++i) {
        lines.push_back(cfg.ccxMhz[i] > 0 ? std::to_string(cfg.ccxMhz[i]) : "0");
    }
    lines.push_back(std::to_string(cfg.voltageMv));
    lines.push_back(std::to_string(cfg.loadThresholdPct));
    lines.push_back(cfg.manualVoltageMode ? "1" : "0");
    if (includeTempLine) {
        lines.push_back(std::to_string(cfg.tempThresholdC));
    }
    return lines;
}

int parseSlipProfileLines(const std::vector<std::string> &lines, R84S03Mode mode, SlipProfile &out) {
    out = SlipProfile();
    if (mode == R84S03Mode::FaithfulElfReplay) {
        // Legacy quirk slip_sav_18_vs_19_line_bug (0x9d584e..0x9d593c):
        // Loops up to index 17 (18 lines), ignores line 18, and forcibly sets
        // radioButton_8 (Manual) to checked because widget pointer != nullptr!
        const std::size_t n = std::min<std::size_t>(lines.size(), 18u);
        for (std::size_t i = 0; i < n; ++i) {
            const int v = parseLenientQtInt(lines[i]);
            if (i < 16u) out.ccxMhz[i] = v;
            else if (i == 16u) out.voltageMv = v;
            else if (i == 17u) out.loadThresholdPct = v;
        }
        out.manualVoltageMode = true;
        out.legacy18LineBugWitnessed = true;
        return 0;
    }

    // SafeHardwareWrite: strict 19-line (or 20-line with temp threshold) schema
    if (lines.size() != 19u && lines.size() != 20u) {
        return -EINVAL;
    }
    for (std::size_t i = 0; i < 16u; ++i) {
        int mhz = 0;
        if (!parseStrictSignedInt(lines[i], mhz) || mhz < 0 || mhz > 10000) return -EINVAL;
        out.ccxMhz[i] = mhz;
    }
    int mv = 0;
    int loadPct = 0;
    int manualFlag = 0;
    // D06-R10-05: Safe mode enforces ELF slip [800, 1560] mV window (or 0 for default/VID)
    if (!parseStrictSignedInt(lines[16], mv) || mv < 0 ||
        (mv > 0 && (mv < 800 || mv > 1560))) return -EINVAL;
    if (!parseStrictSignedInt(lines[17], loadPct) || loadPct < 0 || loadPct > 100) return -EINVAL;
    if (!parseStrictSignedInt(lines[18], manualFlag) || (manualFlag != 0 && manualFlag != 1)) return -EINVAL;
    out.voltageMv = mv;
    out.loadThresholdPct = loadPct;
    out.manualVoltageMode = (manualFlag == 1);
    if (lines.size() == 20u) {
        int tempC = 0;
        if (!parseStrictSignedInt(lines[19], tempC) || tempC < 0 || tempC > 130) return -EINVAL;
        out.tempThresholdC = tempC;
    }
    return 0;
}

int stepSlipGovernor(const SlipProfile &cfg, float cpuLoadPct, float tempC,
                     R8AmdSmuTransport &smu, R84S03Mode mode, bool &ocActive,
                     bool *linuxStubTriggeredOut, unsigned ccxCount) {
    if (linuxStubTriggeredOut) *linuxStubTriggeredOut = false;

    float effectiveLoad = cpuLoadPct;
    if (mode == R84S03Mode::FaithfulElfReplay) {
        // Legacy quirk slip_linux_dead_load_loop: GetCPULoad() (0x4d3490) always returns 0.0f
        effectiveLoad = 0.0f;
        if (linuxStubTriggeredOut) *linuxStubTriggeredOut = true;
    } else {
        if (!std::isfinite(cpuLoadPct) || !std::isfinite(tempC) ||
            cpuLoadPct < 0.0f || cpuLoadPct > 100.0f) {
            return -EINVAL;
        }
    }

    const bool tempOk = (cfg.tempThresholdC <= 0) || (tempC < static_cast<float>(cfg.tempThresholdC));
    const bool loadHigh = (effectiveLoad > static_cast<float>(cfg.loadThresholdPct));

    if (loadHigh && tempOk) {
        // D06-R10-05: Exact ELF slip::set_freq (0x9d1fa0) safe DVFS ordering:
        //   1. Clamp VID to [800, 1560] mV (default 1350 mV when manualVoltageMode && mv==0)
        //   2. Wr_ocvid(clampedVid) BEFORE frequency changes
        //   3. enableocmode()
        //   4. per_ccx_freq(...) with rollback on any error
        int targetVidMv = cfg.voltageMv;
        if (targetVidMv == 0 && cfg.manualVoltageMode) {
            targetVidMv = 1350;
        }
        if (targetVidMv > 0) {
            if (targetVidMv < 800) targetVidMv = 800;
            if (targetVidMv > 1560) targetVidMv = 1560;
            const int vrc = smu.setOcVidMv(targetVidMv);
            if (vrc != 0) {
                if (ocActive) {
                    (void)smu.setOcMode(false);
                    ocActive = false;
                }
                return vrc;
            }
        }
        const int orc = smu.setOcMode(true);
        if (orc != 0) {
            if (ocActive) {
                (void)smu.setOcMode(false);
                ocActive = false;
            }
            return orc;
        }
        ocActive = true;

        const unsigned limit = (ccxCount > 0u && ccxCount <= 16u) ? ccxCount : 16u;
        for (unsigned ccx = 0; ccx < limit; ++ccx) {
            const int mhz = cfg.ccxMhz[static_cast<std::size_t>(ccx)];
            if (mhz <= 0) continue;
            const int rc = smu.setPerCcxFreqMhz(static_cast<int>(ccx), mhz);
            if (rc != 0) {
                (void)smu.setOcMode(false);
                ocActive = false;
                return rc;
            }
        }
        // ELF 8-CCX mirroring (0x9d1fa0:483-522): when ccxCount==8 and slots 8..15 are unset,
        // mirror configured CCX 0..7 entries into 8..15 if requested on 16-slot profiles.
        if (ccxCount == 8u) {
            bool upperPopulated = false;
            for (unsigned ccx = 8u; ccx < 16u; ++ccx) {
                if (cfg.ccxMhz[ccx] > 0) { upperPopulated = true; break; }
            }
            if (!upperPopulated) {
                for (unsigned ccx = 0; ccx < 8u; ++ccx) {
                    const int mhz = cfg.ccxMhz[ccx];
                    if (mhz <= 0) continue;
                    const int rc = smu.setPerCcxFreqMhz(static_cast<int>(ccx + 8u), mhz);
                    if (rc != 0) {
                        (void)smu.setOcMode(false);
                        ocActive = false;
                        return rc;
                    }
                }
            }
        }
        return 0;
    }

    if (ocActive) {
        const int rc = smu.setOcMode(false);
        if (rc != 0) return rc;
        ocActive = false;
    }
    return 0;
}

// ============================================================================
// 5. amd_bycore (3-Tab Governor + CSV Codec)
// ============================================================================

int parseByCoreCsv(const std::string &csvText, std::vector<ByCoreRuleRow> &rowsOut) {
    rowsOut.clear();
    // F-03/F-08: reject embedded NUL bytes
    if (csvText.find('\0') != std::string::npos) return -EINVAL;
    std::istringstream iss(csvText);
    std::string line;
    while (std::getline(iss, line)) {
        const std::string trimmed = trimAscii(line);
        if (trimmed.empty()) continue;
        // F-08: std::getline(',', ...) silently drops a trailing comma; reject it strictly!
        if (trimmed.back() == ',') {
            rowsOut.clear();
            return -EINVAL;
        }
        std::vector<std::string> cols;
        std::istringstream rowSs(trimmed);
        std::string cell;
        while (std::getline(rowSs, cell, ',')) {
            cols.push_back(trimAscii(cell));
        }
        // Fixes amd_bycore_unbounded_at_throw: strictly require 6 integer columns
        if (cols.size() != 6u) {
            rowsOut.clear();
            return -EINVAL;
        }
        ByCoreRuleRow row;
        if (!parseStrictSignedInt(cols[0], row.threshold)) { rowsOut.clear(); return -EINVAL; }
        for (std::size_t c = 0; c < 4u; ++c) {
            if (!parseStrictSignedInt(cols[c + 1u], row.ccxMhz[c]) || row.ccxMhz[c] < 0) {
                rowsOut.clear();
                return -EINVAL;
            }
        }
        if (!parseStrictSignedInt(cols[5], row.ocVidMv) || row.ocVidMv < 0) {
            rowsOut.clear();
            return -EINVAL;
        }
        rowsOut.push_back(row);
    }
    if (rowsOut.empty()) return -EINVAL;
    return 0;
}

std::string serializeByCoreCsv(const std::vector<ByCoreRuleRow> &rows) {
    std::ostringstream oss;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        oss << rows[i].threshold << ','
            << rows[i].ccxMhz[0] << ','
            << rows[i].ccxMhz[1] << ','
            << rows[i].ccxMhz[2] << ','
            << rows[i].ccxMhz[3] << ','
            << rows[i].ocVidMv << '\n';
    }
    return oss.str();
}

static const ByCoreRuleRow *selectMatchingRule(const std::vector<ByCoreRuleRow> &rules, int metric) {
    const ByCoreRuleRow *matched = nullptr;
    for (std::size_t i = 0; i < rules.size(); ++i) {
        if (rules[i].threshold <= metric) {
            matched = &rules[i];
        }
    }
    return matched;
}

static double averageRuleFreq(const ByCoreRuleRow &r, unsigned ccxCount = 4u) {
    const unsigned n = (ccxCount >= 1u && ccxCount <= 4u) ? ccxCount : 4u;
    double sum = 0.0;
    for (unsigned c = 0; c < n; ++c) {
        sum += static_cast<double>(r.ccxMhz[c]);
    }
    return sum / static_cast<double>(n);
}

int evaluateByCoreStep(const std::vector<ByCoreRuleRow> &coreRules,
                       const std::vector<ByCoreRuleRow> &powerRules,
                       const std::vector<ByCoreRuleRow> &tempRules,
                       const ByCoreTelemetry &tele,
                       ByCoreGovernorState &state,
                       R8AmdSmuTransport &smu, std::string &logOut) {
    logOut.clear();
    int loadedCores = 0;
    for (std::size_t i = 0; i < tele.coreC0Pct.size(); ++i) {
        if (tele.coreC0Pct[i] > 30.0f) { // 0x6f0f10: comiss xmm0, 30.0f
            ++loadedCores;
        }
    }
    const int pkgPowerW = static_cast<int>(tele.packagePowerW);

    // Derive topology-aware coresPerCcx when ccxCount is supplied (e.g. 16C / 2 CCD = 8 cores/CCD
    // on 9950X3D2), while keeping legacy 4-cores/CCX behavior when ccxCount == 0.
    const bool hasExplicitTopology = (tele.ccxCount > 0u);
    const unsigned ccxActive = hasExplicitTopology
        ? std::min<unsigned>(4u, tele.ccxCount)
        : ((tele.coreCount > 8u) ? 4u : 2u);
    const unsigned coresPerCcx = hasExplicitTopology
        ? std::max<unsigned>(1u, (std::max<unsigned>(1u, tele.coreCount) + ccxActive - 1u) / ccxActive)
        : 4u;
    const unsigned evalCcxLimit = hasExplicitTopology ? ccxActive : 4u;

    std::array<int, 4> ccxMaxTemp{{0, 0, 0, 0}};
    for (unsigned ccx = 0; ccx < ccxActive; ++ccx) {
        int mx = 0;
        for (unsigned c = 0; c < coresPerCcx; ++c) {
            const std::size_t idx = static_cast<std::size_t>(ccx * coresPerCcx + c);
            if (idx < tele.coreTempC.size()) {
                const int tc = static_cast<int>(tele.coreTempC[idx]);
                if (tc > mx) mx = tc;
            }
        }
        ccxMaxTemp[ccx] = mx;
    }
    // Unused CCX slots default to 99C (matches ELF 0x6f0b90:219 on <=8-core CPUs)
    for (unsigned ccx = ccxActive; ccx < 4u; ++ccx) {
        ccxMaxTemp[ccx] = 99;
    }

    // D06-R10-06: Build candidate rules across CoreCount, Power, and per-CCX Temp,
    // using max(vid) across matched per-CCX temp rules and selecting the SINGLE winning
    // rule with the lowest average frequency (never cross-mixing another rule's lower VID!).
    std::vector<ByCoreRuleRow> candidates;
    if (const ByCoreRuleRow *r = selectMatchingRule(coreRules, loadedCores)) {
        candidates.push_back(*r);
    }
    if (const ByCoreRuleRow *r = selectMatchingRule(powerRules, pkgPowerW)) {
        candidates.push_back(*r);
    }

    // Determine fallback baseline for cooler CCXs that haven't hit a temp threshold yet
    const ByCoreRuleRow *nonTempBase = nullptr;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (!nonTempBase || averageRuleFreq(candidates[i], evalCcxLimit) < averageRuleFreq(*nonTempBase, evalCcxLimit)) {
            nonTempBase = &candidates[i];
        }
    }

    if (!tempRules.empty()) {
        ByCoreRuleRow tempCand;
        bool anyTempMatched = false;
        for (unsigned ccx = 0; ccx < evalCcxLimit; ++ccx) {
            const ByCoreRuleRow *tr = selectMatchingRule(tempRules, ccxMaxTemp[ccx]);
            if (tr != nullptr) {
                anyTempMatched = true;
                tempCand.ccxMhz[ccx] = tr->ccxMhz[ccx];
                if (tr->ocVidMv > tempCand.ocVidMv) {
                    tempCand.ocVidMv = tr->ocVidMv; // max(vid) across matched per-CCX temp rules!
                }
            } else if (nonTempBase != nullptr) {
                tempCand.ccxMhz[ccx] = nonTempBase->ccxMhz[ccx];
                if (nonTempBase->ocVidMv > tempCand.ocVidMv) {
                    tempCand.ocVidMv = nonTempBase->ocVidMv;
                }
            }
        }
        if (anyTempMatched) {
            candidates.push_back(tempCand);
        }
    }

    if (!candidates.empty()) {
        // Select single winning candidate with lowest average active-CCX frequency
        std::size_t bestIdx = 0u;
        double bestAvg = averageRuleFreq(candidates[0], evalCcxLimit);
        for (std::size_t i = 1u; i < candidates.size(); ++i) {
            const double avg = averageRuleFreq(candidates[i], evalCcxLimit);
            if (avg < bestAvg) {
                bestAvg = avg;
                bestIdx = i;
            }
        }
        const ByCoreRuleRow &win = candidates[bestIdx];
        int targetVid = win.ocVidMv;
        if (targetVid > 0) {
            if (targetVid < 800) targetVid = 800;
            if (targetVid > 1560) targetVid = 1560;
        }

        // Exact ELF DVFS hysteresis ordering (0x6f0b90:784..804):
        // 1. If raising VID (newVid > prevVid): setOcVidMv BEFORE frequency changes!
        if (targetVid > 0 && targetVid > state.prevVidMv) {
            const int rc = smu.setOcVidMv(targetVid);
            if (rc != 0) return rc;
            state.prevVidMv = targetVid;
        }
        // 2. Enable OC mode once on entry
        if (!state.ocEnabled) {
            const int rc = smu.setOcMode(true);
            if (rc != 0) return rc;
            state.ocEnabled = true;
        }
        // 3. Apply changed CCX frequencies (strictly bounded to active CCD/CCX count when topology is known!)
        for (unsigned ccx = 0; ccx < evalCcxLimit; ++ccx) {
            const int mhz = win.ccxMhz[ccx];
            if (mhz > 0 && mhz != state.prevCcxMhz[ccx]) {
                const int rc = smu.setPerCcxFreqMhz(static_cast<int>(ccx), mhz);
                if (rc != 0) return rc;
                state.prevCcxMhz[ccx] = mhz;
            }
        }
        // 4. If lowering VID (newVid < prevVid): setOcVidMv AFTER frequency drop!
        if (targetVid > 0 && targetVid < state.prevVidMv) {
            const int rc = smu.setOcVidMv(targetVid);
            if (rc != 0) return rc;
            state.prevVidMv = targetVid;
        }
    }

    std::ostringstream oss;
    oss << "Loaded Cores: " << loadedCores << "\n"
        << "Power: " << pkgPowerW << "w";
    for (unsigned ccx = 0; ccx < ccxActive; ++ccx) {
        oss << "\nCCX" << ccx << " Temp: " << ccxMaxTemp[ccx] << "C";
    }
    logOut = oss.str();
    return 0;
}

int evaluateByCoreStep(const std::vector<ByCoreRuleRow> &coreRules,
                       const std::vector<ByCoreRuleRow> &powerRules,
                       const std::vector<ByCoreRuleRow> &tempRules,
                       const ByCoreTelemetry &tele,
                       R8AmdSmuTransport &smu, std::string &logOut) {
    ByCoreGovernorState freshState;
    return evaluateByCoreStep(coreRules, powerRules, tempRules, tele, freshState, smu, logOut);
}

// ============================================================================
// 6. xfr_sim (92.0C temp_guard, 41/29-LD calculate_vid, closeEvent Fix)
// ============================================================================

int stepXfrTempGuard(float tempC, XfrSimState &state, R8AmdSmuTransport &smu) {
    if (!std::isfinite(tempC)) return -EINVAL;
    // Exact logic from xfr_sim::temp_guard (0xa74420): threshold = 92.0f
    if (tempC > 92.0f) {
        if (state.ocEnabled) {
            int rc = smu.setAllCoreFreqMhz(3600); // 0xe10
            if (rc != 0) return rc;
            rc = smu.setOcVidMv(1280);            // 0x500
            if (rc != 0) return rc;
            rc = smu.setOcMode(false);
            if (rc != 0) return rc;
            state.ocEnabled = false;
            state.thermalTripped = true;
        }
        return 0;
    }
    if (!state.ocEnabled) {
        const int rc = smu.setOcMode(true);
        if (rc != 0) return rc;
        state.ocEnabled = true;
        state.thermalTripped = false;
    }
    return 0;
}

double evaluateXfrVidModel(const std::vector<double> &features, bool gt8Cores, bool &empiricalUnverifiedOut) {
    empiricalUnverifiedOut = true;
    // Exact 0xa76544..0xa76602 behavior: if feature[13] == 0.0, skip dot product & intercept
    if (features.size() <= 13u || features[13] == 0.0) {
        return 0.0;
    }
    const double *tbl = gt8Cores ? kXfrVidGt8Table.data() : kXfrVidLe8Table.data();
    const std::size_t tblSize = gt8Cores ? kXfrVidGt8Table.size() : kXfrVidLe8Table.size();
    const std::size_t count = std::min(features.size(), tblSize - 1u);

    double acc = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        acc += features[i] * tbl[i + 1u];
    }
    acc += tbl[0];
    // Strict SVI2 [0.0, 1.55] V clamp (0x168bc00 = 1.55)
    if (acc < 0.0) acc = 0.0;
    if (acc > 1.55) acc = 1.55;
    return acc;
}

double evaluateXfrFreqcModel(const std::vector<double> &features, bool &empiricalUnverifiedOut) {
    empiricalUnverifiedOut = true;
    double acc = kXfrFreqcTable[0];
    const std::size_t count = std::min(features.size(), kXfrFreqcTable.size() - 1u);
    for (std::size_t i = 0; i < count; ++i) {
        acc += features[i] * kXfrFreqcTable[i + 1u];
    }
    return acc;
}

double evaluateXfrVoltcModel(const std::vector<double> &features, bool &empiricalUnverifiedOut) {
    empiricalUnverifiedOut = true;
    double acc = kXfrVoltcTable[0];
    const std::size_t count = std::min(features.size(), kXfrVoltcTable.size() - 1u);
    for (std::size_t i = 0; i < count; ++i) {
        acc += features[i] * kXfrVoltcTable[i + 1u];
    }
    return acc;
}

double evaluateXfrFreq2Model(const std::vector<double> &features, bool &empiricalUnverifiedOut) {
    empiricalUnverifiedOut = true;
    double acc = kXfrFreq2Table[0];
    const std::size_t count = std::min(features.size(), kXfrFreq2Table.size() - 1u);
    for (std::size_t i = 0; i < count; ++i) {
        acc += features[i] * kXfrFreq2Table[i + 1u];
    }
    return acc;
}

void closeXfrSim(XfrSimState &state, R84S03Mode mode, R8AmdSmuTransport *smu) {
    if (smu) {
        (void)smu->setOcMode(false);
    }
    state.ocEnabled = false;
    state.xfrLoopConnected = false;
    if (mode == R84S03Mode::SafeHardwareWrite) {
        state.xfrLoop2Connected = false;
        state.legacyLoop2LeakWitnessed = false;
    } else {
        // Legacy quirk xfr_sim_closeevent_leak_xfrloop2 (0xa745b0):
        // disconnects xfrloop() ONLY, leaving xfrloop2() connected!
        if (state.xfrLoop2Connected) {
            state.legacyLoop2LeakWitnessed = true;
        }
    }
}

// ============================================================================
// 7-17. amdvf + All 10 QThread Workers
// ============================================================================

bool isKnownGraniteBrandSku(const std::string &brand) {
    static const char *const kGraniteSkus[] = {
        "9950X3D2", "9950X3D", "9900X3D", "9850X3D", "9800X3D", "9600X3D",
        "9950X", "9900X", "9700X", "9600X",
        "9950", "9900", "9800", "9700", "9600"
    };
    for (std::size_t i = 0; i < sizeof(kGraniteSkus) / sizeof(kGraniteSkus[0]); ++i) {
        if (brand.find(kGraniteSkus[i]) != std::string::npos) return true;
    }
    return false;
}

bool isKnownRaphaelBrandSku(const std::string &brand) {
    static const char *const kSkus[] = {
        "7800X3D", "7900X3D", "7950X3D", "7600X", "7700X", "7900X",
        "7950X", "7600", "7800", "7900", "7950", "7700"
    };
    for (std::size_t i = 0; i < sizeof(kSkus) / sizeof(kSkus[0]); ++i) {
        if (brand.find(kSkus[i]) != std::string::npos) return true;
    }
    return isKnownGraniteBrandSku(brand);
}

AmdVfButtonDispatch resolveAmdVfButtonDispatch(const R8AmdPlatformContext &ctx, AmdVfButton button) {
    AmdVfButtonDispatch d;
    d.button = button;
    const bool usesAm5Path = ctx.isRaphael || ctx.isGranite;
    const bool usesTr5Path = ctx.isTr5 || ctx.isShimada;
    switch (button) {
    case AmdVfButton::GetMaxFreq:
        d.label = "Get Max Freq";
        d.usesRaphaelPath = usesAm5Path;
        d.helperName = usesAm5Path ? "get_output+scaleit" : "calculate_freq2c";
        break;
    case AmdVfButton::GetVolt:
        d.label = "Get Volt";
        d.usesRaphaelPath = usesAm5Path;
        d.helperName = usesAm5Path ? "get_output+scaleit" : "calculate_voltc";
        break;
    case AmdVfButton::GetScaling:
        d.label = "Get Scaling";
        d.usesRaphaelPath = usesAm5Path;
        d.helperName = usesAm5Path ? "raphael_scaling_charts" : "legacy_scaling_charts";
        break;
    case AmdVfButton::GetSp:
        d.label = "Get SP";
        d.usesRaphaelPath = usesAm5Path;
        d.requiresLiveThreads = true;
        d.helperName = usesAm5Path ? "raphael_pred" : "sq_loopc";
        break;
    case AmdVfButton::GetBoostCurve:
        d.label = "Get Boost Curve";
        d.usesTr5Path = usesTr5Path;
        d.requiresLiveThreads = true;
        d.helperName = usesTr5Path ? "tr5_get_boost_curve" : "get_boost_curve";
        break;
    case AmdVfButton::LoopBoostCurve:
        d.label = "Loop Boost Curve";
        d.usesTr5Path = usesTr5Path;
        d.requiresLiveThreads = true;
        d.helperName = usesTr5Path ? "tr5_loop_boost_curve" : "loop_boost_curve";
        break;
    case AmdVfButton::GetAllRoundPerf:
        d.label = "Get All Round Perf";
        d.requiresLiveThreads = true;
        d.helperName = "factor64_sievee_score";
        break;
    case AmdVfButton::GetVfBeforeStretch:
        d.label = "Get VF just b4 Stretch";
        d.usesTr5Path = usesTr5Path;
        d.requiresLiveThreads = true;
        d.helperName = usesTr5Path ? "tr5_get_stretch" : "get_stretch";
        break;
    case AmdVfButton::GetVf:
        d.label = "Get VF";
        d.usesTr5Path = usesTr5Path;
        d.requiresLiveThreads = true;
        d.helperName = usesTr5Path ? "tr5_get_vf" : "get_vf";
        break;
    case AmdVfButton::GetBoth:
        d.label = "Get Both";
        d.usesTr5Path = usesTr5Path;
        d.requiresLiveThreads = true;
        d.helperName = usesTr5Path ? "tr5_get_both" : "get_both";
        break;
    case AmdVfButton::SaveCsv:
        d.label = "Save CSV";
        d.helperName = "save_file";
        break;
    case AmdVfButton::LoopFocusCores:
        d.label = "Loop Focus Cores";
        d.usesTr5Path = usesTr5Path;
        d.requiresLiveThreads = true;
        d.helperName = usesTr5Path ? "tr5_loop_focus_cores" : "loop_focus_cores";
        break;
    case AmdVfButton::TraceVf:
        d.label = "Trace VF ";
        d.requiresLiveThreads = true;
        d.helperName = "Trace_Thread";
        break;
    }
    return d;
}

int decodeAmdMsrC0010293(std::uint64_t rawMsr, AmdVfCoreSample &out, bool isZen5) {
    out = AmdVfCoreSample();
    out.empirical_model_unverified = true;
    const std::uint32_t lo = static_cast<std::uint32_t>(rawMsr & UINT64_C(0xffffffff));
    const std::uint64_t vid = static_cast<std::uint64_t>((lo >> 14) & 0xffu);

    if (isZen5) {
        // Zen 5 (Family 0x1A) 12-bit FID (`fid12-x5`): bits [11:0] * 5 MHz (no DID field);
        // SVI3 9-bit VID: bit 32 (CpuVid[8]) | bits [21:14] (CpuVid[7:0]), vid9 * 5 + 245 mV.
        const std::uint64_t fid12 = static_cast<std::uint64_t>(lo & 0xfffu);
        if (fid12 == 0u) {
            return -EINVAL;
        }
        const std::uint64_t vid9 =
            (((rawMsr >> 32) & UINT64_C(1)) << 8) | vid;
        out.freqMhz = fid12 * UINT64_C(5);
        out.vidMv = vid9 * UINT64_C(5) + UINT64_C(245);
        return 0;
    }

    const std::uint64_t fid = static_cast<std::uint64_t>(lo & 0xffu);
    const std::uint64_t did = static_cast<std::uint64_t>((lo >> 8) & 0x3fu);

    // Fixes amdvf_div_by_zero_did (0x70ba26: div rsi)
    if (did == 0u) {
        return -EINVAL;
    }
    // Exact ELF integer math at 0x70ba0f..0x70ba6b:
    // freq = ((fid * 1,000,000 / did) * 200) / 1,000,000
    // vid_mv = ((vid * 500 + 24500) >> 2) / 25 = vid * 5 + 245
    const std::uint64_t ratioScaled = (fid * UINT64_C(1000000)) / did;
    out.freqMhz = (ratioScaled * UINT64_C(200)) / UINT64_C(1000000);
    out.vidMv = vid * UINT64_C(5) + UINT64_C(245);
    return 0;
}

std::int64_t scaleitFixedPoint(std::int64_t a, std::int64_t b, std::int64_t x) {
    // Exact amdvf::scaleit (0x70bb40): (pair[0] + pair[1] * x) / 1,000,000
    return (a + b * x) / 1000000LL;
}

std::int64_t evalAmdVfLut(const std::vector<std::int64_t> &flatTable,
                          std::size_t rows, std::size_t cols,
                          const std::vector<std::int64_t> &features,
                          std::int64_t key, bool normalized) {
    if (rows < 3u || cols == 0u || flatTable.size() < rows * cols) {
        return 0;
    }
    // Row 0 = upper bound (> key), Row 1 = lower bound (<= key) matching 0x70bab0/0x70bcb0
    std::size_t col = cols;
    for (std::size_t c = 0; c < cols; ++c) {
        if (flatTable[c] > key && flatTable[cols + c] <= key) {
            col = c;
            break;
        }
    }
    if (col == cols) return 0;

    std::int64_t acc = flatTable[2u * cols + col];
    const std::size_t coeffRows = normalized ? (rows - 4u) : (rows - 3u);
    const std::size_t nFeat = std::min(features.size(), coeffRows);
    for (std::size_t i = 0; i < nFeat; ++i) {
        acc += features[i] * flatTable[(3u + i) * cols + col];
    }
    if (normalized) {
        acc += flatTable[(rows - 1u) * cols + col];
        return acc / 2000000LL; // 0x70bb31: sar rax, 0x13 (/ 2,000,000)
    }
    return acc / 1000000LL;     // 0x70bd25: sar rax, 0x12 (/ 1,000,000)
}

double computeAllRoundPerfStepScore(double elapsedSec) {
    // Exact 0x740975..0x74097b: 1100.431 - 24.34 * elapsedSec
    return 1100.431 - 24.34 * elapsedSec;
}

double computeAmdVfCurrentThresh(const std::vector<double> &features, bool &empiricalUnverifiedOut) {
    empiricalUnverifiedOut = true;
    double acc = kAmdVfCurrentThreshTable[0];
    const std::size_t count = std::min(features.size(), kAmdVfCurrentThreshTable.size() - 1u);
    for (std::size_t i = 0; i < count; ++i) {
        acc += features[i] * kAmdVfCurrentThreshTable[i + 1u];
    }
    return acc;
}

double computeAmdVfFreq2c(const std::vector<double> &features, bool &empiricalUnverifiedOut) {
    empiricalUnverifiedOut = true;
    double acc = kAmdVfFreq2cCoeffs[0];
    const std::size_t count = std::min(features.size(), kAmdVfFreq2cCoeffs.size() - 1u);
    for (std::size_t i = 0; i < count; ++i) {
        acc += features[i] * kAmdVfFreq2cCoeffs[i + 1u];
    }
    return acc;
}

double computeAmdVfVoltc(const std::vector<double> &features, bool &empiricalUnverifiedOut) {
    empiricalUnverifiedOut = true;
    double acc = kAmdVfVoltcCoeffs[0];
    const std::size_t count = std::min(features.size(), kAmdVfVoltcCoeffs.size() - 1u);
    for (std::size_t i = 0; i < count; ++i) {
        acc += features[i] * kAmdVfVoltcCoeffs[i + 1u];
    }
    // Exact 0x70cf74..0x70cfc0: * 1.04605, floored at 930.0 mV
    acc *= 1.04605;
    if (acc < 930.0) acc = 930.0;
    return acc;
}

double computeAmdVfSilQuality(const std::vector<double> &features, bool &empiricalUnverifiedOut) {
    empiricalUnverifiedOut = true;
    double acc = kAmdVfSilQualityTable[0];
    const std::size_t count = std::min(features.size(), kAmdVfSilQualityTable.size() - 1u);
    for (std::size_t i = 0; i < count; ++i) {
        acc += features[i] * kAmdVfSilQualityTable[i + 1u];
    }
    return acc;
}

double computeAmdVfScaling(const std::vector<double> &features, bool &empiricalUnverifiedOut) {
    return computeAmdVfFreq2c(features, empiricalUnverifiedOut);
}

std::string serializeAmdVfCsv(const std::vector<std::vector<std::string>> &rows) {
    std::ostringstream oss;
    for (std::size_t r = 0; r < rows.size(); ++r) {
        for (std::size_t c = 0; c < rows[r].size(); ++c) {
            if (c > 0u) oss << ',';
            oss << rows[r][c];
        }
        oss << '\n';
    }
    return oss.str();
}

AmdVfCsvExportResult exportAmdVfCsvBundle(const std::vector<std::vector<std::string>> &allCoreRows,
                                          const std::vector<std::vector<std::string>> &coRows,
                                          const std::vector<std::vector<std::string>> &perCoreRows) {
    AmdVfCsvExportResult res;
    if (allCoreRows.empty() && coRows.empty() && perCoreRows.empty()) {
        res.error = -ENODATA;
        res.dialogTitle = "Error";
        res.dialogBody = "No Data to Save!";
        return res;
    }
    if (!allCoreRows.empty()) {
        res.writtenFilenames.push_back("all_core_vf.csv");
        res.writtenPayloads.push_back(serializeAmdVfCsv(allCoreRows));
    }
    if (!coRows.empty()) {
        res.writtenFilenames.push_back("co_vf.csv");
        res.writtenPayloads.push_back(serializeAmdVfCsv(coRows));
    }
    if (!perCoreRows.empty()) {
        res.writtenFilenames.push_back("per_core_vf.csv");
        res.writtenPayloads.push_back(serializeAmdVfCsv(perCoreRows));
    }
    res.dialogTitle = "Save";
    res.dialogBody = "Saved!";
    return res;
}

AmdVfReaderStepResult stepAmdVfReaderWorker(AmdVfWorkerKind kind,
                                            const std::vector<float> &coreC0Pct,
                                            const std::vector<float> &coreSetGhz,
                                            const std::vector<float> &coreEffGhz,
                                            unsigned targetCore,
                                            float scalarMetric,
                                            double rawBclkMhz) {
    AmdVfReaderStepResult res;
    const std::size_t n = std::min(coreC0Pct.size(), std::min(coreSetGhz.size(), coreEffGhz.size()));

    if (kind == AmdVfWorkerKind::PercoreReadingThread ||
        kind == AmdVfWorkerKind::PercoreReadingThread2) {
        if (targetCore < n && coreC0Pct[targetCore] > 99.0f) { // 0x7118cb: > 99.0f
            res.sampleAccepted = true;
            res.tuple.push_back(coreSetGhz[targetCore]);
            res.tuple.push_back(coreEffGhz[targetCore]);
            if (kind == AmdVfWorkerKind::PercoreReadingThread2) {
                res.tuple.push_back(scalarMetric);
            }
        }
        return res;
    }

    if (kind == AmdVfWorkerKind::ReaderThread ||
        kind == AmdVfWorkerKind::ReaderThreadAff) {
        double maxGhz = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            if (coreC0Pct[i] > 92.0f) { // c0 > 92.0f
                res.activeCores.push_back(static_cast<unsigned>(i));
                if (static_cast<double>(coreSetGhz[i]) > maxGhz) {
                    maxGhz = static_cast<double>(coreSetGhz[i]);
                }
            }
        }
        if (!res.activeCores.empty()) {
            res.sampleAccepted = true;
            res.maxFreqMhz = maxGhz * 1000.0; // dostopit multiplies GHz by 1000.0f
        }
        return res;
    }

    if (kind == AmdVfWorkerKind::TraceThread) {
        // BCLK clamped strictly to (0, 200) -> fallback 100.0 if out-of-range
        res.clampedBclkMhz = (std::isfinite(rawBclkMhz) && rawBclkMhz > 0.0 && rawBclkMhz < 200.0)
            ? rawBclkMhz : 100.0;
        for (std::size_t i = 0; i < n; ++i) {
            if (coreC0Pct[i] > 50.0f) { // c0 > 50.0f
                res.activeCores.push_back(static_cast<unsigned>(i));
            }
        }
        res.sampleAccepted = !res.activeCores.empty();
        return res;
    }

    return res;
}

int completeAmdVfWorkingThread(AmdVfWorkerPool &pool) {
    // Atomic decrement fixing amdvf_nonatomic_threads_left (0x70c066)
    const int prev = pool.threadsLeft.fetch_sub(1);
    return prev - 1;
}

void shutdownAmdVfWorkers(AmdVfWorkerPool &pool, R84S03Mode mode) {
    pool.primerStopRequested = true;
    pool.selfDeleteLaterCount = 0;
    pool.deletedWorkerCount = 0;
    pool.leakedWorkerCount = 0;

    for (std::size_t i = 0; i < pool.workers.size(); ++i) {
        pool.workers[i].running = false;
        if (mode == R84S03Mode::SafeHardwareWrite) {
            pool.workers[i].deleted = true;
            ++pool.deletedWorkerCount;
        } else {
            // Legacy quirk amdvf_closeevent_this_deletelater_bug (0x70be40..0x70bee7):
            // calls this->deleteLater() instead of vec[i]->deleteLater(), leaking every worker!
            pool.workers[i].deleted = false;
            ++pool.selfDeleteLaterCount;
            ++pool.leakedWorkerCount;
        }
    }
}

// ============================================================================
// Offline Capture Decoders & Board Panel Registry (All 11 S03 Actions)
// ============================================================================

namespace {

using capture_json::Json;
using capture_json::check;

R84S03Mode readCaptureMode(const Json &inputs) {
    if (!inputs.has("mode")) return R84S03Mode::SafeHardwareWrite;
    const auto &m = inputs.at("mode");
    check(m.kind == Json::String, "Expected string mode");
    if (m.text == "safe") return R84S03Mode::SafeHardwareWrite;
    if (m.text == "replay") return R84S03Mode::FaithfulElfReplay;
    check(false, "Unknown R8.4-S03 capture mode (expected 'safe' or 'replay')");
    return R84S03Mode::SafeHardwareWrite;
}

std::string readStrOpt(const Json &obj, const char *key, const std::string &defVal = "") {
    if (!obj.has(key)) return defVal;
    const auto &v = obj.at(key);
    check(v.kind == Json::String, "Expected string field");
    return v.text;
}

bool readBoolOpt(const Json &obj, const char *key, bool defVal = false) {
    if (!obj.has(key)) return defVal;
    const auto &v = obj.at(key);
    check(v.kind == Json::Boolean, "Expected boolean field");
    return v.text == "true";
}

bool parseStrictDecimalDouble(const std::string &s, double &out) {
    out = 0.0;
    if (s.empty() || s.find('\0') != std::string::npos) return false;
    if (std::isspace(static_cast<unsigned char>(s.front())) ||
        std::isspace(static_cast<unsigned char>(s.back()))) {
        return false;
    }
    // Reject C99 hexadecimal floats (0x... / 0X...)
    std::size_t numStart = 0;
    if (s[0] == '+' || s[0] == '-') numStart = 1;
    if (numStart + 1u < s.size() && s[numStart] == '0' &&
        (s[numStart + 1u] == 'x' || s[numStart + 1u] == 'X')) {
        return false;
    }
    errno = 0;
    char *endp = nullptr;
    const double d = std::strtod(s.c_str(), &endp);
    if (endp != s.c_str() + s.size() || errno != 0 || !std::isfinite(d)) {
        return false;
    }
    out = d;
    return true;
}

double readNum(const Json &v) {
    check(v.kind == Json::Number, "Expected JSON number");
    double d = 0.0;
    check(parseStrictDecimalDouble(v.text, d), "Invalid numeric value");
    return d;
}

class CaptureClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override { now_ += us; return 0; }
private:
    std::uint64_t now_ = 0;
};

class CaptureLowLevelBus final : public R8LowLevelBus {
public:
    std::map<std::uint64_t, std::uint32_t> mmio32;
    std::map<std::uint64_t, std::uint64_t> msrs;
    std::map<std::uint32_t, CpuIdReply> cpuidLeaves;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> msrWrites;

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0; return 0; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return 0; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }
    int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
        const auto it = mmio32.find(phys);
        out = (it != mmio32.end()) ? it->second : 0u;
        return 0;
    }
    int memWrite(std::uint64_t phys, int, std::uint64_t value) override {
        mmio32[phys] = static_cast<std::uint32_t>(value & UINT64_C(0xffffffff));
        return 0;
    }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        out = 0;
        return 0;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override {
        return 0;
    }
    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        const std::uint64_t k = (static_cast<std::uint64_t>(cpu) << 32) | reg;
        const auto it = msrs.find(k);
        out = (it != msrs.end()) ? it->second : 0u;
        return 0;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        const std::uint64_t k = (static_cast<std::uint64_t>(cpu) << 32) | reg;
        msrs[k] = value;
        msrWrites.push_back(std::make_pair(reg, value));
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        const auto it = cpuidLeaves.find(leaf);
        return (it != cpuidLeaves.end()) ? it->second : CpuIdReply();
    }
    R8Clock &clock() override { return clock_; }
private:
    CaptureClock clock_;
};

class CaptureSmu final : public R8AmdSmuTransport {
public:
    std::uint8_t nextStatus = 0x01u;
    std::uint32_t nextData = 0x1234u;
    unsigned flushCount = 0;
    bool ocEnabled = false;
    int lastAllCoreMhz = 0;
    int lastOcVidMv = 0;
    std::vector<std::string> log;

    R8AmdSmuReply biosSmuCmd(std::uint8_t cmd, std::uint64_t arg) override {
        log.push_back("bios_smu:" + formatHexU8(cmd) + ":" + std::to_string(arg));
        R8AmdSmuReply r; r.smuStatus = nextStatus; r.data = nextData; return r;
    }
    R8AmdSmuReply mp1SmuCmd(std::uint8_t cmd, std::uint32_t arg) override {
        log.push_back("mp1_smu:" + formatHexU8(cmd) + ":" + std::to_string(arg));
        R8AmdSmuReply r; r.smuStatus = nextStatus; r.data = nextData; return r;
    }
    R8AmdSmuReply testSmcCmd(std::uint32_t arg, std::uint32_t cmd, bool flag) override {
        log.push_back("test_smc:" + formatHexU32(cmd) + ":" + std::to_string(arg) + ":" + (flag ? "1" : "0"));
        R8AmdSmuReply r; r.smuStatus = nextStatus; r.data = nextData; return r;
    }
    int setOcMode(bool enable) override { ocEnabled = enable; log.push_back(enable ? "oc_on" : "oc_off"); return 0; }
    int setOcVidMv(int mv) override { lastOcVidMv = mv; log.push_back("vid:" + std::to_string(mv)); return 0; }
    int setAllCoreFreqMhz(int mhz) override { lastAllCoreMhz = mhz; log.push_back("all_freq:" + std::to_string(mhz)); return 0; }
    int setPerCcxFreqMhz(int ccx, int mhz) override {
        log.push_back("ccx" + std::to_string(ccx) + ":" + std::to_string(mhz));
        return 0;
    }
    int setPerCoreFreqMhz(int ccd, int ccx, int core, int mhz) override {
        log.push_back("core:" + std::to_string(ccd) + ":" + std::to_string(ccx) + ":" +
                      std::to_string(core) + ":" + std::to_string(mhz));
        return 0;
    }
    int setPboFmaxOffset(std::uint32_t offsetMhz) override {
        log.push_back("fmax:" + std::to_string(offsetMhz));
        return 0;
    }
    int setCurveOptAllCore(int value) override { log.push_back("co_all:" + std::to_string(value)); return 0; }
    int setCurveOptPerCore(int ccd, int core, int value) override {
        log.push_back("co_core:" + std::to_string(ccd) + ":" + std::to_string(core) + ":" + std::to_string(value));
        return 0;
    }
    int toggleDynamicMem(bool enable) override { log.push_back(enable ? "dynmem_on" : "dynmem_off"); return 0; }
    int flushCacheX3d() override { ++flushCount; log.push_back("flush_x3d"); return 0; }
};

class CaptureSmbus final : public R8SmbusI2cTransport {
public:
    std::map<std::uint16_t, std::uint8_t> regs;
    unsigned writeCount = 0;

    static std::uint16_t key(std::uint8_t addr, std::uint8_t cmd) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(addr) << 8) | cmd);
    }
    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *) override { return R8BusProbeStatus::Hit; }
    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out, R8BusStatus *) override {
        const auto it = regs.find(key(addr, cmd));
        out = (it != regs.end()) ? it->second : 0u;
        return 0;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val, R8BusStatus *) override {
        regs[key(addr, cmd)] = val;
        ++writeCount;
        return 0;
    }
    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *) override { out = 0; return 0; }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *) override { return 0; }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t, std::uint8_t *, std::size_t, R8BusStatus *) override { return -ENOTSUP; }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t, const std::uint8_t *, std::size_t, R8BusStatus *) override { return -ENOTSUP; }
    int resetController() override { return 0; }
};

// 1. {"gpt", "r84-s03-strix-halo-pm", false}
void decodeR84S03StrixHaloPm(const Json &inputs, BoardPanelResult &result,
                             const std::map<std::string, std::string> *edits) {
    check(!edits || edits->empty(), "Read-only Strix Halo PM capture does not accept edits");
    result.panel = "AMD_PM_LOG/amd_am3";
    const R84S03Mode mode = readCaptureMode(inputs);
    const unsigned numCores = capture_json::uint(inputs.at("num_cores"), 256u);
    const std::uint32_t layoutVer = inputs.has("layout_version")
        ? capture_json::uint(inputs.at("layout_version"), 0xffffffffu) : 0u;
    const auto &words = inputs.at("pm_words");
    check(words.kind == Json::Object, "Expected pm_words object");

    CaptureLowLevelBus bus;
    for (const auto &kv : words.members) {
        std::uint32_t off = 0;
        check(parseStrictUint32(kv.first, 16, off), "Invalid PM byte offset");
        std::uint32_t bits = 0;
        if (kv.second.kind == Json::String) {
            bits = capture_json::word(kv.second);
        } else {
            const float f = static_cast<float>(readNum(kv.second));
            std::memcpy(&bits, &f, sizeof(float));
        }
        bus.mmio32[off] = bits;
    }

    R8StrixHaloPmSnapshot snap;
    const int rc = readStrixHaloPmTable(bus, 0u, numCores, mode, snap, layoutVer);
    check(rc == 0, "Failed to decode Strix Halo PM table");
    const R8AmdAm3View view = projectAmdAm3View(snap);

    result.fields.emplace_back("same_boot_verified", "Same-Boot Verified", "false", "false");
    result.fields.emplace_back("physical_unit_verified", "Physical Unit Verified", "false", "false");
    result.fields.emplace_back("version_stored", "PM Version Stored",
                               snap.versionStoredInCtor ? "true" : "false",
                               formatHexU32(snap.tableVersion));
    result.fields.emplace_back("am3_rail_count", "AM3 Dual-Rail Labels",
                               std::to_string(view.railLabels.size()),
                               view.railLabels.empty() ? "" : view.railLabels.front());
    result.fields.emplace_back("am3_throttle_count", "AM3 Throttle Cap",
                               std::to_string(view.throttleResidencies.size()),
                               std::to_string(view.throttleResidencies.size()));
    result.fields.emplace_back("percore_rows", "Per-Core Matrix",
                               std::to_string(snap.perCore.size()),
                               std::to_string(snap.perCore.size()) + "x" + std::to_string(numCores));
}

// 2. {"global", "r84-s03-cpufunctions-perfbias", true}
void decodeR84S03PerfBias(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *edits) {
    result.panel = "cpufunctions/PerfBias";
    const R84S03Mode mode = readCaptureMode(inputs);
    std::string presetName = readStrOpt(inputs, "preset", "AIDA");
    if (edits && edits->count("preset")) presetName = edits->at("preset");

    PerfBiasPreset preset = PerfBiasPreset::Defaults;
    if (presetName == "Defaults") preset = PerfBiasPreset::Defaults;
    else if (presetName == "AIDA") preset = PerfBiasPreset::Aida;
    else if (presetName == "7 Zip 8-Dimm") preset = PerfBiasPreset::SevenZip8Dimm;
    else if (presetName == "7 Zip 4-Dimm") preset = PerfBiasPreset::SevenZip4Dimm;
    else if (presetName == "Final Fantasy 14") preset = PerfBiasPreset::FinalFantasy14;
    else if (presetName == "Wukong") preset = PerfBiasPreset::Wukong;
    else if (presetName == "Cyberpunk") preset = PerfBiasPreset::Cyberpunk;
    else if (presetName == "GPU Pi") preset = PerfBiasPreset::GpuPi;
    else if (presetName == "GeekBench3") preset = PerfBiasPreset::GeekBench3;
    else if (presetName == "Cinebench Gentle") preset = PerfBiasPreset::CinebenchGentle;
    else if (presetName == "Cinebench Aggressive") preset = PerfBiasPreset::CinebenchAggressive;
    else if (presetName == "3DMark CPU") preset = PerfBiasPreset::ThreeDMarkCpu;
    else if (presetName == "Y Cruncher 2.5B 4-Dimm") preset = PerfBiasPreset::YCruncher25B4Dimm;
    else if (presetName == "Y Cruncher 2.5B 8-Dimm") preset = PerfBiasPreset::YCruncher25B8Dimm;
    else if (presetName == "Y Cruncher 1B 8-Dimm") preset = PerfBiasPreset::YCruncher1B8Dimm;
    else if (presetName == "Y Cruncher 1B 4-Dimm") preset = PerfBiasPreset::YCruncher1B4Dimm;
    else check(false, "Unknown Perf Bias preset");

    R8AmdPlatformContext ctx;
    ctx.logicalCpus = inputs.has("logical_cpus") ? capture_json::uint(inputs.at("logical_cpus"), 512u) : 2u;
    ctx.isStrixHalo = readBoolOpt(inputs, "is_strix_halo", false);
    ctx.isShimada = readBoolOpt(inputs, "is_shimada", false);
    ctx.isGranite = readBoolOpt(inputs, "is_granite", false);

    CaptureLowLevelBus bus;
    CaptureSmu smu;
    const CpuFunctionsStatus st = applyPerfBiasPreset(ctx, preset, bus, smu, mode);
    check(st.error == 0, "Perf Bias preset execution failed");

    result.fields.emplace_back("preset", "Perf Bias Preset", presetName, presetName);
    result.fields.emplace_back("msr_writes", "MSR Writes",
                               std::to_string(bus.msrWrites.size()),
                               std::to_string(bus.msrWrites.size()));
    result.fields.emplace_back("x3d_flushes", "X3D Cache Flushes",
                               std::to_string(smu.flushCount),
                               std::to_string(smu.flushCount));
}

// 3. {"global", "r84-s03-cpufunctions-mailbox", true}
void decodeR84S03Mailbox(const Json &inputs, BoardPanelResult &result,
                         const std::map<std::string, std::string> *edits) {
    result.panel = "cpufunctions/SMNMailbox";
    const R84S03Mode mode = readCaptureMode(inputs);
    const int subpanel = static_cast<int>(capture_json::uint(inputs.at("subpanel"), 3u));
    int comboIdx = static_cast<int>(capture_json::uint(inputs.at("combo_idx"), 255u));
    std::string cmdHex = readStrOpt(inputs, "cmd_hex", "");
    if (edits && edits->count("cmd_hex")) cmdHex = edits->at("cmd_hex");
    if (edits && edits->count("combo_idx")) {
        check(parseStrictSignedInt(edits->at("combo_idx"), comboIdx), "Invalid combo_idx edit");
    }
    const std::uint64_t arg = inputs.has("arg") ? capture_json::uint(inputs.at("arg"), 0xffffffffu) : 0u;
    const bool flag = readBoolOpt(inputs, "flag", false);
    const int ccd = inputs.has("ccd") ? static_cast<int>(capture_json::uint(inputs.at("ccd"), 15u)) : 0;
    const int ccx = inputs.has("ccx") ? static_cast<int>(capture_json::uint(inputs.at("ccx"), 15u)) : 0;
    const int core = inputs.has("core") ? static_cast<int>(capture_json::uint(inputs.at("core"), 15u)) : 0;

    CaptureSmu smu;
    if (inputs.has("smu_status")) {
        smu.nextStatus = static_cast<std::uint8_t>(capture_json::uint(inputs.at("smu_status"), 255u));
    }
    const CpuFunctionsStatus st = applySmnMailbox(subpanel, comboIdx, cmdHex, arg, flag,
                                                  ccd, ccx, core, smu, mode);
    check(st.error == 0 || !st.dialogBody.empty(), "Invalid SMN Mailbox request");

    result.fields.emplace_back("action", "Mailbox Dispatch",
                               st.appliedActions.empty() ? "" : st.appliedActions.front(),
                               st.dialogBody);
    result.fields.emplace_back("status_code", "SMU Status",
                               formatHexU8(smu.nextStatus),
                               formatAmdSmuFailureCode(smu.nextStatus));
}

// 4. {"global", "r84-s03-cpufunctions-smbus", true}
void decodeR84S03Smbus(const Json &inputs, BoardPanelResult &result,
                       const std::map<std::string, std::string> *edits) {
    result.panel = "cpufunctions/CPUSMB";
    const R84S03Mode mode = readCaptureMode(inputs);
    int portIdx = static_cast<int>(capture_json::uint(inputs.at("port"), 1u));
    std::uint32_t mv = inputs.has("dram_mv") ? capture_json::uint(inputs.at("dram_mv"), 5000u) : 1350u;
    if (edits && edits->count("dram_mv")) {
        check(parseStrictUint32(edits->at("dram_mv"), 10, mv), "Invalid dram_mv edit");
    }
    const int railKind = inputs.has("rail_kind") ? static_cast<int>(capture_json::uint(inputs.at("rail_kind"), 2u)) : 0;

    CaptureSmbus smb0;
    CaptureSmbus smb1;
    std::uint8_t val = inputs.has("byte_val")
        ? static_cast<std::uint8_t>(capture_json::uint(inputs.at("byte_val"), 255u)) : 0x5au;
    const CpuFunctionsStatus portSt = applyCpuSmbusPortOp(portIdx, true, 0x30u, 0x01u, val, smb0, smb1, mode);
    check(portSt.error == 0, "SMBus port op failed");
    const CpuFunctionsStatus dramSt = applyLegacyAsusDramMv(railKind, mv, smb0);
    check(dramSt.error == 0, "ASUS DRAM voltage op failed");

    const std::uint8_t enc = encodeAsusAmdDramVoltageMv(mv);
    result.fields.emplace_back("port", "FCH SMBus Port", std::to_string(portIdx),
                               portSt.appliedActions.front());
    result.fields.emplace_back("dram_encoded", "ASUS DRAM Encoded Byte",
                               formatHexU8(enc), dramSt.dialogBody);
}

// 5. {"global", "r84-s03-cpufunctions-hotkey", true}
void decodeR84S03Hotkey(const Json &inputs, BoardPanelResult &result,
                        const std::map<std::string, std::string> *edits) {
    result.panel = "cpufunctions/FreqHotkey";
    const R84S03Mode mode = readCaptureMode(inputs);
    int mhz = static_cast<int>(capture_json::uint(inputs.at("freq_mhz"), 10000u));
    if (edits && edits->count("freq_mhz")) {
        check(parseStrictSignedInt(edits->at("freq_mhz"), mhz), "Invalid freq_mhz edit");
    }
    CaptureSmu smu;
    const CpuFunctionsStatus st = triggerAmdHotkey(AmdHotkeyId::AltA, mhz, smu, mode);
    check(st.error == 0, "Hotkey dispatch rejected");

    result.fields.emplace_back("freq_applied", "Applied MHz",
                               std::to_string(smu.lastAllCoreMhz),
                               st.appliedActions.front());
    result.fields.emplace_back("quirk", "Linux No-Op Quirk",
                               st.legacyQuirkWitnessed ? "true" : "false",
                               st.legacyQuirkId);
}

// 6. {"global", "r84-s03-percore-cppc", true}
void decodeR84S03PercoreCppc(const Json &inputs, BoardPanelResult &result,
                             const std::map<std::string, std::string> *edits) {
    result.panel = "percore_cppc";
    const R84S03Mode mode = readCaptureMode(inputs);
    CaptureLowLevelBus bus;
    const std::uint32_t p0Lo = capture_json::word(inputs.at("msr_c0010064_lo"));
    const std::uint32_t cppcLo = capture_json::word(inputs.at("msr_c00102b3_lo"));
    bus.msrs[0xc0010064u] = p0Lo;
    bus.msrs[0xc00102b3u] = cppcLo;
    if (readBoolOpt(inputs, "is_zen5", false)) {
        CpuIdReply r1;
        r1.words[0] = 0x00b40f40u; // AMD Family 0x1A, Model 0x44
        bus.cpuidLeaves[0x00000001u] = r1;
    }

    PercoreCppcState st;
    const int rc = readPercoreCppc(0u, bus, mode, st);
    check(rc == 0, "Invalid percore_cppc MSR state");

    if (edits && edits->count("target_mhz")) {
        int target = 0;
        check(parseStrictSignedInt(edits->at("target_mhz"), target) && target > 0, "Invalid target_mhz");
        st.freqMhz = static_cast<std::uint32_t>(target);
        st.hasMaxPerf = true;
        check(writePercoreCppc(0u, st, bus, mode) == 0, "Failed to write percore_cppc");
        check(readPercoreCppc(0u, bus, mode, st) == 0, "Failed to re-read percore_cppc");
    }

    result.fields.emplace_back("p0_mhz", "PState0 MHz", std::to_string(st.p0FreqMhz), std::to_string(st.p0FreqMhz));
    result.fields.emplace_back("cppc_mhz", "CPPC Max MHz", std::to_string(st.freqMhz), std::to_string(st.freqMhz));
    result.fields.emplace_back("dfs9_bug", "DFS==9 Quirk",
                               st.dfsEq9BugWitnessed ? "true" : "false",
                               st.dfsEq9BugWitnessed ? "witnessed" : "fixed");
}

// 7. {"global", "r84-s03-clkstretch", false}
void decodeR84S03ClkStretch(const Json &inputs, BoardPanelResult &result,
                            const std::map<std::string, std::string> *edits) {
    check(!edits || edits->empty(), "Read-only clkstretch capture does not accept edits");
    result.panel = "clkstretch";
    const R84S03Mode mode = readCaptureMode(inputs);
    const auto &samples = inputs.at("samples");
    check(samples.kind == Json::Array, "Expected samples array");

    ClkStretchDetector det(mode);
    det.start();
    bool complete = false;
    for (std::size_t i = 0; i < samples.items.size(); ++i) {
        const auto &item = samples.items[i];
        check(item.kind == Json::Object, "Expected sample object");
        ClkStretchSample s;
        s.c0Pct = static_cast<float>(readNum(item.at("c0")));
        s.setGhz = static_cast<float>(readNum(item.at("set")));
        s.effGhz = static_cast<float>(readNum(item.at("eff")));
        complete = det.ingest(s);
    }

    result.fields.emplace_back("samples_collected", "Collected Samples",
                               std::to_string(det.sampleCount()),
                               complete ? "complete" : "sampling");
    result.fields.emplace_back("avg_stretch_mhz", "Average Stretch MHz",
                               formatDoubleFixed(det.averageStretchMhz(), 2),
                               formatDoubleFixed(det.averageStretchMhz(), 2) + " MHz");
}

// 8. {"global", "r84-s03-slip", true}
void decodeR84S03Slip(const Json &inputs, BoardPanelResult &result,
                      const std::map<std::string, std::string> *edits) {
    result.panel = "slip";
    const R84S03Mode mode = readCaptureMode(inputs);
    const auto &jLines = inputs.at("sav_lines");
    check(jLines.kind == Json::Array, "Expected sav_lines array");
    std::vector<std::string> lines;
    for (std::size_t i = 0; i < jLines.items.size(); ++i) {
        check(jLines.items[i].kind == Json::String, "Expected string line");
        lines.push_back(jLines.items[i].text);
    }

    SlipProfile prof;
    check(parseSlipProfileLines(lines, mode, prof) == 0, "Invalid slip .sav profile");
    prof.tempThresholdC = inputs.has("temp_threshold_c")
        ? static_cast<int>(capture_json::uint(inputs.at("temp_threshold_c"), 130u)) : 85;
    float loadPct = static_cast<float>(readNum(inputs.at("cpu_load_pct")));
    const float tempC = static_cast<float>(readNum(inputs.at("temp_c")));
    if (edits && edits->count("cpu_load_pct")) {
        int lv = 0;
        check(parseStrictSignedInt(edits->at("cpu_load_pct"), lv), "Invalid cpu_load_pct edit");
        loadPct = static_cast<float>(lv);
    }

    CaptureSmu smu;
    bool ocActive = false;
    bool stubHit = false;
    check(stepSlipGovernor(prof, loadPct, tempC, smu, mode, ocActive, &stubHit) == 0, "Slip step failed");

    result.fields.emplace_back("manual_mode", "Manual Voltage Mode",
                               prof.manualVoltageMode ? "true" : "false",
                               prof.legacy18LineBugWitnessed ? "18-line-bug" : "clean");
    result.fields.emplace_back("oc_active", "OC Active",
                               ocActive ? "true" : "false",
                               stubHit ? "linux-stub-0" : "injected-load");
}

// 9. {"global", "r84-s03-bycore", true}
void decodeR84S03ByCore(const Json &inputs, BoardPanelResult &result,
                        const std::map<std::string, std::string> *edits) {
    result.panel = "amd_bycore";
    std::string csv = readStrOpt(inputs, "core_rules_csv", "");
    if (edits && edits->count("core_rules_csv")) csv = edits->at("core_rules_csv");
    std::vector<ByCoreRuleRow> coreRules;
    check(parseByCoreCsv(csv, coreRules) == 0, "Invalid amd_bycore CSV");

    ByCoreTelemetry tele;
    tele.coreCount = inputs.has("core_count") ? capture_json::uint(inputs.at("core_count"), 16u) : 8u;
    if (inputs.has("ccx_count")) {
        tele.ccxCount = capture_json::uint(inputs.at("ccx_count"), 4u);
    }
    tele.packagePowerW = static_cast<float>(readNum(inputs.at("power_w")));
    const auto &c0Arr = inputs.at("core_c0");
    check(c0Arr.kind == Json::Array, "Expected core_c0 array");
    for (std::size_t i = 0; i < c0Arr.items.size(); ++i) {
        tele.coreC0Pct.push_back(static_cast<float>(readNum(c0Arr.items[i])));
    }

    CaptureSmu smu;
    std::string log;
    check(evaluateByCoreStep(coreRules, std::vector<ByCoreRuleRow>(), std::vector<ByCoreRuleRow>(),
                             tele, smu, log) == 0, "amd_bycore evaluation failed");

    result.fields.emplace_back("oc_active", "OC Enabled", smu.ocEnabled ? "true" : "false",
                               std::to_string(smu.lastOcVidMv) + " mV");
    result.fields.emplace_back("log", "Telemetry Log", log, log);
}

// 10. {"global", "r84-s03-xfr-sim", true}
void decodeR84S03XfrSim(const Json &inputs, BoardPanelResult &result,
                        const std::map<std::string, std::string> *edits) {
    result.panel = "xfr_sim";
    const R84S03Mode mode = readCaptureMode(inputs);
    float tempC = static_cast<float>(readNum(inputs.at("temp_c")));
    if (edits && edits->count("temp_c")) {
        int tv = 0;
        check(parseStrictSignedInt(edits->at("temp_c"), tv), "Invalid temp_c edit");
        tempC = static_cast<float>(tv);
    }

    XfrSimState st;
    st.ocEnabled = true;
    st.xfrLoopConnected = true;
    st.xfrLoop2Connected = true;
    CaptureSmu smu;
    check(stepXfrTempGuard(tempC, st, smu) == 0, "xfr_sim temp_guard failed");

    std::vector<double> feats;
    const auto &fArr = inputs.at("vid_features");
    check(fArr.kind == Json::Array, "Expected vid_features array");
    for (std::size_t i = 0; i < fArr.items.size(); ++i) {
        feats.push_back(readNum(fArr.items[i]));
    }
    const bool gt8 = readBoolOpt(inputs, "gt8_cores", true);
    bool empiricalUnverified = false;
    const double vid = evaluateXfrVidModel(feats, gt8, empiricalUnverified);
    closeXfrSim(st, mode, &smu);

    result.fields.emplace_back("thermal_tripped", "Thermal Guard Tripped",
                               st.thermalTripped ? "true" : "false",
                               st.thermalTripped ? "fallback-3600MHz-1280mV" : "ok");
    result.fields.emplace_back("vid_v", "Predicted VID (Unverified)",
                               formatDoubleFixed(vid, 4),
                               empiricalUnverified ? "empirical_model_unverified=true" : "invalid");
    result.fields.emplace_back("xfrloop2_connected", "xfrloop2 After Close",
                               st.xfrLoop2Connected ? "true" : "false",
                               st.legacyLoop2LeakWitnessed ? "leaked" : "disconnected");
}

// 11. {"global", "r84-s03-amdvf", true}
void decodeR84S03AmdVf(const Json &inputs, BoardPanelResult &result,
                       const std::map<std::string, std::string> *edits) {
    result.panel = "amdvf";
    const R84S03Mode mode = readCaptureMode(inputs);
    const std::uint32_t msrLo = capture_json::word(inputs.at("msr_c0010293_lo"));
    const std::uint32_t msrHi = inputs.has("msr_c0010293_hi")
        ? capture_json::word(inputs.at("msr_c0010293_hi")) : 0u;
    const std::uint64_t rawMsr = (static_cast<std::uint64_t>(msrHi) << 32) | msrLo;
    const bool isZen5 = readBoolOpt(inputs, "is_zen5", false);
    AmdVfCoreSample sample;
    check(decodeAmdMsrC0010293(rawMsr, sample, isZen5) == 0,
          isZen5 ? "Invalid MSR 0xC0010293 (fid12==0)" : "Invalid MSR 0xC0010293 (did==0)");

    double elapsed = readNum(inputs.at("elapsed_sec"));
    if (edits && edits->count("elapsed_sec")) {
        check(parseStrictDecimalDouble(edits->at("elapsed_sec"), elapsed), "Invalid elapsed_sec edit");
    }
    const double score = computeAllRoundPerfStepScore(elapsed);

    AmdVfWorkerPool pool;
    const unsigned nWorkers = inputs.has("worker_count")
        ? capture_json::uint(inputs.at("worker_count"), 64u) : 4u;
    for (unsigned i = 0; i < nWorkers; ++i) {
        AmdVfWorkerRecord rec;
        rec.kind = AmdVfWorkerKind::WorkingThread;
        rec.running = true;
        pool.workers.push_back(rec);
    }
    shutdownAmdVfWorkers(pool, mode);

    result.fields.emplace_back("msr_freq_mhz", "MSR 0xC0010293 Freq",
                               std::to_string(sample.freqMhz), std::to_string(sample.freqMhz) + " MHz");
    result.fields.emplace_back("msr_vid_mv", "SVI3 VID",
                               std::to_string(sample.vidMv), std::to_string(sample.vidMv) + " mV");
    result.fields.emplace_back("perf_score", "All-Round Perf Score",
                               formatDoubleFixed(score, 3), formatDoubleFixed(score, 3));
    result.fields.emplace_back("leaked_workers", "Leaked Workers On Close",
                               std::to_string(pool.leakedWorkerCount),
                               std::to_string(pool.selfDeleteLaterCount) + " self-deleteLater");
}

} // namespace

PanelActionTable r84S03Actions() {
    static const PanelAction kActions[] = {
        {"gpt",    "r84-s03-strix-halo-pm",         false, decodeR84S03StrixHaloPm},
        {"global", "r84-s03-cpufunctions-perfbias", true,  decodeR84S03PerfBias},
        {"global", "r84-s03-cpufunctions-mailbox",  true,  decodeR84S03Mailbox},
        {"global", "r84-s03-cpufunctions-smbus",    true,  decodeR84S03Smbus},
        {"global", "r84-s03-cpufunctions-hotkey",   true,  decodeR84S03Hotkey},
        {"global", "r84-s03-percore-cppc",          true,  decodeR84S03PercoreCppc},
        {"global", "r84-s03-clkstretch",            false, decodeR84S03ClkStretch},
        {"global", "r84-s03-slip",                  true,  decodeR84S03Slip},
        {"global", "r84-s03-bycore",                true,  decodeR84S03ByCore},
        {"global", "r84-s03-xfr-sim",               true,  decodeR84S03XfrSim},
        {"global", "r84-s03-amdvf",                 true,  decodeR84S03AmdVf}
    };
    return PanelActionTable{kActions, sizeof(kActions) / sizeof(kActions[0])};
}

} } // namespace octool::core
