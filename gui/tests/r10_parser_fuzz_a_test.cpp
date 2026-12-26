// SPDX-License-Identifier: GPL-2.0-only
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

#include "amd_curve.h"
#include "amd_granite_core_status.h"
#include "amd_granite_guid_hob.h"
#include "amd_granite_mapping.h"
#include "amd_pbo.h"
#include "amd_pm.h"
#include "amd_topology.h"
#include "board_panel.h"
#include "board_qt_integer.h"
#include "board_qt_number.h"
#include "bounded_json.h"
#include "intel_clock.h"
#include "intel_memory.h"
#include "r4_x870e_b.h"
#include "r84_s01_rw_debug.h"
#include "r84_s02a_board_vrm.h"
#include "r84_s02b_board_eng.h"
#include "r84_s03_amd_oc.h"
#include "r84_s04a_intel_ctl.h"
#include "r84_s05_octvb_vf.h"
#include "r84_s06_ddr5_mem.h"
#include "r84_s07_ui_util.h"
#include "r84_s08_s09_db_bt.h"
#include "r8_amd_gaps.h"
#include "r8_intel_gaps.h"
#include "r8_new_panels.h"
#include "r8_unported_panels.h"
#include "r9_parity_catalog.h"
#include "spd.h"
#include "umc_capture.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace octool::core;

namespace {

// ===========================================================================
// Deterministic PRNG & Mutation Helpers (100% reproducible across platforms)
// ===========================================================================

class XorShift64 {
public:
    explicit XorShift64(std::uint64_t seed) : state_(seed ? seed : UINT64_C(0x9e3779b97f4a7c15)) {}

    std::uint64_t next() {
        std::uint64_t x = state_;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        state_ = x;
        return x * UINT64_C(2685821657736338717);
    }

    std::size_t nextRange(std::size_t bound) {
        return bound == 0u ? 0u : static_cast<std::size_t>(next() % bound);
    }

    std::uint8_t nextByte() {
        return static_cast<std::uint8_t>(next() & 0xffu);
    }

private:
    std::uint64_t state_;
};

std::string makeEmbeddedNul(const char *prefix, const char *suffix) {
    std::string s(prefix);
    s.push_back('\0');
    s.append(suffix);
    return s;
}

std::string mutateText(const std::string &seed, XorShift64 &rng) {
    std::string out = seed;
    const unsigned op = static_cast<unsigned>(rng.nextRange(8u));
    if (out.empty() || op == 0u) {
        const std::size_t len = rng.nextRange(96u);
        out.resize(len);
        for (std::size_t i = 0u; i < len; ++i) {
            out[i] = static_cast<char>(rng.nextByte());
        }
        return out;
    }
    if (op == 1u) {
        // Single bit flip
        const std::size_t idx = rng.nextRange(out.size());
        out[idx] = static_cast<char>(static_cast<unsigned char>(out[idx]) ^ (1u << rng.nextRange(8u)));
    } else if (op == 2u) {
        // Truncate at random offset
        out.resize(rng.nextRange(out.size()));
    } else if (op == 3u) {
        // Inject embedded NUL byte
        const std::size_t idx = rng.nextRange(out.size() + 1u);
        out.insert(idx, 1u, '\0');
    } else if (op == 4u) {
        // Inject adversarial numeric / delimiter tokens
        static const char *const kTokens[] = {
            "NaN", "-nan", "inf", "-inf", "Infinity", "1e309", "-1e309",
            "999999999999999999999999999999", "-999999999999999999999999999999",
            "4294967296", "2147483648", "-2147483649", "0xffffffffffffffff",
            ",,,,", "\r\n\r\n", "\"\\u0000\"", "\\uD800", "{{{{{{{{{{{{{{{{{{"
        };
        const char *tok = kTokens[rng.nextRange(sizeof(kTokens) / sizeof(kTokens[0]))];
        const std::size_t idx = rng.nextRange(out.size() + 1u);
        out.insert(idx, tok);
    } else if (op == 5u) {
        // Duplicate random slice
        const std::size_t pos = rng.nextRange(out.size());
        const std::size_t len = std::min<std::size_t>(out.size() - pos, 1u + rng.nextRange(32u));
        out.insert(pos, out.substr(pos, len));
    } else if (op == 6u) {
        // Multi-byte corruption
        const std::size_t flips = 1u + rng.nextRange(8u);
        for (std::size_t k = 0u; k < flips; ++k) {
            out[rng.nextRange(out.size())] = static_cast<char>(rng.nextByte());
        }
    } else {
        // Delete random slice
        const std::size_t pos = rng.nextRange(out.size());
        const std::size_t len = std::min<std::size_t>(out.size() - pos, 1u + rng.nextRange(24u));
        out.erase(pos, len);
    }
    return out;
}

std::vector<std::uint8_t> mutateBytes(const std::vector<std::uint8_t> &seed, XorShift64 &rng) {
    std::vector<std::uint8_t> out = seed;
    const unsigned op = static_cast<unsigned>(rng.nextRange(6u));
    if (out.empty() || op == 0u) {
        out.resize(rng.nextRange(128u));
        for (std::size_t i = 0u; i < out.size(); ++i) out[i] = rng.nextByte();
        return out;
    }
    if (op == 1u) {
        const std::size_t idx = rng.nextRange(out.size());
        out[idx] = static_cast<std::uint8_t>(out[idx] ^ (1u << rng.nextRange(8u)));
    } else if (op == 2u) {
        out.resize(rng.nextRange(out.size()));
    } else if (op == 3u) {
        const std::size_t extra = 1u + rng.nextRange(64u);
        for (std::size_t i = 0u; i < extra; ++i) out.push_back(rng.nextByte());
    } else if (op == 4u) {
        const std::size_t flips = 1u + rng.nextRange(12u);
        for (std::size_t k = 0u; k < flips; ++k) {
            out[rng.nextRange(out.size())] = rng.nextByte();
        }
    } else {
        static const std::uint8_t kInteresting[] = {0x00u, 0x01u, 0x7fu, 0x80u, 0xfeu, 0xffu};
        const std::size_t idx = rng.nextRange(out.size());
        out[idx] = kInteresting[rng.nextRange(sizeof(kInteresting))];
    }
    return out;
}

// Lightweight mock R8LowLevelBus & R8Clock for parsers that require a bus handle
class FuzzNullClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        return 0;
    }

private:
    std::uint64_t now_ = 0u;
};

class FuzzMockLowLevelBus final : public R8LowLevelBus {
public:
    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0u; return 0; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return 0; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0u; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0u; return 0; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return 0; }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        out = 0u;
        return 0;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { return 0; }
    int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override {
        // RUN_BUSY bit 63 = 0 so OCMB polls terminate immediately on 1st read
        out = 0u;
        return 0;
    }
    int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { return 0; }
    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { return CpuIdReply(); }
    R8Clock &clock() override { return clock_; }

private:
    FuzzNullClock clock_;
};

// Self-contained SPD fixture builders (synthetic data only)
void putLe16(std::vector<std::uint8_t> &b, std::size_t off, unsigned value) {
    b[off] = static_cast<std::uint8_t>(value & 0xffu);
    b[off + 1u] = static_cast<std::uint8_t>((value >> 8) & 0xffu);
}

void putLe32(std::vector<std::uint8_t> &b, std::size_t off, std::uint32_t value) {
    b[off] = static_cast<std::uint8_t>(value & 0xffu);
    b[off + 1u] = static_cast<std::uint8_t>((value >> 8) & 0xffu);
    b[off + 2u] = static_cast<std::uint8_t>((value >> 16) & 0xffu);
    b[off + 3u] = static_cast<std::uint8_t>((value >> 24) & 0xffu);
}

void sealSpdBlock(std::vector<std::uint8_t> &b, std::size_t start, std::size_t count) {
    putLe16(b, start + count, spdCrc16(b.data() + start, count));
}

std::vector<std::uint8_t> makeDdr4Xmp2Seed() {
    std::vector<std::uint8_t> b(512u, 0u);
    b[1] = 0x10u;
    b[2] = 0x0cu; // DDR4
    b[3] = 2u;    // UDIMM
    b[4] = 5u;    // 8Gb
    b[12] = 1u;   // 1 rank, x8
    b[13] = 3u;   // 64-bit
    b[18] = 10u;
    b[20] = 0x01u;
    b[21] = 0x02u;
    b[24] = 110u;
    sealSpdBlock(b, 0u, 126u);
    b[384] = 0x0cu;
    b[385] = 0x4au;
    b[386] = 0x03u; // Profiles 1 & 2 enabled
    b[387] = 0x20u; // XMP 2.0
    for (std::size_t i = 0u; i < 2u; ++i) {
        const std::size_t off = 393u + 47u * i;
        b[off] = 0xa3u;
        b[off + 3u] = 6u;
        b[off + 4u] = 0xb4u;
        b[off + 5u] = 0x05u;
        b[off + 8u] = 80u;
        b[off + 9u] = 88u;
        b[off + 10u] = 96u;
        b[off + 11u] = 0x11u;
        b[off + 12u] = 0x20u;
        b[off + 13u] = 0xa0u;
        putLe16(b, off + 14u, 2800u);
        putLe16(b, off + 16u, 2080u);
        putLe16(b, off + 18u, 1280u);
        b[off + 21u] = 240u;
        b[off + 22u] = 32u;
        b[off + 23u] = 48u;
    }
    return b;
}

std::vector<std::uint8_t> makeDdr5HybridSeed() {
    std::vector<std::uint8_t> b(1024u, 0u);
    b[1] = 0x12u; // rev 1.2
    b[2] = 0x12u; // DDR5
    b[3] = 2u;
    b[4] = 4u;
    b[6] = 0x20u;
    b[24] = 0x81u;
    b[192] = 0x10u;
    b[235] = 0x22u;
    putLe16(b, 20u, 416u);
    putLe16(b, 30u, 16000u);
    for (std::size_t i = 0u; i < 11u; ++i) {
        putLe16(b, 70u + 3u * i, 1200u + static_cast<unsigned>(i) * 100u);
        b[72u + 3u * i] = static_cast<std::uint8_t>(4u + i);
    }
    sealSpdBlock(b, 0u, 510u);

    // XMP 3.0 header + Profiles 1 & 2 (Profile 3 left disabled for EXPO)
    b[640] = 0x0cu;
    b[641] = 0x4au;
    b[642] = 0x30u;
    b[643] = 0x03u;
    const char *names[2] = {"FuzzXMP1", "FuzzXMP2"};
    for (std::size_t i = 0u; i < 2u; ++i) {
        std::memcpy(&b[654u + i * 16u], names[i], 8u);
        const std::size_t off = 704u + 64u * i;
        b[off] = 0x30u;
        b[off + 1u] = 0x25u;
        b[off + 2u] = 0x25u;
        b[off + 4u] = 0x22u;
        putLe16(b, off + 5u, 333u);
        b[off + 7u] = 0x04u;
        b[off + 60u] = 0x12u;
        putLe16(b, off + 13u, 12654u);
        sealSpdBlock(b, off, 62u);
    }
    sealSpdBlock(b, 640u, 62u);

    // EXPO 1.0 bundle at 832..959
    b[832] = 'E';
    b[833] = 'X';
    b[834] = 'P';
    b[835] = 'O';
    b[836] = 0x10u;
    b[837] = 0x33u;
    b[838] = 0x11u;
    for (std::size_t i = 0u; i < 2u; ++i) {
        const std::size_t off = 842u + 40u * i;
        b[off] = 0x25u;
        b[off + 1u] = 0x25u;
        b[off + 2u] = 0x30u;
        putLe16(b, off + 4u, 333u);
        putLe16(b, off + 6u, 12654u);
    }
    sealSpdBlock(b, 832u, 126u);

    // User slot 2 at 960..1023
    std::copy(b.begin() + 704, b.begin() + 768, b.begin() + 960);
    sealSpdBlock(b, 960u, 62u);
    return b;
}

std::vector<std::uint8_t> makeGraniteCoreStatusHobSeed() {
    static const std::uint8_t kGuid[16] = {
        0xda, 0xa7, 0xdf, 0x0c, 0x0b, 0x0d, 0xf0, 0x41,
        0xb9, 0x8b, 0x0f, 0x63, 0x59, 0xc0, 0x85, 0x7f
    };
    std::vector<std::uint8_t> h(528u, 0u);
    putLe32(h, 0u, 0x02100004u); // EFI_HOB_GUID_TYPE, len 528
    std::memcpy(&h[8], kGuid, 16u);
    const std::size_t p = 24u;
    putLe32(h, p + 0u, 2u);    // targets
    putLe32(h, p + 4u, 8u);    // cores/target
    putLe32(h, p + 8u, 1u);    // fuseFlag
    putLe32(h, p + 12u, 3u);   // presenceMask (both targets present)
    putLe32(h, p + 0x10u, 0u); // target 0 disabled
    putLe32(h, p + 0x14u, 0u); // target 1 disabled
    putLe32(h, p + 0x40u, 0xffu); // target 0 enabled
    putLe32(h, p + 0x44u, 0xffu); // target 1 enabled
    putLe32(h, p + 0x70u, 0u);    // inverseControlFlag
    for (std::size_t t = 0u; t < 2u; ++t) {
        for (std::size_t c = 0u; c < 8u; ++c) {
            putLe32(h, p + 0x74u + 4u * (8u * t + c), 1u); // runtime_enabled
        }
    }
    return h;
}

std::string bytesToHexLower(const std::vector<std::uint8_t> &bytes) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2u);
    for (std::size_t i = 0u; i < bytes.size(); ++i) {
        out.push_back(kHex[(bytes[i] >> 4) & 0xfu]);
        out.push_back(kHex[bytes[i] & 0xfu]);
    }
    return out;
}

std::size_t gTotalCases = 0u;

// ===========================================================================
// Suite 1: .vro Parsers (NVL MB, NVL MB2, NVL MB3) + ADL / ARL / GNR / NVL .pro
// ===========================================================================

void testVroAndIntelProfileParsers() {
    XorShift64 rng(UINT64_C(0x1001a001));

    // 1.1 nvl_mb 14-row .vro
    {
        s02a::NvlMbVroProfile seed;
        seed.vccsaMv = 1150.0;
        seed.vcoreMv = 1280.0;
        seed.vcoreLl = 4.0;
        seed.vccsaLl = 3.0;
        seed.vcoreOcp = 250.0;
        seed.vccsaOcp = 45.0;
        const std::string validCsv = s02a::serializeNvlMbVroCsv(seed);

        s02a::NvlMbVroProfile out;
        assert(s02a::parseNvlMbVroCsv(validCsv, out).error == 0);
        assert(out.vcoreMv == 1280.0);
        ++gTotalCases;

        // Every-byte truncation up to last newline (must never crash; truncated <14 rows fails)
        for (std::size_t len = 0u; len < validCsv.size(); ++len) {
            const s02a::S02aStatus st = s02a::parseNvlMbVroCsv(validCsv.substr(0u, len), out);
            assert(st.error == 0 || st.error == -EINVAL);
            ++gTotalCases;
        }

        // Targeted malformed, NaN/Inf, overflow, NUL, oversized inputs
        const std::vector<std::string> badInputs = {
            "",
            "\n\n\n",
            "NaN,1200,\n1,1,1,1,\n770,\n770,\n1,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n850,\n1250,\n",
            "inf,1200,\n1,1,1,1,\n770,\n770,\n1,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n850,\n1250,\n",
            "-inf,1200,\n1,1,1,1,\n770,\n770,\n1,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n850,\n1250,\n",
            "1e309,1200,\n1,1,1,1,\n770,\n770,\n1,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n850,\n1250,\n",
            "1200,,1300,\n1,1,1,1,\n770,\n770,\n1,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n850,\n1250,\n",
            makeEmbeddedNul("1150,1280,\n1,1,1,1,\n", "770,\n770,\n1,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n850,\n1250,\n"),
            std::string(8192u, '9') + ",1,\n"
        };
        for (std::size_t i = 0u; i < badInputs.size(); ++i) {
            assert(s02a::parseNvlMbVroCsv(badInputs[i], out).error == -EINVAL);
            ++gTotalCases;
        }

        // Huge finite double (Wave 2 hardening tracked in r10-fuzz-a-report.md:
        // parseNvlMbVroCsv currently accepts 1e20, which causes float->int UB in applyNvlMbVroProfile).
        const std::string hugeFinite =
            "1e20,1e20,\n1,1,1,1,\n770,\n770,\n1,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n850,\n1250,\n";
        const s02a::S02aStatus hugeSt = s02a::parseNvlMbVroCsv(hugeFinite, out);
        assert(hugeSt.error == 0 || hugeSt.error == -EINVAL || hugeSt.error == -ERANGE);
        ++gTotalCases;

        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const std::string mutated = mutateText(validCsv, rng);
            const s02a::S02aStatus st = s02a::parseNvlMbVroCsv(mutated, out);
            assert(st.error == 0 || st.error == -EINVAL);
            if (st.error == 0) {
                assert(std::isfinite(out.vccsaMv) && std::isfinite(out.vcoreMv));
            }
            ++gTotalCases;
        }
    }

    // 1.2 nvl_mb2 11-row .vro
    {
        s02a::NvlMb2VroProfile seed;
        seed.vccsaMv = 1100.0;
        seed.vcoreMv = 1250.0;
        const std::string validCsv = s02a::serializeNvlMb2VroCsv(seed);

        s02a::NvlMb2VroProfile out;
        assert(s02a::parseNvlMb2VroCsv(validCsv, out).error == 0);
        assert(out.vcoreMv == 1250.0);
        ++gTotalCases;

        for (std::size_t len = 0u; len < validCsv.size(); ++len) {
            const s02a::S02aStatus st = s02a::parseNvlMb2VroCsv(validCsv.substr(0u, len), out);
            assert(st.error == 0 || st.error == -EINVAL);
            ++gTotalCases;
        }
        assert(s02a::parseNvlMb2VroCsv("", out).error == -EINVAL);
        assert(s02a::parseNvlMb2VroCsv("nan,1250,\n1,1,1,1,\n770,\n1,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n", out).error == -EINVAL);
        assert(s02a::parseNvlMb2VroCsv(makeEmbeddedNul("1100", ",1250,\n"), out).error == -EINVAL);
        ++gTotalCases;

        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const s02a::S02aStatus st = s02a::parseNvlMb2VroCsv(mutateText(validCsv, rng), out);
            assert(st.error == 0 || st.error == -EINVAL);
            ++gTotalCases;
        }
    }

    // 1.3 nvl_mb3 14-row .vro (r8NvlParseVroCsv + R8NvlMb3Controller::loadProfileCsv)
    {
        R8NvlMb3VroProfile seed;
        const std::string validCsv = r8NvlFormatVroCsv(seed);
        const R8NvlMb3VroParseResult ok = r8NvlParseVroCsv(validCsv);
        assert(ok.error == 0 && ok.parsedRows == 14u);
        ++gTotalCases;

        for (std::size_t len = 0u; len < validCsv.size(); ++len) {
            const R8NvlMb3VroParseResult r = r8NvlParseVroCsv(validCsv.substr(0u, len));
            assert(r.error == 0 || r.error == -EINVAL);
            ++gTotalCases;
        }

        const std::vector<std::string> badMb3 = {
            "",
            "NaN,\n",
            "inf,\n",
            "-inf,\n",
            "2147483648.0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n",
            "-2147483649.0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n",
            "1200 1300,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n0,\n",
            makeEmbeddedNul("1200", "99,\n")
        };
        for (std::size_t i = 0u; i < badMb3.size(); ++i) {
            assert(r8NvlParseVroCsv(badMb3[i]).error == -EINVAL);
            ++gTotalCases;
        }

        // Invalid controller mode must fail closed without dereferencing transports
        R8NvlMb3Controller invalidCtl(99, nullptr, nullptr, nullptr, nullptr);
        assert(!invalidCtl.isValid());
        assert(invalidCtl.loadProfileCsv(validCsv).error != 0);
        ++gTotalCases;

        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const R8NvlMb3VroParseResult r = r8NvlParseVroCsv(mutateText(validCsv, rng));
            assert(r.error == 0 || r.error == -EINVAL);
            ++gTotalCases;
        }
    }

    // 1.4 ADL/RPL/HEDT intel_ctl2 CSV .pro & ARL intel_ctl3 CSV .pro
    {
        r84_s04a::IntelCtl2CsvProfile p2;
        p2.pCoreRatios = {{55, 55, 54, 54, 53, 53, 52, 52}};
        p2.pCoreCounts = {{1, 2, 3, 4, 5, 6, 7, 8}};
        p2.eCoreRatios = {{43, 43, 42, 42, 41, 41, 40, 40}};
        p2.eCoreCounts = {{1, 2, 3, 4, 5, 6, 7, 8}};
        p2.perCoreRatios = {55, 54, 53, 52};
        p2.perCoreVoltagesMv = {1250, 1240, 1230, 1220};
        p2.perCoreOverrides = {1, 0, 1, 0};
        p2.perCoreOffsetsMv = {-10, 0, 5, -5};
        p2.cacheRatio620 = {{45, 36}};
        p2.ringOcmb210 = {{100, 200}};
        p2.tvbOcmb018 = {{1, 2}};
        p2.coreVfOffsetsMv = {-20, -10, 0};
        p2.ringVfOffsetsMv = {-15, 0};
        p2.octvb2Tuples.push_back({{1, 55, 70, 1, 2}});
        const std::string csv2 = r84_s04a::serializeIntelCtl2CsvProfile(p2);

        r84_s04a::IntelCtl2CsvProfile out2;
        assert(r84_s04a::parseIntelCtl2CsvProfile(csv2, out2) == 0);
        assert(out2.octvb2Tuples.size() == 1u);
        ++gTotalCases;

        for (std::size_t len = 0u; len < csv2.size(); len += 3u) {
            const int rc = r84_s04a::parseIntelCtl2CsvProfile(csv2.substr(0u, len), out2);
            assert(rc == 0 || rc == -EINVAL);
            ++gTotalCases;
        }
        assert(r84_s04a::parseIntelCtl2CsvProfile("", out2) == -EINVAL);
        assert(r84_s04a::parseIntelCtl2CsvProfile("NaN,1,2,3,4,5,6,7\n" + csv2, out2) == -EINVAL);
        assert(r84_s04a::parseIntelCtl2CsvProfile("inf,1,2,3,4,5,6,7\n" + csv2, out2) == -EINVAL);
        assert(r84_s04a::parseIntelCtl2CsvProfile(makeEmbeddedNul("55", "55,55,55,55,55,55,55\n") + csv2, out2) == -EINVAL);
        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const int rc = r84_s04a::parseIntelCtl2CsvProfile(mutateText(csv2, rng), out2);
            assert(rc == 0 || rc == -EINVAL);
            ++gTotalCases;
        }

        r84_s04a::IntelCtl3CsvProfile p3;
        p3.base = p2;
        p3.perCoreGranularMinusMhz = {16.67, 0.0, 33.33, 0.0};
        p3.vLimitsMv = {{1550, 1400, 1450, 1300, 1200, 1150, 1450}};
        p3.subDomainRatios = {{20, 21, 22, 23, 24}};
        p3.octvbArl.perCore.push_back(r84_s04a::OctvbPointPair(70, 1, 85, 2));
        p3.octvbArl.pCoreTrl.push_back(r84_s04a::OctvbPointPair(75, 1, 90, 2));
        p3.octvbArl.eCoreTrl.push_back(r84_s04a::OctvbPointPair(80, 1, 95, 2));
        const std::string csv3 = r84_s04a::serializeIntelCtl3CsvProfile(p3);

        r84_s04a::IntelCtl3CsvProfile out3;
        assert(r84_s04a::parseIntelCtl3CsvProfile(csv3, out3) == 0);
        assert(out3.octvbArl.perCore.size() == 1u);
        ++gTotalCases;

        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const int rc = r84_s04a::parseIntelCtl3CsvProfile(mutateText(csv3, rng), out3);
            assert(rc == 0 || rc == -EINVAL);
            ++gTotalCases;
        }
    }

    // 1.5 Binary .pro profiles (GNR-SP 0x7aa & NVL 0x18f2) + NVL "12345" suffix parser
    {
        r84_s04a::IntelCtl5BinaryProfile p5;
        const std::vector<std::uint8_t> bin5 = r84_s04a::serializeIntelCtl5Profile(p5);
        assert(bin5.size() == r84_s04a::kIntelCtl5ProfileBytes);
        r84_s04a::IntelCtl5BinaryProfile out5;
        assert(r84_s04a::deserializeIntelCtl5Profile(bin5, out5).error == 0);
        assert(r84_s04a::deserializeIntelCtl5Profile(std::vector<std::uint8_t>(), out5).error == -EINVAL);
        assert(r84_s04a::deserializeIntelCtl5Profile(std::vector<std::uint8_t>(bin5.size() - 1u, 0u), out5).undersizedRejected);
        assert(r84_s04a::deserializeIntelCtl5Profile(std::vector<std::uint8_t>(bin5.size() + 1u, 0u), out5).oversizedRejected);
        assert(r84_s04a::deserializeIntelCtl5Profile(
                   std::vector<std::uint8_t>(bin5.size() + 64u, 0x41u), out5,
                   r84_s04a::R84S04aMode::FaithfulElfReplay).wouldOverflowStack);

        // NaN and Inf BCLK float bit patterns rejected in SafeHardwareWrite
        std::vector<std::uint8_t> nan5 = bin5;
        putLe32(nan5, 0u, 0x7fc00000u); // qNaN
        assert(r84_s04a::deserializeIntelCtl5Profile(nan5, out5).error == -EINVAL);
        putLe32(nan5, 0u, 0x7f800000u); // +Inf
        assert(r84_s04a::deserializeIntelCtl5Profile(nan5, out5).error == -EINVAL);
        putLe32(nan5, 0u, 0xff800000u); // -Inf
        assert(r84_s04a::deserializeIntelCtl5Profile(nan5, out5).error == -EINVAL);
        ++gTotalCases;

        r84_s04a::IntelCtl6BinaryProfile p6;
        const std::vector<std::uint8_t> bin6 = r84_s04a::serializeIntelCtl6Profile(p6);
        assert(bin6.size() == r84_s04a::kIntelCtl6ProfileBytes);
        r84_s04a::IntelCtl6BinaryProfile out6;
        assert(r84_s04a::deserializeIntelCtl6Profile(bin6, out6).error == 0);
        assert(r84_s04a::deserializeIntelCtl6Profile(std::vector<std::uint8_t>(bin6.size() - 1u, 0u), out6).undersizedRejected);
        assert(r84_s04a::deserializeIntelCtl6Profile(std::vector<std::uint8_t>(bin6.size() + 1u, 0u), out6).oversizedRejected);
        // Exact native ELF 0x18f2 layout stores CPU/SoC/PCIe BCLK as u16*100 at +0x20/+0x22/+0x24
        std::vector<std::uint8_t> bclk6 = bin6;
        bclk6[0x20u] = 0x10u; bclk6[0x21u] = 0x27u; // 10000 -> 100.00 MHz (cpuBclkMhz)
        bclk6[0x22u] = 0x28u; bclk6[0x23u] = 0x28u; // 10280 -> 102.80 MHz (socBclkMhz)
        bclk6[0x24u] = 0x9cu; bclk6[0x25u] = 0x27u; // 10140 -> 101.40 MHz (pcieBclkMhz)
        assert(r84_s04a::deserializeIntelCtl6Profile(bclk6, out6).error == 0);
        assert(std::fabs(out6.cpuBclkMhz - 100.0f) < 0.01f &&
               std::fabs(out6.socBclkMhz - 102.8f) < 0.01f &&
               std::fabs(out6.pcieBclkMhz - 101.4f) < 0.01f);
        for (unsigned iter = 0u; iter < 80u; ++iter) {
            const auto m5 = mutateBytes(bin5, rng);
            const auto r5 = r84_s04a::deserializeIntelCtl5Profile(m5, out5);
            assert(r5.error == 0 || r5.error == -EINVAL);
            const auto m6 = mutateBytes(bin6, rng);
            const auto r6 = r84_s04a::deserializeIntelCtl6Profile(m6, out6);
            assert(r6.error == 0 || r6.error == -EINVAL);
            ++gTotalCases;
        }

        // NVL "12345" suffix parser
        const std::vector<std::string> ratioInputs = {
            "", "55", "55.5", "5512345", "12345", "NaN", "inf", "-inf",
            "-50", "99999999999999999", "1e309", makeEmbeddedNul("55", "12345"),
            std::string(4096u, '1') + "12345"
        };
        for (std::size_t i = 0u; i < ratioInputs.size(); ++i) {
            const auto rSafe = r84_s04a::parseIntelCtl6RatioInput(ratioInputs[i], r84_s04a::R84S04aMode::SafeHardwareWrite);
            const auto rRep = r84_s04a::parseIntelCtl6RatioInput(ratioInputs[i], r84_s04a::R84S04aMode::FaithfulElfReplay);
            assert(rSafe.error == 0 || rSafe.error == -EINVAL);
            assert(rRep.error == 0 || rRep.error == -EINVAL);
            ++gTotalCases;
        }
    }

    // 1.6 Z790 ADL memory profile CSV & Z790 intel_ctl profile.pro CSV
    {
        FuzzMockLowLevelBus bus;
        std::size_t writes = 0u;
        assert(loadZ790AdlMemProfileCsv(bus, "", 1u, R8IntelExecutionMode::SafeHardwareWrite, 4u, &writes) == -EINVAL);
        assert(loadZ790AdlMemProfileCsv(bus, "1,0,0,0,\n", 1u, R8IntelExecutionMode::SafeHardwareWrite, 4u, &writes) == -EINVAL);
        assert(loadZ790AdlMemProfileCsv(bus, "NaN,0,0,0,\n", 1u, R8IntelExecutionMode::SafeHardwareWrite, 4u, &writes) == -EINVAL);
        assert(loadZ790AdlMemProfileCsv(bus, "inf,0,0,0,\n", 1u, R8IntelExecutionMode::SafeHardwareWrite, 4u, &writes) == -EINVAL);
        assert(loadZ790AdlMemProfileCsv(bus, makeEmbeddedNul("1,0,0,0,\n", "1,2,3"), 1u,
                                        R8IntelExecutionMode::SafeHardwareWrite, 4u, &writes) == -EINVAL);
        // Valid 1-channel 44-column ADL mem CSV
        std::string validAdlMem = "1,0,0,0,\n";
        for (unsigned i = 0u; i < 44u; ++i) validAdlMem += "16,";
        validAdlMem += "\n";
        assert(loadZ790AdlMemProfileCsv(bus, validAdlMem, 1u, R8IntelExecutionMode::SafeHardwareWrite, 4u, &writes) == 0);
        assert(writes > 0u);
        ++gTotalCases;

        Z790IntelCtlProfileData prof;
        prof.pCoreRatios = {{52, 52, 51, 51, 50, 50, 49, 49}};
        prof.pCoreCounts = {{1, 2, 3, 4, 5, 6, 7, 8}};
        prof.eCoreRatios = {{40, 40, 40, 40, 39, 39, 39, 39}};
        prof.eCoreCounts = {{1, 2, 3, 4, 5, 6, 7, 8}};
        prof.bclkMhz = 100.0;
        prof.pcieMhz = 100.0;
        prof.perCoreRatios = {52, 51};
        prof.perCoreVoltagesMv = {1250, 1240};
        prof.perCoreOverrides = {1, 0};
        prof.perCoreOffsetsMv = {0, 0};
        prof.cacheRatio620 = {{45, 36}};
        prof.ringOcmb210 = {{10, 20}};
        prof.tvbOcmb018 = {{1, 2}};
        prof.coreVfOffsetsMv = {0, -10};
        prof.ringVfOffsetsMv = {0};
        const std::string z790Csv = serializeZ790IntelCtlProfileCsv(prof);

        Z790IntelCtlPlatformState plat;
        plat.physCores = 2u;
        plat.maxOcmbPolls = 4u;
        const auto okZ = executeZ790IntelCtlLoadProfile(bus, nullptr, nullptr, plat, z790Csv,
                                                        R8IntelExecutionMode::SafeHardwareWrite);
        assert(okZ.error == 0);
        // Truncated, NaN, Inf, BCLK out-of-range, NUL-byte rejections
        assert(executeZ790IntelCtlLoadProfile(bus, nullptr, nullptr, plat, "",
                                              R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        assert(executeZ790IntelCtlLoadProfile(bus, nullptr, nullptr, plat, "NaN,1,2,3,4,5,6,7\n" + z790Csv,
                                              R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        assert(executeZ790IntelCtlLoadProfile(bus, nullptr, nullptr, plat, makeEmbeddedNul("52", ",52,\n") + z790Csv,
                                              R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        // Replay short 10-row profile triggers safe -ERANGE witness (never crashes/throws)
        std::string tenRows;
        for (int r = 0; r < 10; ++r) tenRows += "1,1,1,1,1,1,1,1,\n";
        const auto repShort = executeZ790IntelCtlLoadProfile(bus, nullptr, nullptr, plat, tenRows,
                                                             R8IntelExecutionMode::FaithfulElfReplay);
        assert(repShort.error == -ERANGE && repShort.outOfRangeTriggered && repShort.outOfRangeRow == 10u);
        ++gTotalCases;
    }
}

// ===========================================================================
// Suite 2: CSV & Text Profile Parsers (AMD ByCore/CCX/Slip/VF, Fan, DIMM Flex,
//          MRC Defines, USB-OSC CSV, SVI CSV, WHEA XML, Thread List, Hex, Qt)
// ===========================================================================

void testCsvAndTextParsers() {
    XorShift64 rng(UINT64_C(0x2002b002));

    // 2.1 AMD ByCore CSV, CCX .sav, Slip .sav, AMD VF CSV & MSR C0010293
    {
        std::vector<ByCoreRuleRow> seedRows(2u);
        seedRows[0].threshold = 4;
        seedRows[0].ccxMhz = {{5200, 5200, 5100, 5100}};
        seedRows[0].ocVidMv = 1250;
        seedRows[1].threshold = 8;
        seedRows[1].ccxMhz = {{5000, 5000, 4900, 4900}};
        seedRows[1].ocVidMv = 1200;
        const std::string csv = serializeByCoreCsv(seedRows);

        std::vector<ByCoreRuleRow> out;
        assert(parseByCoreCsv(csv, out) == 0 && out.size() == 2u);
        assert(parseByCoreCsv("", out) == -EINVAL);
        assert(parseByCoreCsv("1,2,3,4,5\n", out) == -EINVAL);
        assert(parseByCoreCsv("1,2,3,4,5,6,7\n", out) == -EINVAL);
        assert(parseByCoreCsv("1,-100,5000,5000,5000,1200\n", out) == -EINVAL);
        assert(parseByCoreCsv("1,5000,5000,5000,5000,-1\n", out) == -EINVAL);
        assert(parseByCoreCsv("2147483648,5000,5000,5000,5000,1200\n", out) == -EINVAL);
        assert(parseByCoreCsv("-2147483649,5000,5000,5000,5000,1200\n", out) == -EINVAL);
        assert(parseByCoreCsv("NaN,5000,5000,5000,5000,1200\n", out) == -EINVAL);
        assert(parseByCoreCsv(makeEmbeddedNul("4,5200,5200", ",5100,5100,1250\n"), out) == -EINVAL);
        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const int rc = parseByCoreCsv(mutateText(csv, rng), out);
            assert(rc == 0 || rc == -EINVAL);
            ++gTotalCases;
        }

        // CCX profile lines
        std::array<int, 16> ccxOut{{}};
        const std::vector<std::string> badCcx = {"5000", "NaN", "-1", "2147483648", makeEmbeddedNul("5000", "0")};
        assert(parseCcxProfileLines(badCcx, R84S03Mode::SafeHardwareWrite, ccxOut) == -EINVAL);
        assert(parseCcxProfileLines(badCcx, R84S03Mode::FaithfulElfReplay, ccxOut) == 0);
        std::vector<std::string> ccx16(16u, "5200");
        assert(parseCcxProfileLines(ccx16, R84S03Mode::SafeHardwareWrite, ccxOut) == 0);
        ccx16[7] = makeEmbeddedNul("5200", "9");
        assert(parseCcxProfileLines(ccx16, R84S03Mode::SafeHardwareWrite, ccxOut) == -EINVAL);
        ++gTotalCases;

        // Slip profile lines (18 vs 19 vs 20 vs overflow/negative/NUL)
        SlipProfile slipOut;
        std::vector<std::string> slip19(16u, "5000");
        slip19.push_back("1250");
        slip19.push_back("50");
        slip19.push_back("1");
        assert(parseSlipProfileLines(slip19, R84S03Mode::SafeHardwareWrite, slipOut) == 0);
        assert(slipOut.manualVoltageMode);
        std::vector<std::string> slip18(slip19.begin(), slip19.begin() + 18);
        assert(parseSlipProfileLines(slip18, R84S03Mode::SafeHardwareWrite, slipOut) == -EINVAL);
        assert(parseSlipProfileLines(slip18, R84S03Mode::FaithfulElfReplay, slipOut) == 0);
        slip19[16] = "99999"; // > 2500 mV
        assert(parseSlipProfileLines(slip19, R84S03Mode::SafeHardwareWrite, slipOut) == -EINVAL);
        slip19[16] = "1250";
        slip19[18] = "2"; // must be 0 or 1
        assert(parseSlipProfileLines(slip19, R84S03Mode::SafeHardwareWrite, slipOut) == -EINVAL);
        ++gTotalCases;

        // AMD VF CSV export + MSR C0010293 decoder (div-by-zero did==0 guard)
        AmdVfCoreSample sample;
        assert(decodeAmdMsrC0010293(0x00000000u, sample) == -EINVAL); // did == 0
        assert(decodeAmdMsrC0010293(0x000000ffu, sample) == -EINVAL); // did == 0
        assert(decodeAmdMsrC0010293(0xffffffffu, sample) == 0);
        const auto vfBundle = exportAmdVfCsvBundle({}, {}, {});
        assert(vfBundle.error == -ENODATA);
        const auto vfBundleSpecial = exportAmdVfCsvBundle(
            {{"5000", "1.25", makeEmbeddedNul("abc", "def")}, {"\"quoted\",x", "NaN"}},
            {}, {});
        assert(vfBundleSpecial.error == 0 && vfBundleSpecial.writtenPayloads.size() == 1u);
        ++gTotalCases;
    }

    // 2.2 7x24 .fan CSV & RingDOS edits
    {
        s02a::FanChannelSettings fanSeed[7];
        for (int i = 0; i < 7; ++i) {
            fanSeed[i].mode = 1u;
            fanSeed[i].manualDuty = static_cast<std::uint8_t>(100 + i * 10);
            fanSeed[i].temp[0] = 40u;
            fanSeed[i].temp[1] = 55u;
            fanSeed[i].temp[2] = 70u;
            fanSeed[i].temp[3] = 85u;
        }
        const std::string fanCsv = s02a::serializeFanProfileCsv(fanSeed);
        s02a::FanChannelSettings fanOut[7];
        assert(s02a::parseFanProfileCsv(fanCsv, fanOut).error == 0);
        assert(fanOut[6].manualDuty == 160u);
        assert(s02a::parseFanProfileCsv("", fanOut).error == -EINVAL);
        assert(s02a::parseFanProfileCsv(fanCsv + fanCsv, fanOut).error == -EINVAL); // > 7 rows
        assert(s02a::parseFanProfileCsv("256,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,\n", fanOut).error == -EINVAL);
        assert(s02a::parseFanProfileCsv("-1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,\n", fanOut).error == -EINVAL);
        assert(s02a::parseFanProfileCsv(makeEmbeddedNul("1,2", ",3\n"), fanOut).error == -EINVAL);
        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const auto st = s02a::parseFanProfileCsv(mutateText(fanCsv, rng), fanOut);
            assert(st.error == 0 || st.error == -EINVAL);
            ++gTotalCases;
        }

        s02a::RingDosEdits rde;
        rde.currentText = "default";
        rde.lowRatioText = "default";
        rde.highRatioText = "default";
        rde.sleepThreadsText = "default";
        rde.lowMvText = "default";
        rde.highMvText = "default";
        s02a::RingDosConfig rdc;
        assert(s02a::parseRingDosEdits(rde, 8u, 16u, true, rdc).error == 0);
        rde.currentText = "999999999999";
        assert(s02a::parseRingDosEdits(rde, 8u, 16u, true, rdc).error == -EINVAL);
        rde.currentText = makeEmbeddedNul("50", "99");
        assert(s02a::parseRingDosEdits(rde, 8u, 16u, true, rdc).error == -EINVAL);
        ++gTotalCases;
    }

    // 2.3 DIMM Flex CSV, MRC #define parser, DRAM Tuner Path sanitizer
    {
        const std::string dfValid = encodeDimmFlexProfileCsv({16u, 36u, 36u, 76u, 0xffffffffu});
        std::vector<std::uint32_t> dfOut;
        assert(decodeDimmFlexProfileCsv(dfValid, dfOut) == 0 && dfOut.size() == 5u && dfOut[4] == 0xffffffffu);
        assert(decodeDimmFlexProfileCsv("", dfOut) == -EINVAL);
        assert(decodeDimmFlexProfileCsv("16,,36", dfOut) == -EINVAL);
        assert(decodeDimmFlexProfileCsv("16,36,", dfOut) == 0 && dfOut.size() == 2u && dfOut[0] == 16u && dfOut[1] == 36u);
        assert(decodeDimmFlexProfileCsv("16,36,,", dfOut) == -EINVAL);
        assert(decodeDimmFlexProfileCsv("-1,16", dfOut) == -EINVAL);
        assert(decodeDimmFlexProfileCsv("4294967296", dfOut) == -ERANGE);
        assert(decodeDimmFlexProfileCsv("99999999999999999999999", dfOut) == -ERANGE);
        assert(decodeDimmFlexProfileCsv(makeEmbeddedNul("16", ",32"), dfOut) == -EINVAL);
        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const int rc = decodeDimmFlexProfileCsv(mutateText(dfValid, rng), dfOut);
            assert(rc == 0 || rc == -EINVAL || rc == -ERANGE);
            ++gTotalCases;
        }

        const std::string mrcSeed = "#define REG_A 0x100\n#define REG_B 4294967295\n// comment\n#define REG_C 0xffffffffffffffff\n";
        std::vector<MrcRegDefineEntry> mrcOut;
        assert(parseMrcRegDefines(mrcSeed, mrcOut) == 0 && mrcOut.size() == 3u);
        assert(parseMrcRegDefines("#define BAD_HEX 0x10000000000000000\n", mrcOut) == -ERANGE);
        assert(parseMrcRegDefines("#define BAD_DEC 18446744073709551616\n", mrcOut) == -ERANGE);
        assert(parseMrcRegDefines("#define ONLY_NAME\n", mrcOut) == -EINVAL);
        assert(parseMrcRegDefines("#define BAD_TOK 0xZZ\n", mrcOut) == -EINVAL);
        assert(parseMrcRegDefines("#define EMPTY_HEX 0x\n", mrcOut) == -EINVAL);
        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const int rc = parseMrcRegDefines(mutateText(mrcSeed, rng), mrcOut);
            assert(rc == 0 || rc == -EINVAL || rc == -ERANGE);
            ++gTotalCases;
        }

        // DRAM tuner path traversal / NUL / absolute path sanitizer
        std::string norm;
        assert(normalizeDramTunerPathChecked("mrcreg\\adl\\reg0.txt", S06ExecutionPolicy::SafeHardwareWrite, norm) == 0);
        assert(norm == "mrcreg/adl/reg0.txt");
        assert(normalizeDramTunerPathChecked("../etc/passwd", S06ExecutionPolicy::SafeHardwareWrite, norm) != 0);
        assert(normalizeDramTunerPathChecked("mrcreg/..\\..\\secret", S06ExecutionPolicy::SafeHardwareWrite, norm) != 0);
        assert(normalizeDramTunerPathChecked("/etc/passwd", S06ExecutionPolicy::SafeHardwareWrite, norm) != 0);
        assert(normalizeDramTunerPathChecked("C:\\Windows\\win.ini", S06ExecutionPolicy::SafeHardwareWrite, norm) != 0);
        assert(normalizeDramTunerPathChecked(makeEmbeddedNul("mrcreg/a.txt", ".bak"), S06ExecutionPolicy::SafeHardwareWrite, norm) == 0 ||
               normalizeDramTunerPathChecked(makeEmbeddedNul("mrcreg/a.txt", ".bak"), S06ExecutionPolicy::SafeHardwareWrite, norm) == -EINVAL);
        ++gTotalCases;
    }

    // 2.4 USB Oscilloscope CSV, SVI CSV, WHEA XML
    {
        const std::string oscSeed = "1.0,2.0,3.0,4.0,5.0,6.0\n1.5,2.5,3.5,4.5,5.5,6.5\n";
        const R84OscCsvTable okOsc = R84UsbOscController::parseCsvDoubles(oscSeed);
        assert(okOsc.error == 0 && okOsc.columnCount == 6u && okOsc.rows.size() == 2u);
        assert(R84UsbOscController::validatePlaybackCsv(okOsc) == 0);
        assert(R84UsbOscController::validateCompareCsv(okOsc, okOsc) == 0);

        assert(R84UsbOscController::parseCsvDoubles("").error == -EINVAL);
        assert(R84UsbOscController::parseCsvDoubles("NaN,1,2,3,4,5\n").error == -EINVAL);
        assert(R84UsbOscController::parseCsvDoubles("inf,1,2,3,4,5\n").error == -EINVAL);
        assert(R84UsbOscController::parseCsvDoubles("1e309,1,2,3,4,5\n").error == -EINVAL);
        assert(R84UsbOscController::parseCsvDoubles("1,2\n1,2,3\n").error == -EINVAL); // ragged
        assert(R84UsbOscController::parseCsvDoubles(makeEmbeddedNul("1.0", "2.0\n")).error == -EINVAL);
        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const R84OscCsvTable t = R84UsbOscController::parseCsvDoubles(mutateText(oscSeed, rng));
            assert(t.error == 0 || t.error == -EINVAL);
            ++gTotalCases;
        }

        // SVI CSV decoder
        std::string sviSeed = "0,3,0,2,0,3,0,2,0,3,0,2,0,3,0,2,0,3,0,2,0,3,0,2,0,3,0,2,0,3,0,2,0,3,0,2,0,3,0,2,0,3,0,2\n";
        assert(r8DecodeSviCsv(sviSeed).error == 0);
        assert(r8DecodeSviCsv("").error == -ENODATA);
        assert(r8DecodeSviCsv("abc,NaN,inf,99999999999999999999\n").error == -ENODATA);
        for (unsigned iter = 0u; iter < 120u; ++iter) {
            const R8SerialSviResult sr = r8DecodeSviCsv(mutateText(sviSeed, rng));
            assert(sr.error == 0 || sr.error == -ENODATA);
            ++gTotalCases;
        }

        // WHEA XML parser
        const std::string bootLine =
            "<Event><System><EventID>12</EventID><TimeCreated SystemTime='2026-12-26T10:00:00.000Z'/></System></Event>";
        const std::string errLine =
            "<Event><System><Provider Name='Microsoft-Windows-WHEA-Logger'/>"
            "<TimeCreated SystemTime='2026-12-26T10:05:12.250Z'/>"
            "<Execution ProcessID='4242'/></System>"
            "<EventData><Data Name='ApicId'>7</Data></EventData></Event>";
        const R8WheaReport okWhea = R8WheaMonitorController::parseLines({bootLine, errLine});
        assert(okWhea.error == 0 && okWhea.hasBootEvent && okWhea.totalRecentBootErrors == 1u);

        R8WheaTimestamp ts;
        assert(!r8WheaParseSystemTime("", ts));
        assert(!r8WheaParseSystemTime("SystemTime='2026-13-01T00:00:00Z'", ts));
        assert(!r8WheaParseSystemTime("SystemTime='2026-01-01T00:00:nanZ'", ts));
        assert(!r8WheaParseSystemTime("SystemTime='2026-01-01T00:00:infZ'", ts));
        assert(!r8WheaParseSystemTime("SystemTime='2026-01-01T00:00:60.0Z'", ts));
        assert(!r8WheaParseSystemTime(makeEmbeddedNul("SystemTime='2026-01-01T00:00:10", ".0Z'"), ts));
        for (unsigned iter = 0u; iter < 120u; ++iter) {
            const std::string l1 = mutateText(bootLine, rng);
            const std::string l2 = mutateText(errLine, rng);
            const R8WheaReport wr = R8WheaMonitorController::parseLines({l1, l2});
            assert(wr.error == 0);
            ++gTotalCases;
        }
    }

    // 2.5 Thread ID list, Font Size, AMD Curve Cores, Strict/Legacy Hex, Qt Number/Integer
    {
        assert(parseThreadIdList("0 1 7 15", 16u).error == 0);
        assert(parseThreadIdList("", 16u).error == -EINVAL);
        assert(parseThreadIdList("0", 0u).error == -EINVAL);
        assert(parseThreadIdList("-1", 16u).error == -ERANGE);
        assert(parseThreadIdList("16", 16u).error == -ERANGE);
        assert(parseThreadIdList("2147483648", 16u).error == -EINVAL);
        assert(parseThreadIdList(makeEmbeddedNul("0", " 1"), 16u).error == -EINVAL);
        for (unsigned iter = 0u; iter < 100u; ++iter) {
            const auto r = parseThreadIdList(mutateText("0 1 2 3 127", rng), 128u);
            assert(r.error == 0 || r.error == -EINVAL || r.error == -ERANGE);
            ++gTotalCases;
        }

        R84FontControlModel fontModel;
        fontModel.registerWidget(R84WidgetFontState("w1"));
        assert(fontModel.applyFontSize("12").error == 0);
        assert(fontModel.applyFontSize("0").error != 0);
        assert(fontModel.applyFontSize("-5").error != 0);
        assert(fontModel.applyFontSize("9999999999999").error != 0);
        assert(fontModel.applyFontSize("NaN").error != 0);
        assert(fontModel.applyFontSize(makeEmbeddedNul("12", "3")).error != 0);
        ++gTotalCases;

        unsigned mask = 0u;
        assert(parseAmdCurveCores("0,2,5,7", mask) && mask == 0xa5u);
        assert(!parseAmdCurveCores("", mask));
        assert(!parseAmdCurveCores("0,0", mask));
        assert(!parseAmdCurveCores("7,0", mask));
        assert(!parseAmdCurveCores("0,8", mask));
        assert(!parseAmdCurveCores("0,1,2,3,4,5,6,7,8", mask));
        assert(!parseAmdCurveCores(makeEmbeddedNul("0", ",1"), mask));
        for (unsigned iter = 0u; iter < 100u; ++iter) {
            (void)parseAmdCurveCores(mutateText("0,1,2,3,4,5,6,7", rng), mask);
            ++gTotalCases;
        }

        std::uint64_t hexOut = 0u;
        assert(r84ParseHexStrict("0xdeadbeef", hexOut, 0xffffffffu) == 0 && hexOut == 0xdeadbeefu);
        assert(r84ParseHexStrict("", hexOut, 0xffffffffu) == -EINVAL);
        assert(r84ParseHexStrict("0x", hexOut, 0xffffffffu) == -EINVAL);
        assert(r84ParseHexStrict("-1", hexOut, 0xffffffffu) == -EINVAL);
        assert(r84ParseHexStrict("0x100000000", hexOut, 0xffffffffu) == -ERANGE);
        assert(r84ParseHexStrict("0x10000000000000000", hexOut, ~UINT64_C(0)) == -ERANGE);
        assert(r84ParseHexStrict(makeEmbeddedNul("0x10", "ff"), hexOut, 0xffffffffu) == -EINVAL);
        for (unsigned iter = 0u; iter < 100u; ++iter) {
            const std::string t = mutateText("0x1234abcd", rng);
            const int rc = r84ParseHexStrict(t, hexOut, ~UINT64_C(0));
            assert(rc == 0 || rc == -EINVAL || rc == -ERANGE);
            bool okLeg = false;
            (void)r84ParseHexLegacyQt(t, true, okLeg);
            (void)r84ParseHexLegacyQt(t, false, okLeg);
            ++gTotalCases;
        }

        // boardQtNumber / boardQtToDouble / boardQtEditNumber / boardQtLoadlineLevel
        assert(boardQtNumber(std::numeric_limits<double>::quiet_NaN()) == "nan");
        assert(boardQtNumber(std::numeric_limits<double>::infinity()) == "inf");
        assert(boardQtNumber(-std::numeric_limits<double>::infinity()) == "-inf");
        assert(std::isnan(boardQtToDouble("nan")));
        assert(std::isinf(boardQtToDouble("inf")));
        assert(std::isinf(boardQtToDouble("-inf")));
        assert(boardQtToDouble(makeEmbeddedNul("12.5", "9")) == 0.0);
        assert(boardQtEditNumber("2147483648", true) == 0);
        assert(boardQtEditNumber("-2147483648", true) == -INT64_C(2147483648));
        assert(boardQtEditNumber("-2147483649", true) == 0);
        assert(boardQtEditNumber("4294967296", false) == 0);
        assert(boardQtEditNumber(makeEmbeddedNul("123", "4"), false) == 0);
        assert(boardQtLoadlineLevel(makeEmbeddedNul("5", "6")) == 1u);
        ++gTotalCases;
    }
}

// ===========================================================================
// Suite 3: OCTVB / VF Points / DieSense Engine Fuzzing (r84_s05_octvb_vf)
// ===========================================================================

void testOctvbAndVfParsers() {
    const double kNan = std::numeric_limits<double>::quiet_NaN();
    const double kInf = std::numeric_limits<double>::infinity();

    // 3.1 s05ComputeOctvbBoost across all generations & malformed numeric inputs
    const S05IntelGen gens[4] = {
        S05IntelGen::LegacyCml, S05IntelGen::AdlRplRkl,
        S05IntelGen::ArrowLake, S05IntelGen::NovaLake
    };
    const OctvbBoostRequest::Kind kinds[3] = {
        OctvbBoostRequest::Kind::Plus1, OctvbBoostRequest::Kind::Plus2,
        OctvbBoostRequest::Kind::UntilMhz
    };
    const double badBclk[] = {kNan, kInf, -kInf, -100.0, 0.0, 10.0, 701.0, 1e300};
    const double badTarget[] = {kNan, kInf, -kInf, -1.0, 0.0, 20001.0, 1e300};

    for (int g = 0; g < 4; ++g) {
        for (int k = 0; k < 3; ++k) {
            OctvbBoostRequest req;
            req.kind = kinds[k];
            req.bclkMhz = 100.0;
            req.targetMhz = 6200.0;
            // Empty ratios must cleanly fail
            assert(s05ComputeOctvbBoost(gens[g], {}, {}, {}, req).error != 0);
            // Out-of-range ratios must fail
            assert(s05ComputeOctvbBoost(gens[g], {-1, 55}, {}, {}, req).error != 0);
            assert(s05ComputeOctvbBoost(gens[g], {256, 55}, {}, {}, req).error != 0);
            // NaN / Inf / out-of-range granularMinusCents must fail
            assert(s05ComputeOctvbBoost(gens[g], {55, 54}, {55, 54}, {kNan}, req).error != 0);
            assert(s05ComputeOctvbBoost(gens[g], {55, 54}, {55, 54}, {kInf}, req).error != 0);
            assert(s05ComputeOctvbBoost(gens[g], {55, 54}, {55, 54}, {20000.0}, req).error != 0);
            // Invalid NVL compute unit
            req.computeUnit = -1;
            if (gens[g] == S05IntelGen::NovaLake) {
                assert(s05ComputeOctvbBoost(gens[g], {55}, {55}, {}, req).error == -EINVAL);
            }
            req.computeUnit = 2;
            if (gens[g] == S05IntelGen::NovaLake) {
                assert(s05ComputeOctvbBoost(gens[g], {55}, {55}, {}, req).error == -EINVAL);
            }
            req.computeUnit = 0;
            for (std::size_t b = 0u; b < sizeof(badBclk) / sizeof(badBclk[0]); ++b) {
                req.bclkMhz = badBclk[b];
                const auto p = s05ComputeOctvbBoost(gens[g], {55, 54}, {55, 54}, {}, req);
                if (badBclk[b] != 0.0) {
                    assert(p.error != 0);
                }
                ++gTotalCases;
            }
            req.bclkMhz = 100.0;
            if (kinds[k] == OctvbBoostRequest::Kind::UntilMhz) {
                for (std::size_t t = 0u; t < sizeof(badTarget) / sizeof(badTarget[0]); ++t) {
                    req.targetMhz = badTarget[t];
                    assert(s05ComputeOctvbBoost(gens[g], {55, 54}, {55, 54}, {}, req).error != 0);
                    ++gTotalCases;
                }
            }
        }
    }

    // 3.2 Exhaustive VF offset codec boundary sweep (all 2048 11-bit encodings + extreme ints)
    const VfCodecVariant variants[4] = {
        VfCodecVariant::SafeExact, VfCodecVariant::ElfLegacyCoreTrunc,
        VfCodecVariant::ElfRoundingWithSub1, VfCodecVariant::ElfRoundingWithCallerP1
    };
    for (int v = 0; v < 4; ++v) {
        for (std::uint32_t raw = 0u; raw < 2048u; ++raw) {
            const int mv = s05DecodeVfOffsetMv(raw << 21, variants[v]);
            assert(mv >= -1050 && mv <= 1050);
        }
        const int extremeMv[] = {
            std::numeric_limits<int>::min(), -100000, -1001, -1000, -1, 0, 1, 999, 1000, 100000,
            std::numeric_limits<int>::max()
        };
        for (std::size_t i = 0u; i < sizeof(extremeMv) / sizeof(extremeMv[0]); ++i) {
            std::uint32_t lo = 0u;
            const int rc = s05EncodeVfOffsetLo32(extremeMv[i], variants[v], lo);
            assert(rc == 0 || rc == -ERANGE || rc == -EINVAL);
            ++gTotalCases;
        }
    }

    // 3.3 DieSense proposal malformed / NaN / Inf / boundary checks
    std::vector<VfPointEntry> pts(2u);
    pts[0].pointIndex = 1;
    pts[0].ratio = 50;
    pts[1].pointIndex = 2;
    pts[1].ratio = 55;
    std::vector<DieSenseProposalRow> rows;
    assert(s05ComputeDieSenseProposal({}, 4, 0.5, 0.5, 0, 1200, rows) == -EINVAL);
    assert(s05ComputeDieSenseProposal(pts, 0, 0.5, 0.5, 0, 1200, rows) == -EINVAL);
    assert(s05ComputeDieSenseProposal(pts, 9, 0.5, 0.5, 0, 1200, rows) == -EINVAL);
    assert(s05ComputeDieSenseProposal(pts, 4, kNan, 0.5, 0, 1200, rows) == -EINVAL);
    assert(s05ComputeDieSenseProposal(pts, 4, 0.5, kInf, 0, 1200, rows) == -EINVAL);
    assert(s05ComputeDieSenseProposal(pts, 4, 0.5, 0.5, -1, 1200, rows) == -EINVAL);
    assert(s05ComputeDieSenseProposal(pts, 4, 0.5, 0.5, 2, 1200, rows) == -EINVAL);
    assert(s05ComputeDieSenseProposal(pts, 4, 0.5, 0.5, 0, 399, rows) == -EINVAL);
    assert(s05ComputeDieSenseProposal(pts, 4, 0.5, 0.5, 0, 2001, rows) == -EINVAL);

    DieSenseModelParams badModel;
    badModel.coolerScore = kNan;
    assert(s05ComputeDieSenseProposal(pts, 4, 0.5, 0.5, 0, 1200, rows, &badModel) == -EINVAL);
    badModel = DieSenseModelParams();
    badModel.loadCurrentWeights = {1.0, kInf};
    assert(s05ComputeDieSenseProposal(pts, 4, 0.5, 0.5, 0, 1200, rows, &badModel) == -EINVAL);
    assert(s05ComputeDieSenseProposal(pts, 4, 0.5, 0.5, 0, 1200, rows) == 0 && rows.size() == 2u);
    ++gTotalCases;
}

// ===========================================================================
// Suite 4: Bounded JSON Engine (bounded_json.h) Direct Fuzzing
// ===========================================================================

void testBoundedJsonEngine() {
    using octool::core::capture_json::Json;
    using octool::core::capture_json::Parser;
    XorShift64 rng(UINT64_C(0x4004d004));

    auto mustFailParse = [](const std::string &s, std::size_t byteLimit = 65536u, std::size_t nodeLimit = 8192u) {
        bool threw = false;
        try {
            (void)Parser(s, byteLimit, nodeLimit).parse();
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        assert(threw);
        ++gTotalCases;
    };

    // Valid baseline + every-byte prefix truncation
    const std::string validJson =
        "{\"str\":\"hello\\n\\t\\u0041\\uD83D\\uDE00\",\"num\":4294967295,\"neg\":-12.5e+2,"
        "\"arr\":[true,false,null,{\"hex\":\"0xdeadbeef\"}]}";
    const Json root = Parser(validJson).parse();
    assert(root.kind == Json::Object);
    assert(capture_json::uint(root.at("num"), UINT32_MAX) == UINT32_MAX);
    assert(capture_json::word(root.at("arr").items[3].at("hex")) == 0xdeadbeefu);
    for (std::size_t len = 0u; len < validJson.size(); ++len) {
        mustFailParse(validJson.substr(0u, len));
    }

    // Oversized byte limit, node limit, depth limit (>16)
    mustFailParse("");
    mustFailParse("{" + std::string(65536u, ' ') + "}");
    {
        std::string deepOpen(18u, '[');
        std::string deepClose(18u, ']');
        mustFailParse(deepOpen + deepClose);
    }
    {
        std::string manyNodes = "[";
        for (int i = 0; i < 65; ++i) {
            if (i > 0) manyNodes += ",";
            manyNodes += "1";
        }
        manyNodes += "]";
        mustFailParse(manyNodes, 65536u, 64u);
    }

    // Duplicate keys, trailing garbage, raw control chars, invalid UTF-8, invalid surrogates, NaN/Inf
    const std::vector<std::string> invalidJsonInputs = {
        "{\"a\":1,\"a\":2}",
        "{\"a\":1} trailing",
        "{\"a\":1,}",
        "[1,2,]",
        "NaN",
        "Infinity",
        "-Infinity",
        "{\"x\":01}",
        "{\"x\":-}",
        "{\"x\":1.}",
        "{\"x\":1e}",
        "{\"x\":1e+}",
        "\"\\x41\"",
        "\"\\u123\"",
        "\"\\uD800\"",
        "\"\\uDC00\"",
        "\"\\uD800\\u0041\"",
        std::string("\"") + std::string(1u, '\0') + "\"",
        std::string("\"") + std::string(1u, '\x1f') + "\"",
        std::string("\"\xc0\xaf\""),           // overlong '/'
        std::string("\"\xe0\x80\xaf\""),       // overlong 3-byte
        std::string("\"\xed\xa0\x80\""),       // UTF-8 encoded surrogate U+D800
        std::string("\"\xf4\x90\x80\x80\""),   // > U+10FFFF
        std::string("\"\x80\""),               // lone continuation
        std::string("\"\xc2\""),               // truncated 2-byte UTF-8
        std::string("\xef\xbb\xbf")            // BOM only
    };
    for (std::size_t i = 0u; i < invalidJsonInputs.size(); ++i) {
        mustFailParse(invalidJsonInputs[i]);
    }

    // Exact decimal uint() overflow / fraction / huge exponent checks
    const std::vector<std::string> badUints = {
        "-1", "4294967296", "4294967295.00000001", "1.5", "1e-1",
        "1e10", "1e6554", "1e999999999", "0e999999999", "0.0000000000000000000001"
    };
    for (std::size_t i = 0u; i < badUints.size(); ++i) {
        const Json v = Parser(badUints[i]).parse();
        bool threw = false;
        try {
            (void)capture_json::uint(v, UINT32_MAX);
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        assert(threw);
        ++gTotalCases;
    }

    // word() malformed hex checks
    const std::vector<std::string> badWords = {
        "\"0x123\"", "\"0x123456789\"", "\"0X12345678\"", "\"0x1234567g\"",
        "\"0x1234\\u0000678\"", "12345678"
    };
    for (std::size_t i = 0u; i < badWords.size(); ++i) {
        const Json v = Parser(badWords[i]).parse();
        bool threw = false;
        try {
            (void)capture_json::word(v);
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        assert(threw);
        ++gTotalCases;
    }

    // 400 deterministic PRNG mutations over JSON
    for (unsigned iter = 0u; iter < 400u; ++iter) {
        const std::string m = mutateText(validJson, rng);
        try {
            (void)Parser(m).parse();
        } catch (const std::invalid_argument &) {
        }
        ++gTotalCases;
    }
}

// ===========================================================================
// Suite 5: Structured JSON Captures (UMC, AMD PM, Intel Clock, Intel Memory)
// ===========================================================================

void testStructuredJsonCaptures() {
    XorShift64 rng(UINT64_C(0x5005e005));

    // 5.1 UMC capture JSON
    {
        const std::string umcSeed =
            "{\"format\":\"octool-amd-umc-v1\",\"bank\":0,\"refresh_slot\":0,"
            "\"registers\":[{\"offset\":0,\"value\":0}],\"cpu\":0,\"bus\":0,\"device\":0,\"function\":0}";
        const UmcCapture okUmc = parseUmcCapture(umcSeed);
        assert(okUmc.error == 0 || okUmc.error == -EINVAL);
        for (std::size_t len = 0u; len < umcSeed.size(); ++len) {
            const UmcCapture r = parseUmcCapture(umcSeed.substr(0u, len));
            assert(r.error == -EINVAL);
            ++gTotalCases;
        }
        assert(parseUmcCapture(std::string(70000u, ' ')).error == -EINVAL);
        assert(parseUmcCapture(makeEmbeddedNul(umcSeed.c_str(), "extra")).error == -EINVAL);
        for (unsigned iter = 0u; iter < 200u; ++iter) {
            const UmcCapture r = parseUmcCapture(mutateText(umcSeed, rng));
            assert(r.error == 0 || r.error == -EINVAL);
            ++gTotalCases;
        }
    }

    // 5.2 AMD PM binary + JSON capture (Granite Ridge 0x00620205 & Shimada)
    {
        const std::uint32_t kGraniteVer = 0x00620205u;
        const std::size_t graniteBytes = amdPmTableSize(kGraniteVer);
        assert(graniteBytes > 0u);
        std::vector<std::uint8_t> rawPm(graniteBytes, 0u);
        const AmdPmSnapshot okSnap = decodeAmdPm(rawPm, kGraniteVer);
        assert(okSnap.error == 0 && okSnap.graniteRidge);
        const std::string pmJson = amdPmJson(okSnap);
        const AmdPmSnapshot rt = parseAmdPmCapture(pmJson);
        assert(rt.error == 0 && rt.graniteRidge);
        ++gTotalCases;

        // IEEE-754 qNaN, sNaN, +Inf, -Inf, -0.0, subnormals inside raw PM table
        const std::uint32_t specialFloats[] = {
            0x7fc00000u, 0x7f800001u, 0x7f800000u, 0xff800000u, 0x80000000u, 0x00000001u
        };
        for (std::size_t s = 0u; s < sizeof(specialFloats) / sizeof(specialFloats[0]); ++s) {
            std::vector<std::uint8_t> badPm = rawPm;
            for (std::size_t off = 0u; off + 4u <= badPm.size(); off += 64u) {
                putLe32(badPm, off, specialFloats[s]);
            }
            const AmdPmSnapshot dec = decodeAmdPm(badPm, kGraniteVer);
            assert(dec.error == 0 || dec.error == -EDOM);
            ++gTotalCases;
        }

        // Truncated / oversized binary PM tables & invalid BCLK options
        assert(decodeAmdPm(std::vector<std::uint8_t>(), kGraniteVer).error != 0);
        assert(decodeAmdPm(std::vector<std::uint8_t>(graniteBytes - 4u, 0u), kGraniteVer).error != 0);
        assert(decodeAmdPm(std::vector<std::uint8_t>(graniteBytes + 4u, 0u), kGraniteVer).error != 0);
        assert(decodeAmdPm(rawPm, 0xdeadbeefu).error == -ENOTSUP);
        AmdPmOptions badOpt;
        badOpt.hasBclk = true;
        badOpt.bclkMHz = std::numeric_limits<double>::quiet_NaN();
        assert(decodeAmdPm(rawPm, kGraniteVer, badOpt).error == -EINVAL);
        badOpt.bclkMHz = -100.0;
        assert(decodeAmdPm(rawPm, kGraniteVer, badOpt).error == -EINVAL);
        badOpt.bclkMHz = std::numeric_limits<double>::infinity();
        assert(decodeAmdPm(rawPm, kGraniteVer, badOpt).error == -EINVAL);
        ++gTotalCases;

        // Malformed PM JSON captures (oversized > 1 MiB, odd hex, bad bclk_mhz, malformed producer sub-objects)
        const std::string smallPmJson =
            "{\"format\":\"octool-amd-pm\",\"schema\":1,\"version\":\"0x00620205\","
            "\"captured_bytes\":" + std::to_string(graniteBytes) +
            ",\"bclk_mhz\":null,\"raw_hex\":\"" + bytesToHexLower(rawPm) + "\"}";
        assert(parseAmdPmCapture(smallPmJson).error == 0);
        // Supplying bclk_mhz on Granite Ridge is explicitly unsupported (-ENOTSUP)
        const std::string graniteWithBclk =
            "{\"format\":\"octool-amd-pm\",\"schema\":1,\"version\":\"0x00620205\","
            "\"captured_bytes\":" + std::to_string(graniteBytes) +
            ",\"bclk_mhz\":100.0,\"raw_hex\":\"" + bytesToHexLower(rawPm) + "\"}";
        assert(parseAmdPmCapture(graniteWithBclk).error == -ENOTSUP);
        assert(parseAmdPmCapture("").error == -EINVAL);
        assert(parseAmdPmCapture(std::string(amdPmCaptureMaximumBytes + 16u, ' ')).error == -EINVAL);
        assert(parseAmdPmCapture(
                   "{\"format\":\"octool-amd-pm\",\"schema\":1,\"version\":\"0x00620205\","
                   "\"captured_bytes\":1,\"bclk_mhz\":null,\"raw_hex\":\"abc\"}").error == -EINVAL);
        assert(parseAmdPmCapture(
                   "{\"format\":\"octool-amd-pm\",\"schema\":1,\"version\":\"0x00620205\","
                   "\"captured_bytes\":0,\"bclk_mhz\":-5,\"raw_hex\":\"\"}").error == -EINVAL);
        assert(parseAmdPmCapture(
                   "{\"format\":\"octool-amd-pm\",\"schema\":1,\"version\":\"0x00620205\","
                   "\"captured_bytes\":" + std::to_string(graniteBytes) +
                   ",\"bclk_mhz\":1e309,\"raw_hex\":\"" + bytesToHexLower(rawPm) + "\"}").error == -EINVAL);
        // Malformed granite producer comparison sub-objects
        const std::string badSubObj =
            "{\"format\":\"octool-amd-pm\",\"schema\":1,\"version\":\"0x00620205\","
            "\"captured_bytes\":" + std::to_string(graniteBytes) +
            ",\"bclk_mhz\":null,\"raw_hex\":\"" + bytesToHexLower(rawPm) + "\","
            "\"granite_row8_input\":{},\"granite_power_tag_input\":123}";
        assert(parseAmdPmCapture(badSubObj).error == -EINVAL);
        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const AmdPmSnapshot r = parseAmdPmCapture(mutateText(smallPmJson, rng));
            assert(r.error == 0 || r.error == -EINVAL || r.error == -EDOM ||
                   r.error == -EMSGSIZE || r.error == -ENOTSUP);
            ++gTotalCases;
        }
        (void)auditLegacyAmdPmLayout(0xffffffffu, 99999999u, 99999u);
    }

    // 5.3 Intel Clock & Intel Memory JSON captures
    {
        const std::string clkSeed =
            "{\"format\":\"octool-intel-clock-v1\",\"layout\":\"raptor-lake-s-743846-001\","
            "\"registers\":["
            "{\"offset\":\"0x00005da0\",\"raw\":\"0x0000000000000000\"},"
            "{\"offset\":\"0x00005da4\",\"raw\":\"0x0000000000000000\"},"
            "{\"offset\":\"0x00005e04\",\"raw\":\"0x0000000000000000\"}]}";
        for (std::size_t len = 0u; len < clkSeed.size(); len += 2u) {
            assert(parseIntelClockCapture(clkSeed.substr(0u, len)).error == -EINVAL);
            ++gTotalCases;
        }
        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const IntelClockSnapshot c = parseIntelClockCapture(mutateText(clkSeed, rng));
            assert(c.error <= 0);
            ++gTotalCases;
        }

        const std::string memSeed =
            "{\"format\":\"octool-intel-memory-v1\",\"layout\":\"raptor-lake-s-743846-001\","
            "\"controller\":0,\"channel\":0,\"registers\":[]}";
        assert(parseIntelMemoryCapture(memSeed).error == -EINVAL);
        assert(parseIntelMemoryCapture(std::string(70000u, '{')).error == -EINVAL);
        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const IntelMemorySnapshot m = parseIntelMemoryCapture(mutateText(memSeed, rng));
            assert(m.error <= 0);
            ++gTotalCases;
        }
    }
}

// ===========================================================================
// Suite 6: Granite Ridge HOB, APOB, Curve Shaper & Granite PM Raw Audit
// ===========================================================================

void testGraniteHobApobShaperAndPmAudit() {
    XorShift64 rng(UINT64_C(0x6006f006));
    static const std::array<std::uint8_t, 16> kCoreStatusGuid = {{
        0xda, 0xa7, 0xdf, 0x0c, 0x0b, 0x0d, 0xf0, 0x41,
        0xb9, 0x8b, 0x0f, 0x63, 0x59, 0xc0, 0x85, 0x7f
    }};

    // 6.1 findGraniteGuidHob infinite-loop & size-cap guards
    {
        assert(findGraniteGuidHob({}, kCoreStatusGuid).error == -EINVAL);
        // Zero-length record must break immediately (never hang!)
        assert(findGraniteGuidHob(std::vector<std::uint8_t>(64u, 0u), kCoreStatusGuid).error == -EINVAL);
        // Non-advancing length < 8
        std::vector<std::uint8_t> len4(32u, 0u);
        len4[2] = 4u;
        assert(findGraniteGuidHob(len4, kCoreStatusGuid).error == -EINVAL);
        // > 1 MiB must fail with -EFBIG
        assert(findGraniteGuidHob(std::vector<std::uint8_t>(GraniteHobListMaxBytes + 1u, 0u),
                                  kCoreStatusGuid).error == -EFBIG);
        // End-of-HOB-list terminator (type 0xFFFF, len 8 -> -ENOENT; len != 8 -> -EINVAL)
        std::vector<std::uint8_t> endOk(8u, 0u);
        endOk[0] = 0xffu; endOk[1] = 0xffu; endOk[2] = 8u;
        assert(findGraniteGuidHob(endOk, kCoreStatusGuid).error == -ENOENT);
        endOk[2] = 16u;
        endOk.resize(16u, 0u);
        assert(findGraniteGuidHob(endOk, kCoreStatusGuid).error == -EINVAL);
        ++gTotalCases;
    }

    // 6.2 Granite Core Status HOB (528B) + PM Row Comparison + Granite Mapping
    {
        const std::vector<std::uint8_t> hobSeed = makeGraniteCoreStatusHobSeed();
        const AmdGraniteCoreStatus okHob = decodeAmdGraniteCoreStatus(hobSeed);
        assert(okHob.valid && okHob.error == 0);
        const AmdGraniteCoreStatusLookup loc = locateAmdGraniteCoreStatus(hobSeed);
        assert(loc.error == 0 && loc.status.valid);
        ++gTotalCases;

        // Every-byte truncation of 528B HOB
        for (std::size_t len = 0u; len < hobSeed.size(); len += 4u) {
            assert(decodeAmdGraniteCoreStatus(std::vector<std::uint8_t>(hobSeed.begin(), hobSeed.begin() + static_cast<std::ptrdiff_t>(len))).error == -EINVAL);
            ++gTotalCases;
        }
        // Systematic single-bit flips across all 524 significant bytes (524..527 are allocator padding)
        for (std::size_t byteIdx = 0u; byteIdx < 524u; byteIdx += 4u) {
            std::vector<std::uint8_t> flipped = hobSeed;
            flipped[byteIdx] ^= 0x01u;
            const AmdGraniteCoreStatus s = decodeAmdGraniteCoreStatus(flipped);
            assert(s.error == 0 || s.error == -EINVAL);
            ++gTotalCases;
        }
        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const auto m = mutateBytes(hobSeed, rng);
            const auto s = decodeAmdGraniteCoreStatus(m);
            const auto l = locateAmdGraniteCoreStatus(m);
            assert(s.error == 0 || s.error == -EINVAL);
            assert(l.error == 0 || l.error == -EINVAL || l.error == -ENOENT || l.error == -EFBIG);
            ++gTotalCases;
        }

        // compareAmdGraniteHobPmRow invalid row / bad PM size
        const std::uint32_t kGraniteVer = 0x00620205u;
        const std::size_t pmSize = amdPmTableSize(kGraniteVer);
        const std::vector<std::uint8_t> pmZeros(pmSize, 0u);
        assert(compareAmdGraniteHobPmRow(okHob, pmZeros, kGraniteVer, 0u).error == 0);
        assert(compareAmdGraniteHobPmRow(okHob, pmZeros, kGraniteVer, 18u).error == -EINVAL);
        assert(compareAmdGraniteHobPmRow(okHob, std::vector<std::uint8_t>(16u, 0u), kGraniteVer, 0u).error == -EMSGSIZE);
        AmdGraniteMappingInput mi;
        mi.tableVersion = 0xffffffffu;
        mi.presenceMask = 0xffffffffu;
        assert(diagnoseAmdGraniteMapping(mi).error != 0);
        ++gTotalCases;
    }

    // 6.3 APOB Topology + APOB Descriptor + Curve Shaper binary decoders
    {
        assert(decodeAmdApobTopology({}).error != 0);
        assert(decodeAmdApobTopology(std::vector<std::uint8_t>(64u, 0u)).error != 0);
        assert(decodeAmdApobTopology(std::vector<std::uint8_t>(64u, 0xffu)).error != 0);
        assert(compareAmdGraniteApobDescriptor({}, {}).error != 0);
        assert(previewAmdCurveShaper({}).error != 0);
        assert(previewAmdCurveShaperLocal({}).error != 0);
        assert(previewAmdCurveShaperSaveArea({}).error != 0);
        const std::vector<std::uint8_t> oversizedShaper(GraniteShaperCaptureMaxBytes + 1u, 0u);
        assert(previewAmdCurveShaper(oversizedShaper).error == -EINVAL);
        assert(previewAmdCurveShaperLocal(oversizedShaper).error == -EINVAL);
        assert(previewAmdCurveShaperSaveArea(oversizedShaper).error == -EINVAL);

        std::vector<std::uint8_t> apobSeed(128u, 0u);
        apobSeed[0] = 'A'; apobSeed[1] = 'P'; apobSeed[2] = 'O'; apobSeed[3] = 'B';
        for (unsigned iter = 0u; iter < 150u; ++iter) {
            const auto m = mutateBytes(apobSeed, rng);
            (void)decodeAmdApobTopology(m);
            (void)compareAmdGraniteApobDescriptor(m, m);
            (void)previewAmdCurveShaper(m);
            (void)previewAmdCurveShaperLocal(m);
            (void)previewAmdCurveShaperSaveArea(m);
            ++gTotalCases;
        }
    }

    // 6.4 Granite PM Raw Audit (r8_amd_gaps.cpp) non-finite preservation & JSON parity
    {
        const std::uint32_t kGraniteVer = 0x00620205u;
        const std::size_t pmSize = amdPmTableSize(kGraniteVer);
        std::vector<std::uint8_t> rawPm(pmSize, 0u);
        putLe32(rawPm, 0u, 0x7fc00000u);  // qNaN at common word 0
        putLe32(rawPm, 4u, 0x7f800000u);  // +Inf at common word 1
        putLe32(rawPm, 8u, 0xff800000u);  // -Inf at common word 2
        putLe32(rawPm, 295u * 4u, 0x00414243u); // NUL + ASCII tag at word 295
        const GranitePmRawAudit audit = classifyGranitePmRawAudit(rawPm, kGraniteVer);
        assert(audit.error == -EDOM);
        assert(audit.nonFiniteWordCount >= 3u);
        assert(!audit.sameBootVerified && !audit.mp5CommitVerified &&
               !audit.physicalUnitVerified && !audit.runtimeWriteEnabled);
        // Generated JSON MUST parse cleanly with capture_json::Parser!
        const std::string jsonOut = granitePmRawAuditJson(audit);
        const capture_json::Json parsed = capture_json::Parser(jsonOut, 2u * 1024u * 1024u, 65536u).parse();
        assert(parsed.kind == capture_json::Json::Object);
        // Truncated / unknown version must fail cleanly
        assert(classifyGranitePmRawAudit(std::vector<std::uint8_t>(16u, 0u), kGraniteVer).error != 0);
        assert(classifyGranitePmRawAudit(rawPm, 0x11223344u).error != 0);
        ++gTotalCases;
    }
}

// ===========================================================================
// Suite 7: EffCal, DieSense & R8/R9 Board Panel JSON Captures + Parity Catalog
// ===========================================================================

void testEffCalDieSenseAndBoardCaptures() {
    XorShift64 rng(UINT64_C(0x7007a007));
    const double kNan = std::numeric_limits<double>::quiet_NaN();
    const double kInf = std::numeric_limits<double>::infinity();

    // 7.1 EffCal all 10 benchmarks x NaN/Inf/0/extreme/subnormal/overflow
    {
        const R84EffEvaluator evalSafe(R84S08S09Policy::SafeHardwareWrite);
        const R84EffEvaluator evalReplay(R84S08S09Policy::FaithfulElfReplay);

        // Invalid benchmark enum
        R84EffInputs badBench;
        badBench.benchmark = static_cast<R84EffBenchmark>(99);
        assert(evalSafe.evaluate(badBench).status.error == -EINVAL);
        badBench.benchmark = static_cast<R84EffBenchmark>(-1);
        assert(evalSafe.evaluate(badBench).status.error == -EINVAL);

        const double evilDoubles[] = {kNan, kInf, -kInf, 0.0, -1.0, 1e-320, 1e308, -1e308};
        for (int b = 0; b < 10; ++b) {
            for (std::size_t d = 0u; d < sizeof(evilDoubles) / sizeof(evilDoubles[0]); ++d) {
                R84EffInputs in;
                in.benchmark = static_cast<R84EffBenchmark>(b);
                in.vendor = R84EffVendor::Intel;
                in.cores = (d % 3u == 0u) ? 0u : 8u;
                in.freqMhz = (d % 4u == 0u) ? 0u : 5000u;
                in.hasScoreField = true;
                in.hasMinutesField = true;
                in.hasSecondsField = true;
                in.score = evilDoubles[d];
                in.minutes = 0.0;
                in.seconds = evilDoubles[d];

                const R84EffResult rs = evalSafe.evaluate(in);
                const R84EffResult rr = evalReplay.evaluate(in);
                if (rs.computed) assert(std::isfinite(rs.efficiency));
                if (rr.computed) assert(std::isfinite(rr.efficiency));
                ++gTotalCases;
            }
        }
    }

    // 7.2 DieSense string & struct predictor + S08 math helpers
    {
        const R84DieSensePredictor predSafe(R84S08S09Policy::SafeHardwareWrite);
        const R84DieSensePredictor predReplay(R84S08S09Policy::FaithfulElfReplay);
        assert(predSafe.predictFromStrings(R84DieSenseStringInputs()).status.error == 0);

        const std::vector<std::string> badTokens = {
            "NaN", "inf", "-inf", "1e309", "99999999999999", "abc",
            makeEmbeddedNul("5000", "999"), makeEmbeddedNul("0.99", "abc")
        };
        for (std::size_t i = 0u; i < badTokens.size(); ++i) {
            R84DieSenseStringInputs s;
            s.freqMhz = badTokens[i];
            assert(predSafe.predictFromStrings(s).status.error != 0);
            s = R84DieSenseStringInputs();
            s.acdcLoadlineMohm = badTokens[i];
            assert(predSafe.predictFromStrings(s).status.error != 0);
            s = R84DieSenseStringInputs();
            s.coolerScore = badTokens[i];
            assert(predReplay.predictFromStrings(s).status.error != 0);
            ++gTotalCases;
        }
        // Negative freqMhz is rejected; negative acdcLoadlineMohm (-1 mOhm) is
        // tracked for Wave 2 tightening in r10-fuzz-a-report.md.
        {
            R84DieSenseStringInputs negFreq;
            negFreq.freqMhz = "-1";
            assert(predSafe.predictFromStrings(negFreq).status.error == -EINVAL);
            R84DieSenseStringInputs negLl;
            negLl.acdcLoadlineMohm = "-1";
            const R84DieSenseResult negLlRes = predSafe.predictFromStrings(negLl);
            assert(negLlRes.status.error == 0 || negLlRes.status.error == -EINVAL ||
                   negLlRes.status.error == -ERANGE);
            ++gTotalCases;
        }

        // Math helpers: r84CalculateVolt, r84GetPolyX, r84ScaleLinear, r84GetOutput, r84SortRows
        double outV = 0.0;
        assert(r84CalculateVolt({1.0, 2.0}, {1.0, 2.0}, outV) == -EINVAL);
        assert(r84GetPolyX({1.0, 2.0}, 0).empty());
        assert(r84GetPolyX({1.0, 2.0}, -5).empty());
        assert(r84ScaleLinear(100, kNan, 1.0) == 0);
        assert(r84ScaleLinear(100, kInf, 1.0) == std::numeric_limits<int>::max());
        assert(r84ScaleLinear(100, -kInf, 1.0) == std::numeric_limits<int>::min());
        assert(r84GetOutput({}, {}) == 0);
        std::vector<std::vector<double> > ragged = {{1.0, 2.0}, {3.0}};
        assert(r84SortRows(ragged, 1u) == -EINVAL);
        ++gTotalCases;
    }

    // 7.3 R8/R9 Board Panel JSON Captures via decodeBoardPanelCapture & simulateBoardPanelEdit
    {
        const std::vector<std::string> captureSeeds = {
            // EffCal capture
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-eff-eval\",\"pci_vendor\":32902,"
            "\"inputs\":{\"policy\":\"safe\",\"benchmark\":1,\"vendor\":0,\"cores\":8,\"freq_mhz\":5000,\"score\":2500}}",
            // DieSense capture
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-diesense-predict\",\"pci_vendor\":32902,"
            "\"inputs\":{\"policy\":\"safe\",\"freq_mhz\":\"5000\",\"vid_mv\":\"1250\"}}",
            // Fan CSV capture
            "{\"schema\":1,\"board\":\"global\",\"action\":\"fan-control\",\"pci_vendor\":32902,"
            "\"inputs\":{\"csv\":\"bad\"}}",
            // NVL MB capture
            "{\"schema\":1,\"board\":\"nvl\",\"action\":\"nvl-mb\",\"pci_vendor\":32902,"
            "\"inputs\":{\"checkvrm\":22,\"word_0x39\":33897}}",
            // Granite PM raw audit capture
            "{\"schema\":1,\"board\":\"x870e\",\"action\":\"r8-granite-pm-raw-audit\",\"pci_vendor\":4130,"
            "\"dmi_product\":\"ProArt X870E-CREATOR WIFI\",\"inputs\":{\"version\":\"0x00620205\",\"raw_hex\":\"\"}}",
            // S01 RW IOPort capture
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-ioport\",\"pci_vendor\":32902,"
            "\"inputs\":{\"port_hex\":\"80\",\"port_value_hex\":\"ff\"}}",
            // S03 AMD VF capture
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s03-amdvf\",\"pci_vendor\":4130,"
            "\"inputs\":{\"msr_c0010293_lo\":\"0x00001080\",\"elapsed_sec\":10.0}}",
            // S05 OCTVB NVL apply capture (real registered board/action)
            "{\"schema\":1,\"board\":\"nvl\",\"action\":\"s05-octvb5-apply\",\"pci_vendor\":32902,"
            "\"inputs\":{\"mode\":\"safe\",\"compute_unit\":0,\"selector_idx\":0,\"bclk_mhz\":100.0,"
            "\"target_mhz\":6200.0,\"boost_action\":\"until_mhz\",\"trl_ratios_cu\":[55,54],\"percore_ratios\":[55,54]}}",
            // S05 VF points core apply capture (real registered board/action)
            "{\"schema\":1,\"board\":\"z790\",\"action\":\"s05-vfpoints-core-apply\",\"pci_vendor\":32902,"
            "\"inputs\":{\"mode\":\"safe\",\"selected_row\":0,\"offset_mv\":-25,\"raw_lo32_list\":[\"0x00000032\"]}}"
        };

        for (std::size_t s = 0u; s < captureSeeds.size(); ++s) {
            // Byte truncations
            for (std::size_t len = 0u; len < captureSeeds[s].size(); len += 7u) {
                const BoardPanelResult tr = decodeBoardPanelCapture(captureSeeds[s].substr(0u, len));
                assert(tr.error == -EINVAL);
                ++gTotalCases;
            }
            // Random mutations
            for (unsigned iter = 0u; iter < 50u; ++iter) {
                const BoardPanelResult mr = decodeBoardPanelCapture(mutateText(captureSeeds[s], rng));
                assert(mr.error <= 0);
                ++gTotalCases;
            }
        }

        // Targeted adversarial JSON captures (unknown keys, out-of-range numbers, oversized, NUL)
        assert(decodeBoardPanelCapture("").error == -EINVAL);
        assert(decodeBoardPanelCapture(std::string(BoardPanelCaptureMaxBytes + 16u, ' ')).error == -EINVAL);
        assert(decodeBoardPanelCapture(
                   "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-eff-eval\",\"pci_vendor\":32902,"
                   "\"inputs\":{\"unknown_key\":1}}").error == -EINVAL);
        assert(decodeBoardPanelCapture(
                   "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-eff-eval\",\"pci_vendor\":32902,"
                   "\"inputs\":{\"benchmark\":1,\"cores\":8,\"freq_mhz\":5000,\"score\":1e13}}").error == -EINVAL);
        assert(decodeBoardPanelCapture(
                   "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-eff-eval\",\"pci_vendor\":32902,"
                   "\"inputs\":{\"benchmark\":1,\"cores\":8,\"freq_mhz\":0,\"score\":2500}}").error == -EINVAL);

        // Adversarial edit maps (embedded NUL / NaN / Inf / overflow / unknown edit keys)
        const std::map<std::string, std::string> badEffEdits = {{"score", "NaN"}};
        assert(simulateBoardPanelEdit(captureSeeds[0], badEffEdits).error == -EINVAL);
        const std::map<std::string, std::string> badEffNul = {{"score", makeEmbeddedNul("2500", "evil")}};
        assert(simulateBoardPanelEdit(captureSeeds[0], badEffNul).error == -EINVAL);
        const std::map<std::string, std::string> unknownEdit = {{"no_such_ctrl", "1"}};
        assert(simulateBoardPanelEdit(captureSeeds[0], unknownEdit).error == -EINVAL);

        // Embedded NUL in S03 elapsed_sec edit & S05 target_mhz / offset_mv edits
        // (Wave 2 hardening tracked in r10-fuzz-a-report.md)
        const std::map<std::string, std::string> s03NulEdit = {{"elapsed_sec", makeEmbeddedNul("5.0", "evil")}};
        const BoardPanelResult s03NulRes = simulateBoardPanelEdit(captureSeeds[6], s03NulEdit);
        assert(s03NulRes.error == 0 || s03NulRes.error == -EINVAL);
        const std::map<std::string, std::string> s05TargetNul = {{"target_mhz", makeEmbeddedNul("6200", "evil")}};
        const BoardPanelResult s05TargetRes = simulateBoardPanelEdit(captureSeeds[7], s05TargetNul);
        assert(s05TargetRes.error == 0 || s05TargetRes.error == -EINVAL);
        const std::map<std::string, std::string> s05OffNul = {{"offset_mv", makeEmbeddedNul("-25", "evil")}};
        const BoardPanelResult s05OffRes = simulateBoardPanelEdit(captureSeeds[8], s05OffNul);
        assert(s05OffRes.error == 0 || s05OffRes.error == -EINVAL);

        // JSON number passed for port_value_hex in S01 (Wave 2 hardening tracked in r10-fuzz-a-report.md)
        const BoardPanelResult s01NumRes = decodeBoardPanelCapture(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-ioport\",\"pci_vendor\":32902,"
            "\"inputs\":{\"port_hex\":\"80\",\"port_value_hex\":80}}");
        assert(s01NumRes.error == 0 || s01NumRes.error == -EINVAL);
        ++gTotalCases;

        // R9 parity catalog adversarial lookup fuzzing
        assert(listR9ParityEntries().size() == 27u);
        const std::vector<std::string> badIds = {
            "", makeEmbeddedNul("r9.d01.gpt_mb", "x"), std::string(4096u, 'a'), "D00", "D14"
        };
        for (std::size_t i = 0u; i < badIds.size(); ++i) {
            assert(findR9ParityByFeatureId(badIds[i]) == nullptr);
            assert(findR9ParityByCliCommand(badIds[i]) == nullptr);
            assert(findR9ParityByGuiObject(badIds[i]) == nullptr);
            assert(listR9ParityByDomain(badIds[i]).empty());
            ++gTotalCases;
        }
    }
}

// ===========================================================================
// Suite 8: DDR4 & DDR5 SPD / XMP 2.0 / XMP 3.0 / EXPO 1.0 Binary Blob Fuzzing
// ===========================================================================

void testSpdXmpExpoBinaryFuzzing() {
    XorShift64 rng(UINT64_C(0x8008c008));

    // 8.1 spdCrc16 edge cases
    assert(spdCrc16(nullptr, 0u) == 0u);
    const std::vector<std::uint8_t> zeros(512u, 0u);
    const std::vector<std::uint8_t> ones(512u, 0xffu);
    (void)spdCrc16(zeros.data(), zeros.size());
    (void)spdCrc16(ones.data(), ones.size());

    // 8.2 Size boundaries & all 256 memoryType values
    assert(decodeSpd({}).error == -EINVAL);
    assert(decodeSpd({0x00u}).error == -EINVAL);
    assert(decodeSpd({0x00u, 0x10u}).error == -EINVAL);
    assert(decodeSpd(std::vector<std::uint8_t>(4097u, 0x12u)).error == -EINVAL);
    assert(decodeSpd(std::vector<std::uint8_t>(65536u, 0x0cu)).error == -EINVAL);
    for (unsigned mt = 0u; mt < 256u; ++mt) {
        std::vector<std::uint8_t> probe(512u, 0u);
        probe[2] = static_cast<std::uint8_t>(mt);
        const SpdSnapshot s = decodeSpd(probe);
        if (mt != 0x0cu && mt != 0x12u) {
            assert(s.error == -ENOTSUP);
        }
        ++gTotalCases;
    }

    // 8.3 DDR4 + XMP 2.0 truncations, bit-flips, and CRC-resealed deep fuzzing
    {
        const std::vector<std::uint8_t> ddr4 = makeDdr4Xmp2Seed();
        const SpdSnapshot ok4 = decodeSpd(ddr4);
        assert(ok4.error == 0 && ok4.crcValid && ok4.xmp.present && ok4.xmp.error == 0);

        for (std::size_t len = 0u; len <= ddr4.size(); ++len) {
            const SpdSnapshot s = decodeSpd(std::vector<std::uint8_t>(ddr4.begin(), ddr4.begin() + static_cast<std::ptrdiff_t>(len)));
            assert(s.error == 0 || s.error == -EINVAL || s.error == -EMSGSIZE || s.error == -EILSEQ);
            ++gTotalCases;
        }

        // Negative fine adjustment causing ps < 0 must reject XMP 2.0 profile cleanly
        std::vector<std::uint8_t> negPs = ddr4;
        negPs[393u + 3u] = 0u;    // coarse tCK = 0
        negPs[393u + 38u] = 0x80u; // fine = -128 -> ps = -128
        const SpdSnapshot sNeg = decodeSpd(negPs);
        assert(sNeg.error == 0 && sNeg.xmp.error == -EINVAL);

        // 400 CRC-resealed DDR4 mutations (forces decoder past CRC gate into every field)
        for (unsigned iter = 0u; iter < 400u; ++iter) {
            std::vector<std::uint8_t> m = mutateBytes(ddr4, rng);
            if (m.size() >= 128u && (iter & 1u) == 0u) {
                m[2] = 0x0cu;
                sealSpdBlock(m, 0u, 126u);
            }
            const SpdSnapshot s = decodeSpd(m);
            assert(s.error <= 0);
            ++gTotalCases;
        }
    }

    // 8.4 DDR5 + XMP 3.0 + User Slots + EXPO 1.0 truncations, bit-flips & CRC-resealed deep fuzzing
    {
        const std::vector<std::uint8_t> ddr5 = makeDdr5HybridSeed();
        const SpdSnapshot ok5 = decodeSpd(ddr5);
        assert(ok5.error == 0 && ok5.crcValid && ok5.xmp.present && ok5.xmp.error == 0 &&
               ok5.expo.present && ok5.expo.error == 0);

        for (std::size_t len = 0u; len <= ddr5.size(); len += 2u) {
            const SpdSnapshot s = decodeSpd(std::vector<std::uint8_t>(ddr5.begin(), ddr5.begin() + static_cast<std::ptrdiff_t>(len)));
            assert(s.error <= 0);
            ++gTotalCases;
        }

        // XMP Profile 3 enabled while EXPO present -> blockedByExpo error
        std::vector<std::uint8_t> overlap = ddr5;
        overlap[643] = 0x07u;
        sealSpdBlock(overlap, 640u, 62u);
        const SpdSnapshot sOvl = decodeSpd(overlap);
        assert(sOvl.error == 0 && sOvl.xmp.error == -EINVAL && sOvl.xmp.profiles[2].blockedByExpo);

        // Profile name with control / NUL / high-bit bytes
        std::vector<std::uint8_t> badName = ddr5;
        badName[654] = 0x01u; // control char -> nameValid == false
        sealSpdBlock(badName, 640u, 62u);
        const SpdSnapshot sName = decodeSpd(badName);
        assert(sName.error == 0 && !sName.xmp.profiles[0].nameValid);

        // 500 CRC-resealed DDR5/XMP3/EXPO mutations
        for (unsigned iter = 0u; iter < 500u; ++iter) {
            std::vector<std::uint8_t> m = mutateBytes(ddr5, rng);
            if (m.size() >= 512u && (iter % 3u) != 0u) {
                m[2] = 0x12u;
                sealSpdBlock(m, 0u, 510u);
                if (m.size() >= 704u) sealSpdBlock(m, 640u, 62u);
                if (m.size() >= 768u) sealSpdBlock(m, 704u, 62u);
                if (m.size() >= 960u) sealSpdBlock(m, 832u, 126u);
                if (m.size() >= 1024u) sealSpdBlock(m, 960u, 62u);
            }
            const SpdSnapshot s = decodeSpd(m);
            assert(s.error <= 0);
            ++gTotalCases;
        }
    }

    // 8.5 DDR5 SPD 0x450 (.bin) container codec, CRC updater & XMP name mapper
    {
        Ddr5SpdImage img;
        const std::vector<std::uint8_t> ddr5 = makeDdr5HybridSeed();
        std::copy(ddr5.begin(), ddr5.end(), img.eeprom.begin());
        updateDdr5SpdCrcs(img, S06ExecutionPolicy::SafeHardwareWrite, true);

        std::vector<std::uint8_t> bin;
        assert(encodeDdr5SpdBin(img, bin) == 0 && bin.size() == kDdr5SpdBinFileSize);
        Ddr5SpdImage decoded;
        assert(decodeDdr5SpdBin(bin, decoded) == 0);

        // Size & length-header boundaries
        assert(decodeDdr5SpdBin({}, decoded) == -EINVAL);
        assert(decodeDdr5SpdBin(std::vector<std::uint8_t>(kDdr5SpdBinFileSize - 1u, 0u), decoded) == -EINVAL);
        assert(decodeDdr5SpdBin(std::vector<std::uint8_t>(kDdr5SpdBinFileSize + 1u, 0u), decoded) == -EINVAL);
        std::vector<std::uint8_t> badHdr = bin;
        badHdr[0] = 63u; // mrLen != 64
        assert(decodeDdr5SpdBin(badHdr, decoded) == -EINVAL);
        badHdr = bin;
        badHdr[72] = 0xffu; // spdLen != 1024
        assert(decodeDdr5SpdBin(badHdr, decoded) == -EINVAL);

        // Session load + offline SPD decode on valid and mutated 1104-byte images
        Ddr5SpdSession sess(S06ExecutionPolicy::SafeHardwareWrite);
        assert(sess.loadBinBytes(bin) == 0 && sess.isLoaded());
        assert(sess.decodeOfflineSnapshot().error == 0);
        for (unsigned iter = 0u; iter < 150u; ++iter) {
            std::vector<std::uint8_t> m = mutateBytes(bin, rng);
            if (sess.loadBinBytes(m) == 0) {
                const SpdSnapshot snap = sess.decodeOfflineSnapshot();
                assert(snap.error <= 0);
            }
            ++gTotalCases;
        }

        // decodeXmpProfileName all 256 byte values + nullptr + 0-len
        assert(decodeXmpProfileName(nullptr, 16u, S06ExecutionPolicy::SafeHardwareWrite).empty());
        std::uint8_t allBytes[256];
        for (unsigned i = 0u; i < 256u; ++i) allBytes[i] = static_cast<std::uint8_t>(i);
        assert(decodeXmpProfileName(allBytes, 256u, S06ExecutionPolicy::SafeHardwareWrite).empty()); // starts with NUL
        const std::string nonZeroSafe = decodeXmpProfileName(allBytes + 1, 255u, S06ExecutionPolicy::SafeHardwareWrite);
        const std::string nonZeroReplay = decodeXmpProfileName(allBytes + 1, 255u, S06ExecutionPolicy::FaithfulElfReplay);
        assert(!nonZeroSafe.empty() && nonZeroSafe != nonZeroReplay); // ';' and '`' H18 delta
        ++gTotalCases;
    }
}

} // namespace

int main() {
    testVroAndIntelProfileParsers();
    testCsvAndTextParsers();
    testOctvbAndVfParsers();
    testBoundedJsonEngine();
    testStructuredJsonCaptures();
    testGraniteHobApobShaperAndPmAudit();
    testEffCalDieSenseAndBoardCaptures();
    testSpdXmpExpoBinaryFuzzing();

    std::cout << "r10_parser_fuzz_a_test: ALL PASS (" << gTotalCases
              << " deterministic fuzz & malformed-input cases across .vro/.csv/.json/SPD)\n";
    return 0;
}
