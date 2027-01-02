// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d10_cmd.h"
#include "r9_cli_common.h"
#include "core/bounded_json.h"
#include "core/hardware.h"
#include "core/r84_s06_ddr5_mem.h"
#include "core/r9_parity_catalog.h"
#include "core/spd.h"

#include <array>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;
using namespace octool::cli;

namespace {

unsigned gChecks = 0u;

#define CHECK(expr)                                                          \
    do {                                                                     \
        if (!(expr)) {                                                       \
            std::cerr << "FAIL at line " << __LINE__ << ": " #expr << "\n";  \
            std::abort();                                                    \
        }                                                                    \
        ++gChecks;                                                           \
    } while (0)

struct TempFileGuard {
    std::string path;
    explicit TempFileGuard(const std::string &p) : path(p) {}
    ~TempFileGuard() {
        if (!path.empty()) std::remove(path.c_str());
    }
};

std::string makeTempPath(const std::string &name) {
    const char *envTmp = std::getenv("OCTOOL_TEST_TMP");
    std::string base = (envTmp && envTmp[0] != '\0') ? std::string(envTmp) : std::string(".");
    if (!base.empty() && base[base.size() - 1u] != '/' && base[base.size() - 1u] != '\\') {
        base.push_back('/');
    }
    return base + "r9_d10_cli_test_" + name;
}

void writeFileBytes(const std::string &path, const std::vector<std::uint8_t> &bytes) {
    std::ofstream f(path.c_str(), std::ios::binary | std::ios::trunc);
    CHECK(static_cast<bool>(f));
    if (!bytes.empty()) {
        f.write(reinterpret_cast<const char *>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));
    }
    f.flush();
    CHECK(static_cast<bool>(f));
}

void writeFileText(const std::string &path, const std::string &text) {
    std::ofstream f(path.c_str(), std::ios::binary | std::ios::trunc);
    CHECK(static_cast<bool>(f));
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
    f.flush();
    CHECK(static_cast<bool>(f));
}

Ddr5SpdImage makeValidDdr5SpdImage() {
    Ddr5SpdImage img;
    img.eeprom[0] = 0x30u;
    img.eeprom[1] = 0x11u;
    img.eeprom[2] = 0x12u; // DDR5
    img.eeprom[3] = 0x02u; // UDIMM
    img.eeprom[4] = 0x04u; // 16Gb monolithic
    img.eeprom[6] = 0x20u; // x8
    img.eeprom[192] = 0x11u;
    img.eeprom[234] = 0x00u;
    img.eeprom[235] = 0x22u;
    img.mrRegs[0] = 0x51u;
    img.mrRegs[1] = 0x18u;
    updateDdr5SpdCrcs(img, S06ExecutionPolicy::SafeHardwareWrite, false);
    return img;
}

Ddr5SpdImage makeValidDdr5ExpoSpdImage(std::uint8_t expoRev, std::uint8_t configMask = 0x11u) {
    Ddr5SpdImage img = makeValidDdr5SpdImage();
    auto &e = img.eeprom;
    e[832] = 'E';
    e[833] = 'X';
    e[834] = 'P';
    e[835] = 'O';
    e[836] = expoRev;
    e[837] = configMask;
    e[838] = 0x03u;
    auto writeWord = [&](std::size_t off, std::uint16_t v) {
        e[off] = static_cast<std::uint8_t>(v & 0xFFu);
        e[off + 1u] = static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
    };
    for (unsigned p = 0u; p < 2u; ++p) {
        const std::size_t base = 842u + 40u * p;
        e[base + 0u] = static_cast<std::uint8_t>(0x28u - p); // VDD: 1400 mV (P1), 1350 mV (P2)
        e[base + 1u] = 0x27u;                                 // VDDQ: 1350 mV
        e[base + 2u] = 0x30u;                                 // VPP: 1800 mV
        const std::uint16_t prim[10] = {
            static_cast<std::uint16_t>(333u + 20u * p), // tCK minimum (ps)
            static_cast<std::uint16_t>(10000u + 500u * p), // tAA minimum (ps)
            12000u, 12000u, 28000u, 40000u, 30000u,
            295u, 160u, 130u // tRFC1/2/sb minimum (ns)
        };
        for (unsigned t = 0u; t < 10u; ++t) {
            writeWord(base + 4u + 2u * t, prim[t]);
        }
        const std::uint16_t enh[8] = {
            static_cast<std::uint16_t>(5000u + 100u * p), // tRRD_L
            5000u, 20000u, 10000u, 13333u, 10000u, 2500u, 7500u
        };
        for (unsigned t = 0u; t < 8u; ++t) {
            writeWord(base + 24u + 2u * t, enh[t]);
        }
    }
    updateDdr5SpdCrcs(img, S06ExecutionPolicy::SafeHardwareWrite, false);
    return img;
}

// ============================================================================
// Comprehensive Mock HardwareBackend for All D10 Live Hardware Paths
// ============================================================================
class MockDdr5Backend final : public HardwareBackend {
public:
    // SMBus PCH I/O base (0xEFA0)
    std::uint16_t smbBase = 0xEFA0u;
    std::uint8_t smbSts = 0x00u;
    std::uint8_t smbSa = 0x00u;
    std::uint8_t smbCmd = 0x00u;
    std::uint8_t smbD0 = 0x00u;
    std::uint8_t smbD1 = 0x00u;

    // Optional AMD AM5 FCH SMBus (PIIX4 Port I/O 0x0B00 / 0x0B20) simulation
    struct FchSmbState {
        std::uint8_t sts = 0x00u;
        std::uint8_t cmd = 0x00u;
        std::uint8_t add = 0x00u;
        std::uint8_t d0 = 0x00u;
        std::uint8_t d1 = 0x00u;
    };
    bool amdAm5Mode = false;
    bool amdCpuid = false;
    bool intelCpuid = false;
    std::uint32_t cpuidLeaf1Eax = 0u;
    std::uint32_t pci000Id = 0xA7008086u; // Intel host bridge default; enableAmdAm5Host() switches to 0x14d81022
    std::uint32_t pci020Id = 0xFFFFFFFFu;
    std::map<std::uint64_t, std::uint32_t> extraPci;
    std::map<std::uint16_t, FchSmbState> fchState;
    std::map<std::uint16_t, unsigned> fchSmbOps;
    unsigned intelEfa0Touches = 0u;
    unsigned customSmbTouches = 0u;
    unsigned rcdWriteByteCount = 0u;

    static std::uint64_t pciKey(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off) {
        return (static_cast<std::uint64_t>(bus) << 24u) |
               (static_cast<std::uint64_t>(dev) << 19u) |
               (static_cast<std::uint64_t>(fn) << 16u) | off;
    }

    void enableSprW790Host(bool populateImc = true, bool discoverPch0780 = true) {
        amdAm5Mode = false;
        amdCpuid = false;
        intelCpuid = true;
        cpuidLeaf1Eax = 0x000806F8u; // Family 6, Model 0x8F (SPR-WS)
        pci000Id = 0x09A28086u;      // W790 / SPR VT-d root device
        mchbar = 0u;                 // W790 00:00.0 + 0x48/0x4C == 0
        ecRam[0x01C1u] = 0x00u;
        ecRam[0x01C5u] = 0x00u;
        ecRam[0x01C6u] = 0x00u;
        ecRam[0x01C7u] = 0x00u;
        ecRam[0x010Du] = 0x93u;      // W790 unpopulated thermal sentinel (147 C!)
        if (discoverPch0780) {
            smbBase = 0x0780u;
            extraPci[pciKey(0u, 0x1Fu, 4u, 0x00u)] = 0x7AA38086u;
            extraPci[pciKey(0u, 0x1Fu, 4u, 0x04u)] = 0x00000003u;
            extraPci[pciKey(0u, 0x1Fu, 4u, 0x08u)] = 0x0C050011u;
            extraPci[pciKey(0u, 0x1Fu, 4u, 0x20u)] = 0x00000781u;
        }
        if (populateImc) {
            extraPci[pciKey(0xFEu, 0u, 1u, 0x00u)] = 0x32518086u;
            extraPci[pciKey(0xFEu, 0u, 1u, 0xD0u)] = 0x000001BFu; // 0xDF800000
            extraPci[pciKey(0xFEu, 0u, 1u, 0xD8u)] = 0x805FE280u; // MC0: 0xDFA80000
            extraPci[pciKey(0xFEu, 0u, 1u, 0xDCu)] = 0x806FE300u; // MC1: 0xDFB00000
            extraPci[pciKey(0xFEu, 0u, 1u, 0xE0u)] = 0x807FE380u; // MC2: 0xDFB80000
            extraPci[pciKey(0xFEu, 0u, 1u, 0xE4u)] = 0x808FE400u; // MC3: 0xDFC00000
            mmio[0xDFA80000ULL + 0x2080Cu] = 0x00028091u; // MC0 Ch0 Slot0: 1R
            mmio[0xDFA80000ULL + 0x20810u] = 0x00030000u;
            mmio[0xDFA80000ULL + 0x2880Cu] = 0x0003000Cu;
            mmio[0xDFA80000ULL + 0x20EF8u] = 0x00300F0Du; // close_pg=1, ecc=1, normal=1
            mmio[0xDFB00000ULL + 0x2080Cu] = 0xFFFFFFFFu;
            mmio[0xDFB00000ULL + 0x20EF8u] = 0xFFFFFFFFu; // MC1 clock-gated
            mmio[0xDFB80000ULL + 0x2080Cu] = 0x00009190u; // MC2 Ch0 Slot0: 2R
            mmio[0xDFB80000ULL + 0x20810u] = 0x00030000u;
            mmio[0xDFB80000ULL + 0x2880Cu] = 0x0003000Cu;
            mmio[0xDFB80000ULL + 0x20EF8u] = 0x00300F0Du;
            mmio[0xDFC00000ULL + 0x2080Cu] = 0xFFFFFFFFu;
            mmio[0xDFC00000ULL + 0x20EF8u] = 0xFFFFFFFFu; // MC3 clock-gated
        }
        intelEfa0Touches = 0u;
        customSmbTouches = 0u;
        pci48Reads = 0u;
        mmioReadCount = 0u;
        mmioWriteCount = 0u;
        ecReadCount = 0u;
        ecWriteCount = 0u;
        msrReadCount = 0u;
        msrWriteCount = 0u;
    }

    // AMD UMC SMN (0xe0/0xe4) simulation + Intel MCHBAR/MMIO/EC/MSR audit counters
    std::uint32_t smnIndex = 0u;
    std::map<std::uint32_t, std::uint32_t> smnRegs;
    unsigned smnE0Writes = 0u;
    unsigned smnE4Writes = 0u;
    unsigned pci48Reads = 0u;
    unsigned mmioReadCount = 0u;
    unsigned mmioWriteCount = 0u;
    unsigned ecReadCount = 0u;
    unsigned ecWriteCount = 0u;
    unsigned msrReadCount = 0u;
    unsigned msrWriteCount = 0u;

    void enableAmdAm5Host(std::uint16_t discoveredBase = 0x0B00u) {
        amdAm5Mode = true;
        amdCpuid = true;
        pci000Id = 0x14d81022u; // AMD AM5 root complex (vendor 0x1022)
        pci020Id = 0x790b1022u; // AMD FCH SMBus controller (PCI 0:20.0)
        // Live 9950X3D2 PCI 0x48/0x4C values that previously produced invalid MCHBAR 0x0080000000013000
        mchbar = 0x0080000000000080ULL;
        mmio[0xFED80300ULL] = static_cast<std::uint64_t>(discoveredBase) | 0x01ULL;
        fchState.clear();
        fchSmbOps.clear();
        fchState[discoveredBase] = FchSmbState();
        fchState[0x0B20u] = FchSmbState();
        intelEfa0Touches = 0u;
        pci48Reads = 0u;
        mmioReadCount = 0u;
        mmioWriteCount = 0u;
        ecReadCount = 0u;
        ecWriteCount = 0u;
        msrReadCount = 0u;
        msrWriteCount = 0u;
    }

    void seedLiveGraniteUmcBanks() {
        smnRegs.clear();
        for (unsigned bank = 0u; bank < 2u; ++bank) {
            const std::uint32_t base = 0x50000u + bank * 0x100000u;
            smnRegs[base + 0x200u] = 0x00050c80u; // 3200 MHz (6400 MT/s), GDM=1, Cmd2t=0
            smnRegs[base + 0x204u] = 0x26263a20u; // tCL=32, tRAS=58, tRCDRD=38, tRCDWR=38
            smnRegs[base + 0x208u] = 0x0026009cu; // tRP=38, tRC=156
            smnRegs[base + 0x20Cu] = 0x18001008u; // tRTP=24, tRRD_L=16, tRRD_S=8
            smnRegs[base + 0x210u] = 0x00000020u; // tFAW=32
            smnRegs[base + 0x214u] = 0x0020081eu; // tWTR_L=32, tWTR_S=8, tCWL=30
            smnRegs[base + 0x218u] = 0x00000060u; // tWR=96
            smnRegs[base + 0x230u] = 0x00c0ffffu; // tREFI=65535
            smnRegs[base + 0x260u] = 0x00c00138u; // slot 0 unpopulated default (0x138)
            smnRegs[base + 0x264u] = 0x00c00138u; // slot 1 unpopulated default (0x138)
            smnRegs[base + 0x268u] = 0x020003b0u; // slot 2 populated (A2/B2): tRFC=944, tRFC2=512
            smnRegs[base + 0x2C8u] = 0x000001a0u; // tRFCsb=416
        }
    }

    // SPD5118 device at 0xA0 (or multi-address list when useSpdAddrList == true)
    std::uint8_t spdAddr = 0xA0u;
    bool useSpdAddrList = false;
    std::vector<std::uint8_t> spdAddrs;
    std::uint8_t lastSpdNvmReadAddr = 0u;
    bool spdBiosWpLocked = false;
    std::array<std::uint8_t, 64> spdMr;
    std::array<std::uint8_t, 1024> spdNvm;

    bool hasSpdDevice(std::uint8_t devAddr) const {
        if (!useSpdAddrList) return devAddr == spdAddr;
        for (std::size_t i = 0; i < spdAddrs.size(); ++i) {
            if (spdAddrs[i] == devAddr) return true;
        }
        return false;
    }

    // PMIC devices (e.g. 0x90, 0x92)
    std::map<std::uint8_t, std::array<std::uint8_t, 256>> pmicRegs;
    std::map<std::uint8_t, std::map<std::uint8_t, std::uint8_t>> pmicAdcByMux;

    // CKD device at 0xB0
    std::uint8_t ckdAddr = 0xB0u;
    std::array<std::uint8_t, 256> ckdRegs;

    // RCD device at 0xB2 (JESD82-511 byte stream state machine)
    std::uint8_t rcdAddr = 0xB2u;
    Ddr5RcdSnapshot rcdSnap;
    std::array<std::uint16_t, 8> rcdErrA;
    std::array<std::uint16_t, 8> rcdErrB;
    unsigned rcdErrCursor[2];
    std::vector<std::uint8_t> rcdTxBuf;
    std::vector<std::uint8_t> rcdRxQueue;
    std::size_t rcdRxPos = 0u;
    std::uint8_t lastRcdRw04Written = 0xFFu;
    bool sawRcdRw04Write = false;
    std::uint8_t lastRcdCmd = 0x00u;

    // Banked EC (0x66/0x62)
    std::uint8_t ecBank = 0u;
    std::uint8_t ecPendingCmd = 0u;
    int ecArgState = 0; // 0=idle, 1=expect_reg, 2=expect_data
    std::uint8_t ecReg = 0u;
    bool ecObf = false;
    std::uint8_t ecOutByte = 0u;
    std::map<std::uint16_t, std::uint8_t> ecRam; // (bank << 8) | off

    // PCI + MMIO + MSR
    std::uint64_t mchbar = 0x00000001FED10000ULL;
    std::uint64_t gnrMcBar = 0x0000000200000000ULL;
    std::map<std::uint64_t, std::uint64_t> mmio;
    std::map<std::uint32_t, std::uint64_t> msr;
    std::map<std::uint16_t, std::uint32_t> ocmbRegs; // (target << 8) | reg
    std::uint8_t sagvPoint = 1u;
    unsigned ocmbWriteCount = 0u;

    // Critical 0xCF9 safety audit log
    std::vector<std::pair<int, std::uint32_t>> cf9Writes;

    MockDdr5Backend() {
        const Ddr5SpdImage spd = makeValidDdr5SpdImage();
        spdMr = spd.mrRegs;
        spdNvm = spd.eeprom;
        ckdRegs.fill(0u);
        for (std::size_t i = 0; i < kDdr5CkdRegCount; ++i) {
            ckdRegs[kDdr5CkdRegOffsets[i]] = static_cast<std::uint8_t>(0x10u + i);
        }
        initPmic(0x90u, 0x78u); // 1100 mV
        initPmic(0x92u, 0x78u);

        rcdSnap.chCommon[0][0] = 0x3Au;
        rcdSnap.chCommon[0][1] = 0x11u;
        rcdSnap.chCommon[0][2] = 0x22u;
        rcdSnap.chCommon[0][3] = 0x33u;
        rcdSnap.chCommon[1][0] = 0x5Cu;
        for (std::size_t i = 0; i < 8u; ++i) {
            rcdErrA[i] = static_cast<std::uint16_t>(i + 1u);
            rcdErrB[i] = static_cast<std::uint16_t>((i + 1u) * 10u);
        }
        rcdErrCursor[0] = 0u;
        rcdErrCursor[1] = 0u;

        // EC defaults for DIMM Flex & EC_PMIC2
        ecRam[0x01C1u] = 0x01u; // enabled
        ecRam[0x01C5u] = 0x01u; // activeLevel = 2
        ecRam[0x01C6u] = 45u;   // L1
        ecRam[0x01C7u] = 55u;   // L2
        ecRam[0x0102u] = 41u;   // ADL/ARL non-STRIX temp
        ecRam[0x0105u] = 43u;   // ARL STRIX temp
        ecRam[0x010Du] = 44u;   // NVL temp
        ecRam[0x0170u] = 0x81u; // vboot_done + pwrgd
        ecRam[0x0178u] = 0x03u; // preserve bits [1:0]
        ecRam[0x017Au] = 0x01u; // ren_hack active on slot 0

        // MMIO defaults for NVL/ARL & GNR
        mmio[mchbar + 0x13D98u] = 0x00001F40u; // 8000 MT/s sample word
        mmio[mchbar + 0x0E088u] = 0x01000101u; // NVL ODT(bit8)+GD(bit0) + ARL ODT(bit24)
        mmio[mchbar + 0x05DA0u] = sagvPoint;
        mmio[mchbar + 0x05DA4u] = 0x00000000u;
        mmio[0xFED10000ULL + 0x100u] = 0xCAFEBABEu;
        for (std::size_t i = 0; i < 4u; ++i) {
            mmio[gnrMcBar + 0x3F10u + 4u * i] = 0x1000u + static_cast<std::uint32_t>(i);
            mmio[gnrMcBar + 0x3F30u + 4u * i] = 0x2000u + static_cast<std::uint32_t>(i);
            mmio[gnrMcBar + 0x3F40u + 4u * i] = 0x3000u + static_cast<std::uint32_t>(i);
        }
        ocmbRegs[0x0002u] = 0x00000000u; // CR raw 0 -> formatted "1"
        msr[0x150u] = 0x00000000ULL;
    }

    void initPmic(std::uint8_t addr, std::uint8_t swaByte) {
        std::array<std::uint8_t, 256> regs;
        regs.fill(0u);
        regs[0x3Cu] = 0x80u; // Renesas
        regs[0x3Du] = 0xB3u;
        regs[0x2Fu] = 0x04u; // Unlocked (secureMode = false)
        regs[0x2Bu] = 0x42u; // v18=1800, v10=1000
        regs[0x21u] = swaByte;
        regs[0x25u] = swaByte;
        regs[0x27u] = 0x78u; // 1800 mV
        regs[0x29u] = 0x00u; // 750 kHz
        regs[0x2Au] = 0x00u;
        regs[0x1Au] = 0xAAu; // Distinct R1A to verify H06 never clobbers R1B
        regs[0x1Bu] = 0x54u;
        regs[0x0Cu] = 0x10u; // 2.0 A
        regs[0x0Eu] = 0x08u; // 1.0 A
        regs[0x0Fu] = 0x04u; // 0.5 A
        regs[0x33u] = 0x20u; // 85C
        pmicRegs[addr] = regs;

        pmicAdcByMux[addr][0xA8u] = 71u; // VIN_BULK ~4970 mV
        pmicAdcByMux[addr][0xC0u] = 120u; // V18 1800 mV
        pmicAdcByMux[addr][0xC8u] = 67u;  // V10 1005 mV
        pmicAdcByMux[addr][0x80u] = 73u;  // SWA 1095 mV
        pmicAdcByMux[addr][0x90u] = 73u;  // SWB 1095 mV
        pmicAdcByMux[addr][0x98u] = 120u; // SWC 1800 mV
    }

    Backend backend(Space) const override { return Backend::Module; }

    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        CpuIdReply r;
        if (amdCpuid && leaf == 0x00000000u) {
            r.words[0] = 0x00000010u;
            r.words[1] = 0x68747541u; // "Auth"
            r.words[3] = 0x69746e65u; // "enti"
            r.words[2] = 0x444d4163u; // "cAMD"
        } else if (intelCpuid && leaf == 0x00000000u) {
            r.words[0] = 0x00000020u;
            r.words[1] = 0x756e6547u; // "Genu"
            r.words[3] = 0x49656e69u; // "ineI"
            r.words[2] = 0x6c65746eu; // "ntel"
        } else if (leaf == 0x00000001u && cpuidLeaf1Eax != 0u) {
            r.words[0] = cpuidLeaf1Eax;
        }
        return r;
    }

    Reply execute(const Request &req) override {
        Reply r;
        switch (req.space) {
        case Space::Io:
            handleIo(req, r);
            break;
        case Space::Memory:
            handleMem(req, r);
            break;
        case Space::Pci:
            handlePci(req, r);
            break;
        case Space::Msr:
            handleMsr(req, r);
            break;
        case Space::Ec:
            r.error = -ENOTSUP;
            break;
        }
        return r;
    }

private:
    void handleSmbusDeviceRead(std::uint8_t devAddr, std::uint8_t reg, bool &acked, std::uint8_t &val) {
        acked = false;
        val = 0u;
        if (hasSpdDevice(devAddr)) {
            acked = true;
            if ((reg & 0x80u) == 0u) {
                val = (reg < 64u) ? spdMr[reg] : 0u;
            } else {
                lastSpdNvmReadAddr = devAddr;
                const std::size_t off =
                    static_cast<std::size_t>(spdMr[0x0Bu] & 0x07u) * 128u +
                    static_cast<std::size_t>(reg & 0x7Fu);
                val = (off < 1024u) ? spdNvm[off] : 0u;
            }
            return;
        }
        if (pmicRegs.count(devAddr) != 0u) {
            acked = true;
            if (reg == 0x31u) {
                const std::uint8_t mux = static_cast<std::uint8_t>(pmicRegs[devAddr][0x30u] & 0xF8u);
                const auto it = pmicAdcByMux[devAddr].find(mux);
                val = (it != pmicAdcByMux[devAddr].end()) ? it->second : 0u;
            } else {
                val = pmicRegs[devAddr][reg];
            }
            return;
        }
        if (devAddr == ckdAddr) {
            acked = true;
            val = ckdRegs[reg];
            return;
        }
        if (devAddr == rcdAddr) {
            acked = true;
            if (rcdRxPos < rcdRxQueue.size()) {
                val = rcdRxQueue[rcdRxPos++];
            } else {
                val = 0u;
            }
            return;
        }
    }

    void handleRcdWriteByte(std::uint8_t cmd, std::uint8_t data) {
        // JESD82-511 framing: 0x80/0x8C start, 0x00/0x0C continue, 0x40/0x4C stop
        if (cmd == 0x80u || cmd == 0x8Cu) {
            rcdTxBuf.clear();
            rcdTxBuf.push_back(cmd);
            rcdTxBuf.push_back(data);
            return;
        }
        rcdTxBuf.push_back(data);
        if (cmd == 0x40u && rcdTxBuf.size() == 5u && rcdTxBuf[0] == 0x80u) {
            // Read address setup: [0x80, 0x00, ch, page, reg]
            const std::uint8_t ch = rcdTxBuf[2];
            const std::uint8_t pg = rcdTxBuf[3];
            const std::uint8_t reg = rcdTxBuf[4];
            rcdRxQueue.clear();
            rcdRxPos = 0u;
            rcdRxQueue.push_back(0x04u); // header byte
            if (ch < 2u && pg == 2u && reg == 0x60u) {
                const unsigned idx = rcdErrCursor[ch] % 8u;
                rcdErrCursor[ch] = (rcdErrCursor[ch] + 1u) % 8u;
                const std::uint16_t errVal = (ch == 0u) ? rcdErrA[idx] : rcdErrB[idx];
                // JESD82-511 MSB-first wire order: b3, b2, b1, b0
                rcdRxQueue.push_back(0u);
                rcdRxQueue.push_back(0u);
                rcdRxQueue.push_back(static_cast<std::uint8_t>((errVal >> 8u) & 0xFFu));
                rcdRxQueue.push_back(static_cast<std::uint8_t>(errVal & 0xFFu));
            } else if (ch < 2u && pg == 0u && reg < 96u) {
                for (int k = 3; k >= 0; --k) {
                    const std::size_t idx = static_cast<std::size_t>(reg) + static_cast<std::size_t>(k);
                    rcdRxQueue.push_back(idx < 96u ? rcdSnap.chCommon[ch][idx] : 0u);
                }
            } else if (ch < 2u && pg < 6u && reg >= 0x60u && reg < 0x80u) {
                for (int k = 3; k >= 0; --k) {
                    const std::size_t idx = static_cast<std::size_t>(reg - 0x60u) + static_cast<std::size_t>(k);
                    rcdRxQueue.push_back(idx < 32u ? rcdSnap.chPaged[ch][pg][idx] : 0u);
                }
            } else {
                for (std::size_t k = 0; k < 4u; ++k) rcdRxQueue.push_back(0u);
            }
            return;
        }
        if (cmd == 0x4Cu && rcdTxBuf.size() == 9u && rcdTxBuf[0] == 0x8Cu) {
            // Write DWORD: [0x8C, 0x00, ch, page, reg, d3, d2, d1, d0]
            const std::uint8_t ch = rcdTxBuf[2];
            const std::uint8_t pg = rcdTxBuf[3];
            const std::uint8_t reg = rcdTxBuf[4];
            const std::uint8_t d[4] = {rcdTxBuf[8], rcdTxBuf[7], rcdTxBuf[6], rcdTxBuf[5]};
            if (ch < 2u && pg == 0u && reg == 0x04u) {
                sawRcdRw04Write = true;
                lastRcdRw04Written = d[0];
                lastRcdCmd = d[0];
            }
            if (ch < 2u && pg == 0u && reg < 96u) {
                for (std::size_t k = 0; k < 4u; ++k) {
                    if (static_cast<std::size_t>(reg) + k < 96u) {
                        rcdSnap.chCommon[ch][reg + k] = d[k];
                    }
                }
            } else if (ch < 2u && pg < 6u && reg >= 0x60u && reg < 0x80u) {
                for (std::size_t k = 0; k < 4u; ++k) {
                    if (static_cast<std::size_t>(reg - 0x60u) + k < 32u) {
                        rcdSnap.chPaged[ch][pg][(reg - 0x60u) + k] = d[k];
                    }
                }
            }
        }
    }

    void handleSmbusDeviceWrite(std::uint8_t devAddr, std::uint8_t reg, std::uint8_t val, bool &acked) {
        acked = false;
        if (hasSpdDevice(devAddr)) {
            acked = true;
            if (spdBiosWpLocked) return;
            if ((reg & 0x80u) == 0u) {
                if (reg < 64u) spdMr[reg] = val;
            } else {
                const std::size_t off =
                    static_cast<std::size_t>(spdMr[0x0Bu] & 0x07u) * 128u +
                    static_cast<std::size_t>(reg & 0x7Fu);
                if (off < 1024u) spdNvm[off] = val;
            }
            return;
        }
        if (pmicRegs.count(devAddr) != 0u) {
            acked = true;
            pmicRegs[devAddr][reg] = val;
            return;
        }
        if (devAddr == ckdAddr) {
            acked = true;
            ckdRegs[reg] = val;
            return;
        }
        if (devAddr == rcdAddr) {
            acked = true;
            ++rcdWriteByteCount;
            handleRcdWriteByte(reg, val);
            return;
        }
    }

    void handleIo(const Request &req, Reply &r) {
        const std::uint16_t port = static_cast<std::uint16_t>(req.address);
        // CRITICAL: record ANY write to 0x0CF9
        if (port == 0x0CF9u && req.write) {
            cf9Writes.push_back(std::make_pair(req.width, static_cast<std::uint32_t>(req.value)));
            return;
        }

        // Banked EC 0x66 / 0x62
        if (port == 0x66u) {
            if (!req.write) {
                ++ecReadCount;
                r.value = ecObf ? 0x01u : 0x00u; // IBF always clear
            } else {
                ++ecWriteCount;
                const std::uint8_t cmd = static_cast<std::uint8_t>(req.value & 0xFFu);
                if (cmd == 0x80u || cmd == 0x81u) {
                    ecPendingCmd = cmd;
                    ecArgState = 1;
                }
            }
            return;
        }
        if (port == 0x62u) {
            if (!req.write) {
                ++ecReadCount;
                r.value = ecOutByte;
                ecObf = false;
            } else {
                ++ecWriteCount;
                const std::uint8_t v = static_cast<std::uint8_t>(req.value & 0xFFu);
                if (ecArgState == 1) {
                    ecReg = v;
                    if (ecPendingCmd == 0x80u) {
                        const std::uint16_t key =
                            static_cast<std::uint16_t>((static_cast<unsigned>(ecBank) << 8u) | ecReg);
                        const auto it = ecRam.find(key);
                        ecOutByte = (it != ecRam.end()) ? it->second : 0u;
                        ecObf = true;
                        ecArgState = 0;
                    } else {
                        ecArgState = 2;
                    }
                } else if (ecArgState == 2) {
                    if (ecReg == 0xFFu) {
                        ecBank = v;
                    } else {
                        const std::uint16_t key =
                            static_cast<std::uint16_t>((static_cast<unsigned>(ecBank) << 8u) | ecReg);
                        ecRam[key] = v;
                    }
                    ecArgState = 0;
                }
            }
            return;
        }

        // AMD FCH SMBus (PIIX4 Port I/O at 0x0B00 / 0x0B20) when amdAm5Mode is active
        if (amdAm5Mode) {
            if (port >= 0xEFA0u && port < 0xEFB0u) {
                ++intelEfa0Touches;
                if (!req.write) {
                    // Physical AMD AM5 board reads 0xFF on unmapped Intel 0xEFA0 -> HOST_BUSY=1 -> -EBUSY!
                    r.value = 0xFFu;
                }
                return;
            }
            for (auto it = fchState.begin(); it != fchState.end(); ++it) {
                const std::uint16_t base = it->first;
                if (port >= base && port < static_cast<std::uint16_t>(base + 8u)) {
                    ++fchSmbOps[base];
                    FchSmbState &st = it->second;
                    const std::uint8_t off = static_cast<std::uint8_t>(port - base);
                    if (!req.write) {
                        if (off == 0x00u) r.value = st.sts;
                        else if (off == 0x05u) r.value = st.d0;
                        else if (off == 0x06u) r.value = st.d1;
                        else r.value = 0u;
                        return;
                    }
                    const std::uint8_t v = static_cast<std::uint8_t>(req.value & 0xFFu);
                    if (off == 0x00u) {
                        st.sts = static_cast<std::uint8_t>(st.sts & static_cast<std::uint8_t>(~v));
                    } else if (off == 0x03u) {
                        st.cmd = v;
                    } else if (off == 0x04u) {
                        st.add = v;
                    } else if (off == 0x05u) {
                        st.d0 = v;
                    } else if (off == 0x06u) {
                        st.d1 = v;
                    } else if (off == 0x02u && (v & 0x40u) != 0u) {
                        const std::uint8_t proto = static_cast<std::uint8_t>((v >> 2u) & 0x07u);
                        const std::uint8_t devAddr = static_cast<std::uint8_t>(st.add & 0xFEu);
                        const bool isReadBit = ((st.add & 0x01u) != 0u);
                        bool acked = false;
                        if (proto == 1u) {
                            if (isReadBit) {
                                handleSmbusDeviceRead(devAddr, 0x00u, acked, st.d0);
                            } else {
                                handleSmbusDeviceWrite(devAddr, st.cmd, 0x00u, acked);
                            }
                        } else if (proto == 2u) {
                            if (isReadBit) {
                                handleSmbusDeviceRead(devAddr, st.cmd, acked, st.d0);
                            } else {
                                handleSmbusDeviceWrite(devAddr, st.cmd, st.d0, acked);
                            }
                        } else if (proto == 3u) {
                            if (isReadBit) {
                                handleSmbusDeviceRead(devAddr, st.cmd, acked, st.d0);
                                if (acked) {
                                    handleSmbusDeviceRead(devAddr, static_cast<std::uint8_t>(st.cmd + 1u),
                                                          acked, st.d1);
                                }
                            } else {
                                handleSmbusDeviceWrite(devAddr, st.cmd, st.d0, acked);
                                if (acked) {
                                    handleSmbusDeviceWrite(devAddr, static_cast<std::uint8_t>(st.cmd + 1u),
                                                           st.d1, acked);
                                }
                            }
                        }
                        st.sts = acked ? 0x02u : 0x04u; // INTR or DEV_ERR
                    }
                    return;
                }
            }
            r.error = -ENODEV;
            return;
        }

        // PCH SMBus at smbBase .. smbBase + 0x0F (track unmapped 0xEFA0 touches when relocated)
        if (smbBase != 0xEFA0u && port >= 0xEFA0u && port < 0xEFB0u) {
            ++intelEfa0Touches;
            if (!req.write) r.value = 0xFFu;
            return;
        }
        if (port >= smbBase && port < static_cast<std::uint16_t>(smbBase + 0x10u)) {
            if (smbBase == 0xEFA0u) ++intelEfa0Touches;
            else ++customSmbTouches;
            const std::uint8_t off = static_cast<std::uint8_t>(port - smbBase);
            if (!req.write) {
                if (off == 0x00u) r.value = smbSts;
                else if (off == 0x05u) r.value = smbD0;
                else if (off == 0x06u) r.value = smbD1;
                else r.value = 0u;
                return;
            }
            const std::uint8_t v = static_cast<std::uint8_t>(req.value & 0xFFu);
            if (off == 0x00u) {
                smbSts = static_cast<std::uint8_t>(smbSts & static_cast<std::uint8_t>(~v));
            } else if (off == 0x04u) {
                smbSa = v;
            } else if (off == 0x03u) {
                smbCmd = v;
            } else if (off == 0x05u) {
                smbD0 = v;
            } else if (off == 0x06u) {
                smbD1 = v;
            } else if (off == 0x02u && (v & 0x40u) != 0u) {
                const std::uint8_t proto = static_cast<std::uint8_t>(v & 0x1Cu);
                const std::uint8_t devAddr = static_cast<std::uint8_t>(smbSa & 0xFEu);
                const bool isReadBit = ((smbSa & 0x01u) != 0u);
                bool acked = false;
                if (proto == 0x10u) {
                    // Intel Process-Call write quirk (0x50 = START | 0x10)
                    handleSmbusDeviceWrite(devAddr, smbCmd, smbD0, acked);
                } else if (proto == 0x00u || proto == 0x04u) {
                    // Quick / Byte probe
                    std::uint8_t dummy = 0u;
                    handleSmbusDeviceRead(devAddr, 0x00u, acked, dummy);
                } else if (proto == 0x08u) {
                    // Byte Data read or write
                    if (isReadBit) {
                        handleSmbusDeviceRead(devAddr, smbCmd, acked, smbD0);
                    } else {
                        handleSmbusDeviceWrite(devAddr, smbCmd, smbD0, acked);
                    }
                }
                smbSts = acked ? 0x02u : 0x04u; // INTR or DEV_ERR
            }
            return;
        }
        r.error = -ENODEV;
    }

    void handlePci(const Request &req, Reply &r) {
        if (req.bus == 0u && req.device == 0u && req.function == 0u) {
            if (req.write) {
                if (req.address == 0xE0u) {
                    ++smnE0Writes;
                    smnIndex = static_cast<std::uint32_t>(req.value);
                    return;
                }
                if (req.address == 0xE4u) {
                    ++smnE4Writes;
                    return;
                }
                return;
            }
            if (req.address == 0x00u) {
                r.value = pci000Id;
                return;
            }
            if (req.address == 0x48u) {
                ++pci48Reads;
                r.value = static_cast<std::uint32_t>(mchbar & 0xFFFFFFFFULL) | (amdAm5Mode ? 0u : 1u);
                return;
            }
            if (req.address == 0x4Cu) {
                ++pci48Reads;
                r.value = static_cast<std::uint32_t>(mchbar >> 32u);
                return;
            }
            if (req.address == 0xE4u) {
                const auto it = smnRegs.find(smnIndex);
                r.value = (it != smnRegs.end()) ? it->second : 0xFFFFFFFFu;
                return;
            }
        }
        if (!req.write && req.bus == 0u && req.device == 0x14u && req.function == 0u &&
            req.address == 0x00u) {
            r.value = pci020Id;
            return;
        }
        if (!req.write) {
            const auto it = extraPci.find(
                pciKey(req.bus, req.device, req.function, static_cast<std::uint16_t>(req.address)));
            if (it != extraPci.end()) {
                r.value = it->second;
                return;
            }
        }
        r.value = 0xFFFFFFFFu;
    }

    void handleMem(const Request &req, Reply &r) {
        if (!req.write) {
            ++mmioReadCount;
            const auto it = mmio.find(req.address);
            r.value = (it != mmio.end()) ? it->second : 0u;
            return;
        }
        ++mmioWriteCount;
        mmio[req.address] = req.value;
        if (req.address == mchbar + 0x5DA4u) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(req.value & 0xFFFFFFFFULL);
            if (cmd == 0x80000022u) {
                mmio[mchbar + 0x5DA0u] = sagvPoint;
            } else if (cmd == 0x80000122u) {
                sagvPoint = static_cast<std::uint8_t>(mmio[mchbar + 0x5DA0u] & 0xFFu);
            }
            mmio[mchbar + 0x5DA4u] = cmd & 0x7FFFFFFFu; // Clear RUN_BUSY immediately
        }
    }

    void handleMsr(const Request &req, Reply &r) {
        const std::uint32_t reg = static_cast<std::uint32_t>(req.address);
        if (!req.write) {
            ++msrReadCount;
            const auto it = msr.find(reg);
            r.value = (it != msr.end()) ? it->second : 0u;
            return;
        }
        ++msrWriteCount;
        if (reg == 0x150u) {
            const std::uint32_t hi = static_cast<std::uint32_t>(req.value >> 32u);
            const std::uint32_t lo = static_cast<std::uint32_t>(req.value & 0xFFFFFFFFULL);
            const std::uint8_t op = static_cast<std::uint8_t>(hi & 0xFFu);
            const std::uint8_t mbReg = static_cast<std::uint8_t>((hi >> 8u) & 0xFFu);
            const std::uint8_t target = static_cast<std::uint8_t>((hi >> 16u) & 0xFFu);
            const std::uint16_t key =
                static_cast<std::uint16_t>((static_cast<unsigned>(target) << 8u) | mbReg);
            if (op == 0x1Eu) {
                const auto it = ocmbRegs.find(key);
                msr[0x150u] = (it != ocmbRegs.end()) ? static_cast<std::uint64_t>(it->second) : 0ULL;
            } else if (op == 0x1Fu) {
                ++ocmbWriteCount;
                ocmbRegs[key] = lo;
                msr[0x150u] = static_cast<std::uint64_t>(lo);
            } else {
                msr[0x150u] = req.value;
            }
            return;
        }
        msr[reg] = req.value;
    }
};

struct BorrowedBackend final : public HardwareBackend {
    MockDdr5Backend &ref;
    explicit BorrowedBackend(MockDdr5Backend &r) : ref(r) {}
    Reply execute(const Request &req) override { return ref.execute(req); }
    CpuIdReply cpuid(unsigned c, std::uint32_t l, std::uint32_t s) override {
        return ref.cpuid(c, l, s);
    }
    Backend backend(Space s) const override { return ref.backend(s); }
};

struct RunResult {
    int code = -1;
    std::string json;
    unsigned opened = 0u;
};

RunResult runCmd(MockDdr5Backend &dev, const std::vector<std::string> &args) {
    RunResult res;
    std::ostringstream out;
    res.code = runR9D10Command(args, out, [&]() -> std::unique_ptr<HardwareBackend> {
        ++res.opened;
        return std::unique_ptr<HardwareBackend>(new BorrowedBackend(dev));
    });
    res.json = out.str();
    // Every CLI output must be valid bounded JSON!
    const capture_json::Json parsed = capture_json::Parser(res.json, 262144u, 32768u).parse();
    CHECK(parsed.kind == capture_json::Json::Object);
    CHECK(parsed.has("schema_version") && parsed.has("command") && parsed.has("ok") &&
          parsed.has("error") && parsed.has("data"));
    return res;
}

void testApiAndCatalogParity() {
    CHECK(isR9D10Command("r9-ddr5-mem"));
    CHECK(!isR9D10Command("r9-i3c"));
    CHECK(!isR9D10Command(""));

    const char *help = r9D10HelpAppendix();
    CHECK(help != nullptr);
    const std::string helpStr(help);
    CHECK(helpStr.find("r9-ddr5-mem") != std::string::npos);
    CHECK(helpStr.find("--apply") != std::string::npos);
    CHECK(helpStr.find("--allow-hard-reset") != std::string::npos);
    CHECK(helpStr.find("[--addr 0xA0|auto]") != std::string::npos);
    CHECK(helpStr.find("[--addr 0x90|auto") != std::string::npos);
    CHECK(helpStr.find("pmic-raw    [--addr 0x90|auto]") != std::string::npos);
    CHECK(helpStr.find("[--platform auto|amd|nvl|arl|gnr|spr]") != std::string::npos);
    CHECK(helpStr.find("auto|amd|amd-fch-smb|intel|mb-smb|ec-smbus|nvl-i2c|i2c-dev") != std::string::npos);

    const R9ParityEntry *entry = findR9ParityByCliCommand("r9-ddr5-mem");
    CHECK(entry != nullptr);
    CHECK(entry->domain == "D10");
    CHECK(entry->safety == R9WriteSafety::ExplicitApplyConfirm);
    CHECK(entry->cliSubcommands.size() == 14u);
    for (std::size_t i = 0; i < entry->cliSubcommands.size(); ++i) {
        CHECK(helpStr.find(entry->cliSubcommands[i]) != std::string::npos);
    }

    MockDdr5Backend dev;
    RunResult r = runCmd(dev, {"r9-ddr5-mem"});
    CHECK(r.code == 2 && r.opened == 0u);
    r = runCmd(dev, {"r9-ddr5-mem", "no-such-sub"});
    CHECK(r.code == 2 && r.opened == 0u);
    r = runCmd(dev, {"other-cmd", "spd-read"});
    CHECK(r.code == 2 && r.opened == 0u);
}

void testSpdSubcommands() {
    MockDdr5Backend dev;
    const std::string binPath = makeTempPath("spd_read.bin");
    const std::string capPath = makeTempPath("spd_cap.json");
    TempFileGuard g1(binPath);
    TempFileGuard g2(capPath);

    // 1. spd-read (live Intel PCH SMBus + --check-wp + --dump-hex + --out)
    RunResult r = runCmd(dev, {
        "r9-ddr5-mem", "spd-read", "--addr", "0xA0", "--bus", "intel",
        "--check-wp", "--dump-hex", "--out", binPath
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"progress_percent\":100") != std::string::npos);
    CHECK(r.json.find("\"pmic_pair_addr\":\"0x90\"") != std::string::npos);
    CHECK(r.json.find("\"bios_write_enabled\":true") != std::string::npos);
    CHECK(r.json.find("\"crc_valid\":true") != std::string::npos);

    // 1b. spd-read via generic mb-smb with --release-ec-mux; non-AMD host rejects --bus amd cleanly
    dev.ecRam[0x0040u] = 0x55u;
    r = runCmd(dev, {"r9-ddr5-mem", "spd-read", "--addr", "0xA0", "--bus", "mb-smb", "--release-ec-mux"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(dev.ecRam[0x0040u] == 0x00u);

    const unsigned efa0Before = dev.intelEfa0Touches;
    r = runCmd(dev, {"r9-ddr5-mem", "spd-read", "--addr", "0xA0", "--bus", "amd"});
    CHECK(r.code == 3 && r.opened == 1u);
    CHECK(dev.intelEfa0Touches == efa0Before);

    // 2. spd-decode (pure offline: 0x450 bin, raw hex, XMP H18 name, capture)
    r = runCmd(dev, {"r9-ddr5-mem", "spd-decode", "--file", binPath});
    CHECK(r.code == 0 && r.opened == 0u);
    CHECK(r.json.find("\"bin_format\":\"ddr5_spd_bin_0x450\"") != std::string::npos);
    CHECK(r.json.find("\"crc_valid\":true") != std::string::npos);

    r = runCmd(dev, {"r9-ddr5-mem", "spd-decode", "--xmp-name", "XMP;1`OK"});
    CHECK(r.code == 0 && r.opened == 0u);
    CHECK(r.json.find("\"decoded_xmp_name\":\"XMP;1`OK\"") != std::string::npos);

    // 2b. spd-decode raw hex EEPROM bytes offline
    {
        const Ddr5SpdImage img = makeValidDdr5SpdImage();
        static const char kHex[] = "0123456789abcdef";
        std::string rawHex;
        rawHex.reserve(img.eeprom.size() * 2u);
        for (std::size_t i = 0; i < img.eeprom.size(); ++i) {
            rawHex.push_back(kHex[(img.eeprom[i] >> 4u) & 0x0Fu]);
            rawHex.push_back(kHex[img.eeprom[i] & 0x0Fu]);
        }
        r = runCmd(dev, {"r9-ddr5-mem", "spd-decode", "--hex", rawHex});
        CHECK(r.code == 0 && r.opened == 0u);
        CHECK(r.json.find("\"bin_format\":\"raw_spd_eeprom\"") != std::string::npos);
        CHECK(r.json.find("\"crc_valid\":true") != std::string::npos);
    }

    writeFileText(capPath,
                  "{\"schema\":1,\"pci_vendor\":32902,\"board\":\"global\",\"action\":\"s06-ddr5-spd-decode\","
                  "\"inputs\":{\"policy\":\"safe\",\"has_xmp3\":true,\"xmp_name\":\"XMP;1\"}}");
    r = runCmd(dev, {"r9-ddr5-mem", "spd-decode", "--capture", capPath});
    CHECK(r.code == 0 && r.opened == 0u);
    CHECK(r.json.find("\"offline\":true") != std::string::npos);

    // 3. spd-write: MUST reject without --apply before opening hardware!
    r = runCmd(dev, {"r9-ddr5-mem", "spd-write", "--file", binPath, "--addr", "0xA0"});
    CHECK(r.code == 2 && r.opened == 0u);

    // 3b. spd-write with --apply: modify byte in bin and verify hardware updated & MR not blasted
    Ddr5SpdImage mod = makeValidDdr5SpdImage();
    mod.eeprom[0x150u] = 0x7Eu;
    std::vector<std::uint8_t> modRaw;
    CHECK(encodeDdr5SpdBin(mod, modRaw) == 0);
    writeFileBytes(binPath, modRaw);

    r = runCmd(dev, {
        "r9-ddr5-mem", "spd-write", "--file", binPath, "--addr", "0xA0",
        "--twr-us", "0", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"hub_mr_regs_blasted\":0") != std::string::npos);
    CHECK(r.json.find("\"bytes_written\":1024") != std::string::npos);
    CHECK(dev.spdNvm[0x150u] == 0x7Eu);

    // 3c. spd-write with BIOS WP locked -> H02 safe abort (-EACCES), 0 bytes written
    dev.spdBiosWpLocked = true;
    r = runCmd(dev, {
        "r9-ddr5-mem", "spd-write", "--file", binPath, "--addr", "0xA0",
        "--twr-us", "0", "--apply"
    });
    CHECK(r.code == 3 && r.opened == 1u);
    CHECK(r.json.find("\"bios_write_enabled\":false") != std::string::npos);
    CHECK(r.json.find("\"bytes_written\":0") != std::string::npos);
}

void testPmicAndCriticalCf9Gate() {
    MockDdr5Backend dev;

    // 4. pmic-read (single via --spd-addr + multi via --addrs + --detect-ec-ren-hack)
    RunResult r = runCmd(dev, {"r9-ddr5-mem", "pmic-read", "--spd-addr", "0xA0"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"vendor_name\":\"Renesas\"") != std::string::npos);
    CHECK(r.json.find("\"vendor_id\":1") != std::string::npos);
    CHECK(r.json.find("\"swa_mv\":1100") != std::string::npos);
    CHECK(r.json.find("\"temp_label\":\"85C\"") != std::string::npos);
    // H06 safety proof: R1B must NOT have been clobbered by R1A (0xAA)!
    CHECK((dev.pmicRegs[0x90u][0x1Bu] & 0x80u) == 0u);

    // D10-R10-01 regression: verify Anpec (0x0B/0x10->2), Richtek (0x8A/0x8C->3), GMT (0x0D/0x85->4), MPS (0x0B/0x2A->5)
    {
        struct VendorCase { std::uint8_t r3c; std::uint8_t r3d; const char *name; int id; };
        static const VendorCase kCases[4] = {
            {0x0Bu, 0x10u, "\"vendor_name\":\"Anpec\"", 2},
            {0x8Au, 0x8Cu, "\"vendor_name\":\"Richtek\"", 3},
            {0x0Du, 0x85u, "\"vendor_name\":\"GMT\"", 4},
            {0x0Bu, 0x2Au, "\"vendor_name\":\"MPS\"", 5}
        };
        for (std::size_t i = 0; i < 4u; ++i) {
            dev.pmicRegs[0x92u][0x3Cu] = kCases[i].r3c;
            dev.pmicRegs[0x92u][0x3Du] = kCases[i].r3d;
            r = runCmd(dev, {"r9-ddr5-mem", "pmic-read", "--addr", "0x92"});
            CHECK(r.code == 0 && r.opened == 1u);
            CHECK(r.json.find(kCases[i].name) != std::string::npos);
            CHECK(r.json.find("\"vendor_id\":" + std::to_string(kCases[i].id)) != std::string::npos);
        }
        dev.pmicRegs[0x92u][0x3Cu] = 0x80u;
        dev.pmicRegs[0x92u][0x3Du] = 0xB3u;
    }

    r = runCmd(dev, {
        "r9-ddr5-mem", "pmic-read", "--addrs", "0x90,0x92", "--detect-ec-ren-hack"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"dimm_count\":2") != std::string::npos);
    CHECK(r.json.find("\"ec_ren_hack_detected\":true") != std::string::npos);
    CHECK(r.json.find("\"swa_display_mv\":1750") != std::string::npos); // 1100 + 650

    // 5. pmic-write: MUST reject without --apply before opening hardware!
    r = runCmd(dev, {"r9-ddr5-mem", "pmic-write", "--addr", "0x90", "--swa-mv", "1250"});
    CHECK(r.code == 2 && r.opened == 0u);

    // 5b. pmic-write normal settings with --apply
    r = runCmd(dev, {
        "r9-ddr5-mem", "pmic-write", "--addr", "0x90",
        "--swa-mv", "1250", "--swb-mv", "1200", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"swa_mv\":1250") != std::string::npos);
    CHECK(r.json.find("\"swb_mv\":1200") != std::string::npos);

    // 5c. pmic-write --sync-all, --sum-current, --anpec-high-v, --clear-vboot-done
    r = runCmd(dev, {
        "r9-ddr5-mem", "pmic-write", "--sync-all", "--addrs", "0x90,0x92",
        "--rail", "swa", "--target-mv", "1300", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u);

    // D10-BUG-2 regression: JEDEC PMIC5000 R1B[1] polarity (0=sum/true, 1=individual/false)
    dev.pmicRegs[0x90u][0x1Bu] |= 0x02u;
    r = runCmd(dev, {"r9-ddr5-mem", "pmic-write", "--addr", "0x90", "--sum-current", "true", "--apply"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK((dev.pmicRegs[0x90u][0x1Bu] & 0x02u) == 0u);

    r = runCmd(dev, {"r9-ddr5-mem", "pmic-write", "--addr", "0x90", "--sum-current", "false", "--apply"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK((dev.pmicRegs[0x90u][0x1Bu] & 0x02u) == 0x02u);

    r = runCmd(dev, {"r9-ddr5-mem", "pmic-write", "--addr", "0x90", "--anpec-high-v", "true", "--apply"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK((dev.pmicRegs[0x90u][0x2Bu] & 0x28u) == 0x28u);

    // 5d. H09 maxout-all-limits double confirmation
    r = runCmd(dev, {"r9-ddr5-mem", "pmic-write", "--addr", "0x90", "--maxout-all-limits", "--apply"});
    CHECK(r.code == 2 && r.opened == 0u);
    r = runCmd(dev, {
        "r9-ddr5-mem", "pmic-write", "--addr", "0x90",
        "--maxout-all-limits", "--confirm-maxout", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u);

    r = runCmd(dev, {"r9-ddr5-mem", "pmic-write", "--clear-vboot-done", "--apply"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK((dev.ecRam[0x0170u] & 0x80u) == 0u);

    // ========================================================================
    // CRITICAL SAFETY PROOF: outb(0xCF9, 0x0E) MUST BE DOUBLE-GATED!
    // ========================================================================
    dev.cf9Writes.clear();

    // Case 1: --hard-reset-cf9 alone (neither --apply nor --allow-hard-reset)
    r = runCmd(dev, {"r9-ddr5-mem", "pmic-write", "--ec-pmic2", "--hard-reset-cf9"});
    CHECK(r.code == 2 && r.opened == 0u && dev.cf9Writes.empty());

    // Case 2: --hard-reset-cf9 + --allow-hard-reset WITHOUT --apply
    r = runCmd(dev, {
        "r9-ddr5-mem", "pmic-write", "--ec-pmic2",
        "--hard-reset-cf9", "--allow-hard-reset"
    });
    CHECK(r.code == 2 && r.opened == 0u && dev.cf9Writes.empty());

    // Case 3: --hard-reset-cf9 + --apply WITHOUT --allow-hard-reset
    r = runCmd(dev, {
        "r9-ddr5-mem", "pmic-write", "--ec-pmic2",
        "--hard-reset-cf9", "--apply"
    });
    CHECK(r.code == 2 && r.opened == 0u && dev.cf9Writes.empty());
    CHECK(r.json.find("\"hard_reset_blocked\":true") != std::string::npos);

    // Case 4: --ec-pmic2 + --apply WITHOUT --hard-reset-cf9 -> writes EC (RMW preserving untouched bits), ZERO 0xCF9 I/O!
    // BUG-C1/C2/C3 regression: 0x73[7:6], 0x74[0] (bit 4 cleared when !highVMode, 0x38 when --high-v-mode),
    // 0x75..0x77[0], 0x7A[7:2] preserved, and exact EC_PMIC2 off-grid thresholds!
    dev.ecRam[0x0173u] = 0xC0u;
    dev.ecRam[0x0174u] = 0x11u;
    dev.ecRam[0x0175u] = 0x01u;
    dev.ecRam[0x0176u] = 0x01u;
    dev.ecRam[0x0177u] = 0x01u;
    dev.ecRam[0x017Au] = 0xFCu;
    r = runCmd(dev, {
        "r9-ddr5-mem", "pmic-write", "--ec-pmic2",
        "--slot", "0", "--swa-mv", "1250",
        "--fsw-a-khz", "800", "--v18-mv", "1750", "--v10-mv", "950", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u && dev.cf9Writes.empty());
    CHECK(r.json.find("\"hard_reset_executed\":false") != std::string::npos);
    CHECK(dev.ecRam[0x0173u] == static_cast<std::uint8_t>(0xC0u | 0x01u)); // FSW_A 800->1, B/C 750->0
    CHECK(dev.ecRam[0x0174u] == static_cast<std::uint8_t>((1u << 6u) | 0x00u | (1u << 1u) | 0x01u)); // bit 4 cleared, bit 0 kept!
    CHECK((dev.ecRam[0x0175u] & 0x01u) == 0x01u);
    CHECK((dev.ecRam[0x0176u] & 0x01u) == 0x01u);
    CHECK((dev.ecRam[0x0177u] & 0x01u) == 0x01u);
    CHECK(dev.ecRam[0x017Au] == 0xFCu); // bits [7:2] preserved!

    // Case 4b: --ec-pmic2 --high-v-mode sets ALL of EC[1,0x74] bits 5,4,3 (0x38) while preserving bit 0
    r = runCmd(dev, {
        "r9-ddr5-mem", "pmic-write", "--ec-pmic2",
        "--slot", "0", "--swa-mv", "1250", "--high-v-mode", "--ren-hack", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u && dev.cf9Writes.empty());
    CHECK((dev.ecRam[0x0174u] & 0x39u) == 0x39u);
    CHECK(dev.ecRam[0x017Au] == 0xFDu);

    // Case 5: --ec-pmic2 + --apply + --allow-hard-reset WITHOUT --hard-reset-cf9 -> ZERO 0xCF9 I/O!
    r = runCmd(dev, {
        "r9-ddr5-mem", "pmic-write", "--ec-pmic2",
        "--slot", "0", "--swa-mv", "1250", "--apply", "--allow-hard-reset"
    });
    CHECK(r.code == 0 && r.opened == 1u && dev.cf9Writes.empty());
    CHECK(r.json.find("\"hard_reset_executed\":false") != std::string::npos);

    // Case 6: BOTH --apply AND --allow-hard-reset AND --hard-reset-cf9 -> emits outb(0xCF9, 0x0E)!
    r = runCmd(dev, {
        "r9-ddr5-mem", "pmic-write", "--ec-pmic2",
        "--slot", "0", "--swa-mv", "1250",
        "--hard-reset-cf9", "--apply", "--allow-hard-reset"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"hard_reset_executed\":true") != std::string::npos);
    CHECK(dev.cf9Writes.size() == 1u);
    CHECK(dev.cf9Writes[0].first == 1 && dev.cf9Writes[0].second == 0x0Eu);

    // 5e. pmic-write offline capture with --edits (never opens hardware, zero CF9 I/O)
    {
        const std::string pmicCap = makeTempPath("pmic_apply_cap.json");
        TempFileGuard gPmicCap(pmicCap);
        writeFileText(pmicCap,
                      "{\"schema\":1,\"pci_vendor\":32902,\"board\":\"global\",\"action\":\"s06-pmic-apply\","
                      "\"inputs\":{\"policy\":\"safe\",\"slot\":0,\"swa_mv\":1100,"
                      "\"request_hard_reset_cf9\":true,\"allow_hard_reset\":false}}");
        r = runCmd(dev, {
            "r9-ddr5-mem", "pmic-write", "--capture", pmicCap,
            "--edits", "swa_mv=1250,hard_reset_confirmed=0"
        });
        CHECK(r.code == 0 && r.opened == 0u);
        CHECK(r.json.find("\"offline\":true") != std::string::npos);
        CHECK(dev.cf9Writes.size() == 1u); // unchanged
    }

    // 6. pmic-raw (read default; write requires --apply)
    r = runCmd(dev, {"r9-ddr5-mem", "pmic-raw", "--addr", "0x90", "--count", "64", "--reg", "0x3C"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"register_count\":64") != std::string::npos);
    CHECK(r.json.find("\"selected_value\":\"0x80\"") != std::string::npos);

    r = runCmd(dev, {"r9-ddr5-mem", "pmic-raw", "--addr", "0x90", "--reg", "0x21", "--value", "0x82"});
    CHECK(r.code == 2 && r.opened == 0u);

    r = runCmd(dev, {
        "r9-ddr5-mem", "pmic-raw", "--addr", "0x90",
        "--reg", "0x21", "--value", "0x82", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(dev.pmicRegs[0x90u][0x21u] == 0x82u);
}

void testCkdAndRcdSubcommands() {
    MockDdr5Backend dev;

    // 7. ckd-read (single + --discover)
    RunResult r = runCmd(dev, {"r9-ddr5-mem", "ckd-read", "--addr", "0xB0"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"reg_count\":25") != std::string::npos);

    r = runCmd(dev, {"r9-ddr5-mem", "ckd-read", "--discover", "--spd-addrs", "0xA0,0xA4"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"discovered_addrs\":[\"0xb0\"]") != std::string::npos);

    // 8. ckd-write (requires --apply)
    r = runCmd(dev, {"r9-ddr5-mem", "ckd-write", "--addr", "0xB0", "--offset", "0x40", "--value", "0x77"});
    CHECK(r.code == 2 && r.opened == 0u);

    r = runCmd(dev, {
        "r9-ddr5-mem", "ckd-write", "--addr", "0xB0",
        "--offset", "0x40", "--value", "0x77", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(dev.ckdRegs[0x40u] == 0x77u);

    // 8b. ckd-write full 25-byte hex payload
    {
        std::string hex25(50u, '0');
        hex25[0] = 'a'; hex25[1] = '5';
        hex25[48] = '5'; hex25[49] = 'a';
        r = runCmd(dev, {"r9-ddr5-mem", "ckd-write", "--addr", "0xB0", "--regs", hex25, "--apply"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(dev.ckdRegs[0x00u] == 0xA5u && dev.ckdRegs[0x4Eu] == 0x5Au);
    }

    // 9. rcd-read (--discover, DWORD + bitfield, full 576B snapshot + --dump-text)
    r = runCmd(dev, {"r9-ddr5-mem", "rcd-read", "--discover"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"0xb2\"") != std::string::npos);

    r = runCmd(dev, {
        "r9-ddr5-mem", "rcd-read", "--addr", "0xB2",
        "--channel", "0", "--page", "0", "--reg", "0x00",
        "--lo-bit", "0", "--hi-bit", "3"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bitfield\":10") != std::string::npos); // 0x3A & 0xF == 10

    r = runCmd(dev, {"r9-ddr5-mem", "rcd-read", "--addr", "0xB2", "--dump-text"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"snapshot_bytes\":576") != std::string::npos);
    CHECK(r.json.find("\"dump_text\":") != std::string::npos);

    // 10. rcd-write (requires --apply; enforces H14 4-byte DWORD & RW04=0x00 snapshot guard)
    r = runCmd(dev, {
        "r9-ddr5-mem", "rcd-write", "--addr", "0xB2",
        "--channel", "0", "--page", "0", "--reg", "0x08", "--bytes", "0x11,0x22,0x33,0x44"
    });
    CHECK(r.code == 2 && r.opened == 0u);

    // H14 short payload rejected BEFORE opening hardware
    r = runCmd(dev, {
        "r9-ddr5-mem", "rcd-write", "--addr", "0xB2",
        "--channel", "0", "--page", "0", "--reg", "0x08", "--bytes", "0x11,0x22", "--apply"
    });
    CHECK(r.code == 2 && r.opened == 0u);

    r = runCmd(dev, {
        "r9-ddr5-mem", "rcd-write", "--addr", "0xB2",
        "--channel", "0", "--page", "0", "--reg", "0x08",
        "--bytes", "0x11,0x22,0x33,0x44", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(dev.rcdSnap.chCommon[0][0x08u] == 0x11u);
    CHECK(dev.rcdSnap.chCommon[0][0x0Bu] == 0x44u);

    r = runCmd(dev, {"r9-ddr5-mem", "rcd-write", "--addr", "0xB2", "--cmd", "0x09", "--apply"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(dev.lastRcdCmd == 0x09u);

    // 10b. rcd-write bitfield RMW (D10-BUG-1 regression: MSB-first read must preserve neighbor bytes [0x09..0x0B]!)
    r = runCmd(dev, {
        "r9-ddr5-mem", "rcd-write", "--addr", "0xB2",
        "--channel", "0", "--page", "0", "--reg", "0x08",
        "--lo-bit", "4", "--hi-bit", "7", "--field-val", "0x0C", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(dev.rcdSnap.chCommon[0][0x08u] == 0xC1u); // low nibble 0x1 preserved, high nibble -> 0xC
    CHECK(dev.rcdSnap.chCommon[0][0x09u] == 0x22u);
    CHECK(dev.rcdSnap.chCommon[0][0x0Au] == 0x33u);
    CHECK(dev.rcdSnap.chCommon[0][0x0Bu] == 0x44u);

    // 576B snapshot bulk write with RW04=0xFF -> MUST force RW04=0x00 on wire!
    const std::string snapPath = makeTempPath("rcd_snap.bin");
    TempFileGuard gSnap(snapPath);
    std::vector<std::uint8_t> snapBytes(576u, 0x00u);
    snapBytes[4] = 0xFFu;
    snapBytes[96 + 4] = 0xFFu;
    writeFileBytes(snapPath, snapBytes);
    dev.sawRcdRw04Write = false;
    dev.lastRcdRw04Written = 0xFFu;
    r = runCmd(dev, {"r9-ddr5-mem", "rcd-write", "--addr", "0xB2", "--file", snapPath, "--apply"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(dev.sawRcdRw04Write && dev.lastRcdRw04Written == 0x00u);

    // 11. rcd-errors
    r = runCmd(dev, {"r9-ddr5-mem", "rcd-errors", "--addr", "0xB2"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"ch_a_total\":36") != std::string::npos);  // 1..8
    CHECK(r.json.find("\"ch_b_total\":360") != std::string::npos); // 10..80
    CHECK(r.json.find("\"total_errors\":396") != std::string::npos);
}

void testDimmFlexMemtimeAndDramTuners() {
    MockDdr5Backend dev;

    // 12. dimm-flex (offline CSV + trailing-comma multi-row + offline file + conflict check + live read + write requires --apply)
    RunResult r = runCmd(dev, {"r9-ddr5-mem", "dimm-flex", "--csv", "32, 38, 38, 76"});
    CHECK(r.code == 0 && r.opened == 0u);
    CHECK(r.json.find("\"canonical_csv\":\"32,38,38,76\"") != std::string::npos);

    // D10-R10-04 regression: real dimm_flex mem_profile.sav trailing-comma multi-row CSV
    r = runCmd(dev, {"r9-ddr5-mem", "dimm-flex", "--csv", "32,38,\n40,42,\n"});
    CHECK(r.code == 0 && r.opened == 0u);
    CHECK(r.json.find("\"canonical_csv\":\"32,38,40,42\"") != std::string::npos);

    {
        const std::string csvPath = makeTempPath("dimm_flex.sav");
        TempFileGuard gCsv(csvPath);
        writeFileText(csvPath, "30,36,36,72\n");
        r = runCmd(dev, {"r9-ddr5-mem", "dimm-flex", "--file", csvPath});
        CHECK(r.code == 0 && r.opened == 0u);
        CHECK(r.json.find("\"canonical_csv\":\"30,36,36,72\"") != std::string::npos);

        // Conflicting offline CSV + live write rejected before hardware open
        r = runCmd(dev, {"r9-ddr5-mem", "dimm-flex", "--file", csvPath, "--enable", "true"});
        CHECK(r.code == 2 && r.opened == 0u);
    }

    r = runCmd(dev, {"r9-ddr5-mem", "dimm-flex", "--gen", "arl", "--board-product", "ROG STRIX Z890"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"temp_ec_reg\":\"0x05\"") != std::string::npos);
    CHECK(r.json.find("\"temperature_c\":43") != std::string::npos);

    r = runCmd(dev, {"r9-ddr5-mem", "dimm-flex", "--gen", "nvl", "--enable", "false", "--l1", "48", "--l2", "60"});
    CHECK(r.code == 2 && r.opened == 0u);

    r = runCmd(dev, {
        "r9-ddr5-mem", "dimm-flex", "--gen", "nvl",
        "--enable", "false", "--l1", "48", "--l2", "60", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(dev.ecRam[0x01C1u] == 0x00u);
    CHECK(dev.ecRam[0x01C6u] == 48u);
    CHECK(dev.ecRam[0x01C7u] == 60u);

    // 13. memtime (offline GNR formula + offline capture + live GNR/NVL/ARL reads & writes)
    r = runCmd(dev, {
        "r9-ddr5-mem", "memtime", "--platform", "gnr",
        "--field", "T_RP", "--raw", "20", "--cmd-rate", "2"
    });
    CHECK(r.code == 0 && r.opened == 0u);
    CHECK(r.json.find("\"actual_timing\":42") != std::string::npos);

    const std::string memCapPath = makeTempPath("memtime_cap.json");
    TempFileGuard gMemCap(memCapPath);
    writeFileText(memCapPath,
                  "{\"schema\":1,\"pci_vendor\":32902,\"board\":\"nvl\",\"action\":\"s06-nvl-memtime\","
                  "\"inputs\":{\"policy\":\"safe\",\"cr_raw\":0,\"ui_index\":61}}");
    r = runCmd(dev, {"r9-ddr5-mem", "memtime", "--capture", memCapPath});
    CHECK(r.code == 0 && r.opened == 0u);
    CHECK(r.json.find("\"offline\":true") != std::string::npos);

    r = runCmd(dev, {"r9-ddr5-mem", "memtime", "--platform", "gnr", "--mc-bar", "0x200000000"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"0x00001000\"") != std::string::npos);

    r = runCmd(dev, {
        "r9-ddr5-mem", "memtime", "--platform", "nvl", "--sagv-read",
        "--reg", "0x02", "--target", "0x00", "--shift", "0", "--mask", "0xFF", "--ui-index", "5"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"odt_matrix_enabled\":true") != std::string::npos);
    CHECK(r.json.find("\"geardown_enabled\":true") != std::string::npos);
    CHECK(r.json.find("\"sagv_point\":1") != std::string::npos);
    CHECK(r.json.find("\"formatted_value\":\"1\"") != std::string::npos);

    // memtime writes MUST require --apply
    r = runCmd(dev, {"r9-ddr5-mem", "memtime", "--platform", "nvl", "--sagv-set", "2"});
    CHECK(r.code == 2 && r.opened == 0u);
    r = runCmd(dev, {"r9-ddr5-mem", "memtime", "--platform", "arl", "--trdpden", "0x5A"});
    CHECK(r.code == 2 && r.opened == 0u);
    r = runCmd(dev, {"r9-ddr5-mem", "memtime", "--platform", "nvl", "--reg", "0x02", "--value", "16"});
    CHECK(r.code == 2 && r.opened == 0u);

    // memtime writes WITH --apply
    r = runCmd(dev, {"r9-ddr5-mem", "memtime", "--platform", "nvl", "--sagv-set", "2", "--apply"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(dev.sagvPoint == 2u);
    // H01 proof: physical 0x5DA0 was NEVER written!
    CHECK(dev.mmio.count(0x5DA0u) == 0u);

    // R8 Delta #4: NVL ui-index 0x3D (tRPPB) skipped cleanly with 0 OCMB writes
    dev.ocmbWriteCount = 0u;
    r = runCmd(dev, {
        "r9-ddr5-mem", "memtime", "--platform", "nvl",
        "--reg", "0x01", "--ui-index", "61", "--value", "20", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u && dev.ocmbWriteCount == 0u);
    CHECK(r.json.find("\"skipped\":true") != std::string::npos);

    // D10-R10-03 regression: ARL split tRDPDEN default 5+5-bit (reg 6 [31:27] + reg 7 [4:0], hiValShift=5)
    dev.ocmbWriteCount = 0u;
    dev.ocmbRegs[0x0006u] = 0x05A5A5A5u;
    dev.ocmbRegs[0x0007u] = 0xFFFFFFE0u;
    r = runCmd(dev, {"r9-ddr5-mem", "memtime", "--platform", "arl", "--trdpden", "0x2A5", "--apply"});
    CHECK(r.code == 0 && r.opened == 1u && dev.ocmbWriteCount == 2u);
    CHECK(dev.ocmbRegs[0x0006u] == ((0x05A5A5A5u & 0x07FFFFFFu) | (0x05u << 27u)));
    CHECK(dev.ocmbRegs[0x0007u] == (0xFFFFFFE0u | 0x15u));

    // D10-R10-02 regression: GearDown ceil(35/2)=18 & overflow rejection (-ERANGE)
    dev.ocmbRegs[0x0002u] = 0xBB00u;
    r = runCmd(dev, {
        "r9-ddr5-mem", "memtime", "--platform", "nvl",
        "--reg", "0x02", "--mask", "0x3F", "--value", "35", "--geardown", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u && dev.ocmbRegs[0x0002u] == 0xBB12u);
    r = runCmd(dev, {
        "r9-ddr5-mem", "memtime", "--platform", "nvl",
        "--reg", "0x02", "--mask", "0x3F", "--value", "64", "--apply"
    });
    CHECK(r.code == 3 && r.opened == 1u);

    // 14. dram-tuners (offline meta/path/defines + live read/write with --apply gate)
    r = runCmd(dev, {"r9-ddr5-mem", "dram-tuners", "--meta", "--path", "mrcreg\\adl\\reg1.txt"});
    CHECK(r.code == 0 && r.opened == 0u);
    CHECK(r.json.find("\"normalized_path\":\"mrcreg/adl/reg1.txt\"") != std::string::npos);
    CHECK(r.json.find("\"s06_inventory_count\":27") != std::string::npos);

    // H17 traversal rejection
    r = runCmd(dev, {"r9-ddr5-mem", "dram-tuners", "--path", "../secret.txt"});
    CHECK(r.code == 3 && r.opened == 0u);

    const std::string defsPath = makeTempPath("mrc_defs.txt");
    TempFileGuard gDefs(defsPath);
    writeFileText(defsPath, "#define MRC_TEST_A 0x1234\n#define MRC_TEST_B 42\n");
    r = runCmd(dev, {"r9-ddr5-mem", "dram-tuners", "--file", defsPath});
    CHECK(r.code == 0 && r.opened == 0u);
    CHECK(r.json.find("\"define_count\":2") != std::string::npos);
    CHECK(r.json.find("\"MRC_TEST_A\"") != std::string::npos);

    // Live MMIO read + gated MMIO write + gated MSR write
    r = runCmd(dev, {
        "r9-ddr5-mem", "dram-tuners", "--mchbar", "0xFED10000", "--offset", "0x100", "--width", "4"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"value\":\"0xcafebabe\"") != std::string::npos);

    r = runCmd(dev, {
        "r9-ddr5-mem", "dram-tuners", "--mchbar", "0xFED10000",
        "--offset", "0x100", "--value", "0x12345678"
    });
    CHECK(r.code == 2 && r.opened == 0u);

    r = runCmd(dev, {
        "r9-ddr5-mem", "dram-tuners", "--mchbar", "0xFED10000",
        "--offset", "0x100", "--value", "0x12345678", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(dev.mmio[0xFED10000ULL + 0x100u] == 0x12345678ULL);

    r = runCmd(dev, {"r9-ddr5-mem", "dram-tuners", "--msr", "0x150", "--value", "0x11223344"});
    CHECK(r.code == 2 && r.opened == 0u);

    r = runCmd(dev, {
        "r9-ddr5-mem", "dram-tuners", "--msr", "0x150", "--value", "0x11223344", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u);
}

void testAmdAm5FchSmbAutoAndExplicit() {
    MockDdr5Backend amdDev;
    amdDev.enableAmdAm5Host(0x0B00u);

    // 1. Explicit --bus amd on AMD AM5 host: succeeds via R8AmdFchSmbTransport (0x0B00),
    //    releases EC mux when requested, and NEVER touches Intel 0xEFA0!
    amdDev.ecRam[0x0040u] = 0xAAu;
    RunResult r = runCmd(amdDev, {
        "r9-ddr5-mem", "spd-read", "--bus", "amd", "--addr", "0xA0", "--release-ec-mux", "--json"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
    CHECK(r.json.find("\"progress_percent\":100") != std::string::npos);
    CHECK(r.json.find("\"crc_valid\":true") != std::string::npos);
    CHECK(amdDev.ecRam[0x0040u] == 0x00u);
    CHECK(amdDev.fchSmbOps[0x0B00u] > 0u);
    CHECK(amdDev.intelEfa0Touches == 0u);

    // 2. Auto-detect (no --bus) on pmic-read: detects PCI 0:0:0 vendor 0x1022 -> routes to
    //    AMD FCH-SMB (0x0B00), reports "amd-fch-smb", and NEVER touches Intel 0xEFA0!
    amdDev.fchSmbOps[0x0B00u] = 0u;
    r = runCmd(amdDev, {"r9-ddr5-mem", "pmic-read", "--addr", "0x90", "--json"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
    CHECK(r.json.find("\"vendor_name\":\"Renesas\"") != std::string::npos);
    CHECK(r.json.find("\"swa_mv\":1100") != std::string::npos);
    CHECK(amdDev.fchSmbOps[0x0B00u] > 0u);
    CHECK(amdDev.intelEfa0Touches == 0u);

    // 3. Auto-detect (no --bus) on spd-read, spd-write, pmic-write, pmic-raw, ckd-*, rcd-*
    r = runCmd(amdDev, {"r9-ddr5-mem", "spd-read", "--addr", "0xA0", "--json"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
    CHECK(amdDev.intelEfa0Touches == 0u);

    const std::string amdBinPath = makeTempPath("amd_spd.bin");
    TempFileGuard gAmdBin(amdBinPath);
    {
        Ddr5SpdImage mod = makeValidDdr5SpdImage();
        mod.eeprom[0x151u] = 0x5Du;
        std::vector<std::uint8_t> raw;
        CHECK(encodeDdr5SpdBin(mod, raw) == 0);
        writeFileBytes(amdBinPath, raw);
        r = runCmd(amdDev, {
            "r9-ddr5-mem", "spd-write", "--file", amdBinPath, "--addr", "0xA0",
            "--twr-us", "0", "--apply", "--json"
        });
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
        CHECK(r.json.find("\"bytes_written\":1024") != std::string::npos);
        CHECK(amdDev.spdNvm[0x151u] == 0x5Du);
        CHECK(amdDev.intelEfa0Touches == 0u);
    }

    r = runCmd(amdDev, {
        "r9-ddr5-mem", "pmic-write", "--addr", "0x90", "--swa-mv", "1250", "--apply", "--json"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
    CHECK(r.json.find("\"swa_mv\":1250") != std::string::npos);
    CHECK(amdDev.intelEfa0Touches == 0u);

    r = runCmd(amdDev, {
        "r9-ddr5-mem", "pmic-raw", "--addr", "0x90", "--count", "64", "--reg", "0x3C", "--json"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
    CHECK(r.json.find("\"selected_value\":\"0x80\"") != std::string::npos);
    CHECK(amdDev.intelEfa0Touches == 0u);

    r = runCmd(amdDev, {"r9-ddr5-mem", "ckd-read", "--addr", "0xB0", "--json"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
    CHECK(amdDev.intelEfa0Touches == 0u);

    r = runCmd(amdDev, {
        "r9-ddr5-mem", "ckd-write", "--addr", "0xB0", "--offset", "0x40", "--value", "0x66", "--apply"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
    CHECK(amdDev.ckdRegs[0x40u] == 0x66u);
    CHECK(amdDev.intelEfa0Touches == 0u);

    r = runCmd(amdDev, {"r9-ddr5-mem", "rcd-read", "--addr", "0xB2", "--json"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
    CHECK(amdDev.intelEfa0Touches == 0u);

    r = runCmd(amdDev, {"r9-ddr5-mem", "rcd-write", "--addr", "0xB2", "--cmd", "0x05", "--apply"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
    CHECK(amdDev.lastRcdCmd == 0x05u);
    CHECK(amdDev.intelEfa0Touches == 0u);

    r = runCmd(amdDev, {"r9-ddr5-mem", "rcd-errors", "--addr", "0xB2", "--json"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
    CHECK(r.json.find("\"total_errors\":396") != std::string::npos);
    CHECK(amdDev.intelEfa0Touches == 0u);

    // 4. Explicit --bus amd-fch-smb --smbus-base 0x0b20 targets 0x0B20 (not 0x0B00, not 0xEFA0)
    amdDev.fchSmbOps[0x0B00u] = 0u;
    amdDev.fchSmbOps[0x0B20u] = 0u;
    r = runCmd(amdDev, {
        "r9-ddr5-mem", "spd-read", "--bus", "amd-fch-smb", "--smbus-base", "0x0b20",
        "--addr", "0xA0", "--json"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
    CHECK(amdDev.fchSmbOps[0x0B20u] > 0u);
    CHECK(amdDev.fchSmbOps[0x0B00u] == 0u);
    CHECK(amdDev.intelEfa0Touches == 0u);

    amdDev.fchSmbOps[0x0B00u] = 0u;
    amdDev.fchSmbOps[0x0B20u] = 0u;
    r = runCmd(amdDev, {
        "r9-ddr5-mem", "pmic-read", "--bus", "amd-fch-smb", "--smbus-base", "0x0b20",
        "--addr", "0x90", "--json"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
    CHECK(amdDev.fchSmbOps[0x0B20u] > 0u);
    CHECK(amdDev.fchSmbOps[0x0B00u] == 0u);
    CHECK(amdDev.intelEfa0Touches == 0u);

    // 5. Explicit --bus amd --smbus-base 0x0b20 also routes directly to FCH-SMB 0x0B20
    amdDev.fchSmbOps[0x0B00u] = 0u;
    amdDev.fchSmbOps[0x0B20u] = 0u;
    r = runCmd(amdDev, {
        "r9-ddr5-mem", "pmic-read", "--bus", "amd", "--smbus-base", "0x0b20",
        "--addr", "0x90", "--json"
    });
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
    CHECK(amdDev.fchSmbOps[0x0B20u] > 0u);
    CHECK(amdDev.fchSmbOps[0x0B00u] == 0u);
    CHECK(amdDev.intelEfa0Touches == 0u);

    // 6. Explicit --bus auto on AMD AM5 vs Intel host
    r = runCmd(amdDev, {"r9-ddr5-mem", "pmic-read", "--bus", "auto", "--addr", "0x90", "--json"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
    CHECK(amdDev.intelEfa0Touches == 0u);

    MockDdr5Backend intelDev;
    intelDev.pci000Id = 0xA7008086u; // Intel host
    r = runCmd(intelDev, {"r9-ddr5-mem", "pmic-read", "--bus", "auto", "--addr", "0x90", "--json"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"mb-smb\"") != std::string::npos);
    CHECK(intelDev.intelEfa0Touches > 0u);

    r = runCmd(intelDev, {"r9-ddr5-mem", "pmic-read", "--bus", "intel", "--addr", "0x90", "--json"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"bus\":\"intel\"") != std::string::npos);

    // 7. Negative validation (zero hardware opened!)
    r = runCmd(amdDev, {
        "r9-ddr5-mem", "spd-read", "--bus", "amd", "--mmio", "--smbus-base", "0xFE000000"
    });
    CHECK(r.code == 2 && r.opened == 0u);
    r = runCmd(amdDev, {
        "r9-ddr5-mem", "pmic-read", "--bus", "amd-fch-smb", "--mmio", "--smbus-base", "0xFE000000"
    });
    CHECK(r.code == 2 && r.opened == 0u);
    r = runCmd(amdDev, {
        "r9-ddr5-mem", "pmic-read", "--bus", "amd-fch-smb", "--smbus-base", "0"
    });
    CHECK(r.code == 2 && r.opened == 0u);
    r = runCmd(amdDev, {"r9-ddr5-mem", "pmic-read", "--bus", "bogus"});
    CHECK(r.code == 2 && r.opened == 0u);

    // 8. Sanity proof: forcing --bus intel on AMD AM5 mock reproduces the real-hardware 0xFF -> -EBUSY (-16) failure!
    r = runCmd(amdDev, {"r9-ddr5-mem", "pmic-read", "--bus", "intel", "--addr", "0x90", "--json"});
    CHECK(r.code == 3 && r.opened == 1u);
    CHECK(r.json.find("\"error\":-16") != std::string::npos);
    CHECK(amdDev.intelEfa0Touches > 0u);
}

void testAutoAddrDiscovery() {
    const std::string enxioErr = "\"error\":" + std::to_string(-ENXIO);

    // 1. spd-read --addr auto on AMD AM5 (2 DIMMs populated ONLY in A2/B2 -> 0xA2 & 0xA6; absent at 0xA0/0xA4)
    {
        MockDdr5Backend amdDev;
        amdDev.enableAmdAm5Host(0x0B00u);
        amdDev.useSpdAddrList = true;
        amdDev.spdAddrs = {0xA2u, 0xA6u};
        amdDev.lastSpdNvmReadAddr = 0u;
        amdDev.ecRam[0x0040u] = 0x77u;

        RunResult r = runCmd(amdDev, {
            "r9-ddr5-mem", "spd-read", "--addr", "auto", "--release-ec-mux", "--json"
        });
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"ok\":true") != std::string::npos);
        CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
        CHECK(r.json.find("\"addr\":\"0xa2\"") != std::string::npos);
        CHECK(r.json.find("\"pmic_pair_addr\":\"0x92\"") != std::string::npos);
        CHECK(r.json.find("\"detected_addrs\":[\"0xa2\",\"0xa6\"]") != std::string::npos);
        CHECK(r.json.find("\"crc_valid\":true") != std::string::npos);
        CHECK(amdDev.lastSpdNvmReadAddr == 0xA2u);
        CHECK(amdDev.ecRam[0x0040u] == 0x00u);
        CHECK(amdDev.intelEfa0Touches == 0u);

        // Case-insensitive --addr AUTO also works
        amdDev.lastSpdNvmReadAddr = 0u;
        r = runCmd(amdDev, {"r9-ddr5-mem", "spd-read", "--addr", "AUTO", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"addr\":\"0xa2\"") != std::string::npos);
        CHECK(r.json.find("\"detected_addrs\":[\"0xa2\",\"0xa6\"]") != std::string::npos);
        CHECK(amdDev.lastSpdNvmReadAddr == 0xA2u);

        // Zero populated DIMMs -> -ENXIO, ok:false
        amdDev.spdAddrs.clear();
        r = runCmd(amdDev, {"r9-ddr5-mem", "spd-read", "--addr", "auto", "--json"});
        CHECK(r.code == 3 && r.opened == 1u);
        CHECK(r.json.find("\"ok\":false") != std::string::npos);
        CHECK(r.json.find(enxioErr) != std::string::npos);
        CHECK(r.json.find("No DDR5 SPD devices responded on 0xA0..0xAE") != std::string::npos);
        CHECK(amdDev.intelEfa0Touches == 0u);
    }

    // 2. spd-read --addr auto on Intel PCH host (populated ONLY at 0xA2 & 0xA6, then empty)
    {
        MockDdr5Backend intelDev;
        intelDev.pci000Id = 0xA7008086u;
        intelDev.useSpdAddrList = true;
        intelDev.spdAddrs = {0xA2u, 0xA6u};
        intelDev.lastSpdNvmReadAddr = 0u;

        RunResult r = runCmd(intelDev, {"r9-ddr5-mem", "spd-read", "--addr", "auto", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"bus\":\"intel\"") != std::string::npos);
        CHECK(r.json.find("\"addr\":\"0xa2\"") != std::string::npos);
        CHECK(r.json.find("\"detected_addrs\":[\"0xa2\",\"0xa6\"]") != std::string::npos);
        CHECK(r.json.find("\"crc_valid\":true") != std::string::npos);
        CHECK(intelDev.lastSpdNvmReadAddr == 0xA2u);

        intelDev.spdAddrs.clear();
        r = runCmd(intelDev, {"r9-ddr5-mem", "spd-read", "--addr", "auto", "--json"});
        CHECK(r.code == 3 && r.opened == 1u);
        CHECK(r.json.find("\"ok\":false") != std::string::npos);
        CHECK(r.json.find(enxioErr) != std::string::npos);
        CHECK(r.json.find("No DDR5 SPD devices responded on 0xA0..0xAE") != std::string::npos);
    }

    // 2b. spd-read --addr auto with offline --capture (zero hardware opened)
    {
        MockDdr5Backend dev;
        const std::string capPath = makeTempPath("spd_auto_cap.json");
        TempFileGuard gCap(capPath);
        writeFileText(capPath,
                      "{\"schema\":1,\"pci_vendor\":32902,\"board\":\"global\",\"action\":\"s06-ddr5-spd-decode\","
                      "\"inputs\":{\"policy\":\"safe\",\"has_xmp3\":true,\"xmp_name\":\"XMP;1\"}}");
        RunResult r = runCmd(dev, {
            "r9-ddr5-mem", "spd-read", "--addr", "auto", "--capture", capPath, "--json"
        });
        CHECK(r.code == 0 && r.opened == 0u);
        CHECK(r.json.find("\"offline\":true") != std::string::npos);
    }

    // 3. pmic-read --addr auto on AMD AM5 (2 PMICs populated ONLY at 0x92 & 0x96; absent at 0x90/0x94)
    {
        MockDdr5Backend amdDev;
        amdDev.enableAmdAm5Host(0x0B00u);
        amdDev.pmicRegs.clear();
        amdDev.pmicAdcByMux.clear();
        amdDev.initPmic(0x92u, 0x78u); // 1100 mV
        amdDev.initPmic(0x96u, 0x8Cu); // 1150 mV
        amdDev.pmicRegs[0x92u][0x3Cu] = 0x8Au; // Richtek
        amdDev.pmicRegs[0x92u][0x3Du] = 0x8Cu;
        amdDev.pmicRegs[0x96u][0x3Cu] = 0x8Au; // Richtek
        amdDev.pmicRegs[0x96u][0x3Du] = 0x8Cu;

        const auto t0 = std::chrono::steady_clock::now();
        RunResult r = runCmd(amdDev, {"r9-ddr5-mem", "pmic-read", "--addr", "auto", "--json"});
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        CHECK(r.code == 0 && r.opened == 1u);
        // 2 DIMMs * (10 ms initial + 5 * 5 ms) = 70 ms minimum live ADC settling delay
        CHECK(elapsedMs >= 50);
        CHECK(r.json.find("\"ok\":true") != std::string::npos);
        CHECK(r.json.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
        CHECK(r.json.find("\"dimm_count\":2") != std::string::npos);
        CHECK(r.json.find("\"detected_addrs\":[\"0x92\",\"0x96\"]") != std::string::npos);
        CHECK(r.json.find("\"addr\":\"0x92\"") != std::string::npos);
        CHECK(r.json.find("\"addr\":\"0x96\"") != std::string::npos);
        CHECK(r.json.find("\"vendor_name\":\"Richtek\"") != std::string::npos);
        CHECK(r.json.find("\"swa_mv\":1100") != std::string::npos);
        CHECK(r.json.find("\"swa_mv\":1150") != std::string::npos);
        CHECK(amdDev.intelEfa0Touches == 0u);

        // Case-insensitive --addr AUTO
        r = runCmd(amdDev, {"r9-ddr5-mem", "pmic-read", "--addr", "AUTO", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"dimm_count\":2") != std::string::npos);
        CHECK(r.json.find("\"detected_addrs\":[\"0x92\",\"0x96\"]") != std::string::npos);

        // Conflict checks MUST fail BEFORE opening hardware!
        r = runCmd(amdDev, {
            "r9-ddr5-mem", "pmic-read", "--addr", "auto", "--addrs", "0x92,0x96", "--json"
        });
        CHECK(r.code == 2 && r.opened == 0u);

        r = runCmd(amdDev, {
            "r9-ddr5-mem", "pmic-read", "--addr", "auto", "--spd-addr", "0xA2", "--json"
        });
        CHECK(r.code == 2 && r.opened == 0u);

        // Zero populated PMICs -> -ENXIO, ok:false
        amdDev.pmicRegs.clear();
        amdDev.pmicAdcByMux.clear();
        r = runCmd(amdDev, {"r9-ddr5-mem", "pmic-read", "--addr", "auto", "--json"});
        CHECK(r.code == 3 && r.opened == 1u);
        CHECK(r.json.find("\"ok\":false") != std::string::npos);
        CHECK(r.json.find(enxioErr) != std::string::npos);
        CHECK(r.json.find("No DDR5 PMIC devices responded on 0x90..0x9E") != std::string::npos);
        CHECK(amdDev.intelEfa0Touches == 0u);
    }

    // 4. pmic-read --addr auto on Intel PCH (populated ONLY at 0x92 & 0x96, then empty)
    {
        MockDdr5Backend intelDev;
        intelDev.pci000Id = 0xA7008086u;
        intelDev.pmicRegs.clear();
        intelDev.pmicAdcByMux.clear();
        intelDev.initPmic(0x92u, 0x78u);
        intelDev.initPmic(0x96u, 0x8Cu);

        RunResult r = runCmd(intelDev, {"r9-ddr5-mem", "pmic-read", "--addr", "auto", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"bus\":\"mb-smb\"") != std::string::npos);
        CHECK(r.json.find("\"dimm_count\":2") != std::string::npos);
        CHECK(r.json.find("\"detected_addrs\":[\"0x92\",\"0x96\"]") != std::string::npos);

        intelDev.pmicRegs.clear();
        intelDev.pmicAdcByMux.clear();
        r = runCmd(intelDev, {"r9-ddr5-mem", "pmic-read", "--addr", "auto", "--json"});
        CHECK(r.code == 3 && r.opened == 1u);
        CHECK(r.json.find("\"ok\":false") != std::string::npos);
        CHECK(r.json.find(enxioErr) != std::string::npos);
        CHECK(r.json.find("No DDR5 PMIC devices responded on 0x90..0x9E") != std::string::npos);
    }

    // 4b. pmic-read --addr auto with offline --capture (zero hardware opened)
    {
        MockDdr5Backend dev;
        const std::string capPath = makeTempPath("pmic_auto_cap.json");
        TempFileGuard gCap(capPath);
        writeFileText(capPath,
                      "{\"schema\":1,\"pci_vendor\":32902,\"board\":\"global\",\"action\":\"s06-pmic-telemetry\","
                      "\"inputs\":{\"policy\":\"safe\",\"r1a\":170,\"r1b\":84,\"ren_hack\":true}}");
        RunResult r = runCmd(dev, {
            "r9-ddr5-mem", "pmic-read", "--addr", "auto", "--capture", capPath, "--json"
        });
        CHECK(r.code == 0 && r.opened == 0u);
        CHECK(r.json.find("\"offline\":true") != std::string::npos);
    }

    // 5. Default behavior preserved when --addr is omitted (0xA0 for spd-read, 0x90 for pmic-read)
    {
        MockDdr5Backend dev;
        RunResult r = runCmd(dev, {"r9-ddr5-mem", "spd-read", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"addr\":\"0xa0\"") != std::string::npos);
        CHECK(r.json.find("\"detected_addrs\"") == std::string::npos);

        r = runCmd(dev, {"r9-ddr5-mem", "pmic-read", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"dimm_count\":1") != std::string::npos);
        CHECK(r.json.find("\"addr\":\"0x90\"") != std::string::npos);
        CHECK(r.json.find("\"detected_addrs\"") == std::string::npos);
    }

    // 6. pmic-raw --addr auto on AMD AM5 (populated at 0x92 & 0x96, empty -> -ENXIO, write rejected)
    {
        MockDdr5Backend amdDev;
        amdDev.enableAmdAm5Host(0x0B00u);
        amdDev.pmicRegs.clear();
        amdDev.pmicAdcByMux.clear();
        amdDev.initPmic(0x92u, 0x78u);
        amdDev.initPmic(0x96u, 0x8Cu);

        RunResult r = runCmd(amdDev, {"r9-ddr5-mem", "pmic-raw", "--addr", "auto", "--count", "64", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"addr\":\"0x92\"") != std::string::npos);
        CHECK(r.json.find("\"detected_addrs\":[\"0x92\",\"0x96\"]") != std::string::npos);
        CHECK(amdDev.intelEfa0Touches == 0u);

        // Write with --addr auto rejected before hardware open
        r = runCmd(amdDev, {"r9-ddr5-mem", "pmic-raw", "--addr", "auto", "--reg", "0x21", "--value", "0x78", "--apply"});
        CHECK(r.code == 2 && r.opened == 0u);

        // Empty bus -> -ENXIO
        amdDev.pmicRegs.clear();
        amdDev.pmicAdcByMux.clear();
        r = runCmd(amdDev, {"r9-ddr5-mem", "pmic-raw", "--addr", "auto", "--json"});
        CHECK(r.code == 3 && r.opened == 1u);
        CHECK(r.json.find(enxioErr) != std::string::npos);
    }
}

void testMemtimeAmdUmcAndMchbarRefusal() {
    const std::string enodevErr = "\"error\":" + std::to_string(-ENODEV);

    // 1. Live AMD AM5 host (PCI 0:0.0 = 0x14d81022): default --platform auto routes to AMD UMC!
    {
        MockDdr5Backend amdDev;
        amdDev.enableAmdAm5Host(0x0B00u);
        amdDev.seedLiveGraniteUmcBanks();

        RunResult r = runCmd(amdDev, {"r9-ddr5-mem", "memtime", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"ok\":true") != std::string::npos);
        CHECK(r.json.find("\"mode\":\"live-amd-umc\"") != std::string::npos);
        CHECK(r.json.find("\"platform\":\"amd\"") != std::string::npos);
        CHECK(r.json.find("\"pci_identity\":\"0x14d81022\"") != std::string::npos);
        CHECK(r.json.find("\"active_bank_count\":2") != std::string::npos);
        CHECK(r.json.find("\"primary_bank\":0") != std::string::npos);
        CHECK(r.json.find("\"refresh_slot\":2") != std::string::npos);
        CHECK(r.json.find("\"refresh_slot_auto_detected\":true") != std::string::npos);
        CHECK(r.json.find("\"mclk_mhz\":3200") != std::string::npos);
        CHECK(r.json.find("\"mt_s\":6400") != std::string::npos);
        CHECK(r.json.find("\"tcl\":32") != std::string::npos);
        CHECK(r.json.find("\"trcdrd\":38") != std::string::npos);
        CHECK(r.json.find("\"trcdwr\":38") != std::string::npos);
        CHECK(r.json.find("\"trp\":38") != std::string::npos);
        CHECK(r.json.find("\"tras\":58") != std::string::npos);
        CHECK(r.json.find("\"trc\":156") != std::string::npos);
        CHECK(r.json.find("\"tfaw\":32") != std::string::npos);
        CHECK(r.json.find("\"trfc\":944") != std::string::npos);
        CHECK(r.json.find("\"trefi\":65535") != std::string::npos);
        CHECK(r.json.find("\"twr\":96") != std::string::npos);
        CHECK(r.json.find("\"trtp\":24") != std::string::npos);
        CHECK(r.json.find("\"trrd_l\":16") != std::string::npos);
        CHECK(r.json.find("\"trrd_s\":8") != std::string::npos);
        CHECK(r.json.find("\"twtr_l\":32") != std::string::npos);
        CHECK(r.json.find("\"twtr_s\":8") != std::string::npos);
        CHECK(r.json.find("\"gear_down_en\":true") != std::string::npos);
        CHECK(r.json.find("\"cmd2t\":false") != std::string::npos);
        CHECK(r.json.find("\"banks\":[") != std::string::npos);
        // P0 CRITICAL proof: ZERO MMIO reads, ZERO PCI 0x48/0x4C reads, ZERO SMN E4 writes!
        CHECK(amdDev.mmioReadCount == 0u && amdDev.mmioWriteCount == 0u);
        CHECK(amdDev.pci48Reads == 0u && amdDev.smnE4Writes == 0u);

        // Explicit --platform amd --bank 1 --refresh-slot 2
        r = runCmd(amdDev, {
            "r9-ddr5-mem", "memtime", "--platform", "amd", "--bank", "1", "--refresh-slot", "2", "--json"
        });
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"primary_bank\":1") != std::string::npos);
        CHECK(r.json.find("\"active_bank_count\":1") != std::string::npos);
        CHECK(r.json.find("\"trfc\":944") != std::string::npos);
        CHECK(amdDev.mmioReadCount == 0u && amdDev.pci48Reads == 0u);

        // P0 CRITICAL: explicit Intel platforms (nvl/arl/gnr) and --sagv-read MUST be refused
        // on AMD host with -ENODEV and ZERO MMIO/PCI-0x48 accesses!
        const std::vector<std::vector<std::string>> refusedCalls = {
            {"r9-ddr5-mem", "memtime", "--platform", "nvl", "--json"},
            {"r9-ddr5-mem", "memtime", "--platform", "arl", "--json"},
            {"r9-ddr5-mem", "memtime", "--platform", "gnr", "--mc-bar", "0x200000000", "--json"},
            {"r9-ddr5-mem", "memtime", "--sagv-read", "--json"},
            {"r9-ddr5-mem", "memtime", "--platform", "amd", "--sagv-read", "--json"}
        };
        for (std::size_t i = 0; i < refusedCalls.size(); ++i) {
            amdDev.mmioReadCount = 0u;
            amdDev.mmioWriteCount = 0u;
            amdDev.pci48Reads = 0u;
            r = runCmd(amdDev, refusedCalls[i]);
            CHECK(r.code == 3 && r.opened == 1u);
            CHECK(r.json.find("\"ok\":false") != std::string::npos);
            CHECK(r.json.find(enodevErr) != std::string::npos);
            CHECK(r.json.find("Intel MCHBAR timing read refused on non-Intel host; use --platform amd or auto") != std::string::npos);
            CHECK(amdDev.mmioReadCount == 0u && amdDev.mmioWriteCount == 0u && amdDev.pci48Reads == 0u);
        }

        // AMD UMC write refused cleanly before hardware open
        r = runCmd(amdDev, {
            "r9-ddr5-mem", "memtime", "--platform", "amd", "--reg", "0x02", "--value", "30", "--apply"
        });
        CHECK(r.code == 2 && r.opened == 0u);
    }

    // 2. Default --platform auto on Intel host routes to Intel NVL MCHBAR, while --platform amd is refused!
    {
        MockDdr5Backend intelDev;
        intelDev.pci000Id = 0xA7008086u;
        intelDev.smnE0Writes = 0u;

        RunResult r = runCmd(intelDev, {"r9-ddr5-mem", "memtime", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"platform\":\"nvl\"") != std::string::npos);
        CHECK(r.json.find("\"odt_matrix_enabled\":true") != std::string::npos);
        CHECK(intelDev.smnE0Writes == 0u);

        r = runCmd(intelDev, {"r9-ddr5-mem", "memtime", "--platform", "amd", "--json"});
        CHECK(r.code == 3 && r.opened == 1u);
        CHECK(r.json.find(enodevErr) != std::string::npos);
        CHECK(intelDev.smnE0Writes == 0u);
    }

    // 3. Invalid --platform rejected before hardware open
    {
        MockDdr5Backend dev;
        RunResult r = runCmd(dev, {"r9-ddr5-mem", "memtime", "--platform", "bogus"});
        CHECK(r.code == 2 && r.opened == 0u);
    }
}

void testExpo11PerProfileParity() {
    // G7 [P1]: EXPO 1.0 (0x10) and EXPO 1.1 (0x11) revision labels and per-profile
    // values + stored_enhanced_timings in both offline spd-decode and live spd-read.
    const std::string bin11 = makeTempPath("expo11.bin");
    const std::string bin10 = makeTempPath("expo10.bin");
    TempFileGuard g11(bin11);
    TempFileGuard g10(bin10);

    const Ddr5SpdImage img11 = makeValidDdr5ExpoSpdImage(0x11u, 0x11u);
    std::vector<std::uint8_t> raw11;
    CHECK(encodeDdr5SpdBin(img11, raw11) == 0);
    writeFileBytes(bin11, raw11);

    const Ddr5SpdImage img10 = makeValidDdr5ExpoSpdImage(0x10u, 0x01u);
    std::vector<std::uint8_t> raw10;
    CHECK(encodeDdr5SpdBin(img10, raw10) == 0);
    writeFileBytes(bin10, raw10);

    MockDdr5Backend dev;
    RunResult r = runCmd(dev, {"r9-ddr5-mem", "spd-decode", "--file", bin11, "--json"});
    CHECK(r.code == 0 && r.opened == 0u);
    {
        const capture_json::Json root = capture_json::Parser(r.json, 262144u, 32768u).parse();
        const capture_json::Json &expo = root.at("data").at("spd_decode").at("expo");
        CHECK(expo.at("present").text == "true");
        CHECK(capture_json::uint(expo.at("revision"), 0xFFu) == 0x11u);
        CHECK(expo.at("revision_label").text == "Rev 0x11 (1.1)");
        CHECK(expo.at("enhanced_timings_decoded").text == "true");
        const capture_json::Json &profs = expo.at("profiles");
        CHECK(profs.kind == capture_json::Json::Array && profs.items.size() == 2u);
        // Profile 1: 13 values (VDD/VDDQ/VPP + 10 primary) + 8 stored_enhanced_timings
        const capture_json::Json &p1 = profs.items[0];
        CHECK(p1.at("enabled").text == "true");
        CHECK(p1.at("enhanced_timings_enabled").kind == capture_json::Json::Null);
        CHECK(p1.at("values").items.size() == 13u);
        CHECK(p1.at("values").items[0].at("name").text == "VDD");
        CHECK(capture_json::uint(p1.at("values").items[0].at("value"), 5000u) == 1400u);
        CHECK(p1.at("values").items[0].at("unit").text == "mV");
        CHECK(p1.at("values").items[3].at("name").text == "tCK minimum");
        CHECK(capture_json::uint(p1.at("values").items[3].at("value"), 5000u) == 333u);
        CHECK(p1.at("values").items[3].at("unit").text == "ps");
        CHECK(p1.at("values").items[10].at("name").text == "tRFC1 minimum");
        CHECK(capture_json::uint(p1.at("values").items[10].at("value"), 5000u) == 295u);
        CHECK(p1.at("values").items[10].at("unit").text == "ns");
        CHECK(p1.at("stored_enhanced_timings").items.size() == 8u);
        CHECK(p1.at("stored_enhanced_timings").items[0].at("name").text == "tRRD_L minimum");
        CHECK(capture_json::uint(p1.at("stored_enhanced_timings").items[0].at("value"), 50000u) == 5000u);
        CHECK(p1.at("stored_enhanced_timings").items[0].at("unit").text == "ps");
        // Profile 2: distinct VDD=1350 mV, tCK=353 ps, tRRD_L=5100 ps
        const capture_json::Json &p2 = profs.items[1];
        CHECK(p2.at("enabled").text == "true");
        CHECK(p2.at("values").items.size() == 13u);
        CHECK(capture_json::uint(p2.at("values").items[0].at("value"), 5000u) == 1350u);
        CHECK(capture_json::uint(p2.at("values").items[3].at("value"), 5000u) == 353u);
        CHECK(p2.at("stored_enhanced_timings").items.size() == 8u);
        CHECK(capture_json::uint(p2.at("stored_enhanced_timings").items[0].at("value"), 50000u) == 5100u);
    }

    // Offline EXPO 1.0 (0x10) with Profile 1 enabled, Profile 2 disabled
    r = runCmd(dev, {"r9-ddr5-mem", "spd-decode", "--file", bin10, "--json"});
    CHECK(r.code == 0 && r.opened == 0u);
    CHECK(r.json.find("\"revision_label\":\"Rev 0x10 (1.0)\"") != std::string::npos);
    {
        const capture_json::Json root = capture_json::Parser(r.json, 262144u, 32768u).parse();
        const capture_json::Json &profs = root.at("data").at("spd_decode").at("expo").at("profiles");
        CHECK(profs.items.size() == 2u);
        CHECK(profs.items[0].at("values").items.size() == 13u);
        CHECK(profs.items[0].at("stored_enhanced_timings").items.size() == 8u);
        CHECK(profs.items[1].at("enabled").text == "false");
        CHECK(profs.items[1].at("values").items.empty());
        CHECK(profs.items[1].at("stored_enhanced_timings").items.empty());
    }

    // Live spd-read on AMD AM5 host with EXPO 1.1 image
    MockDdr5Backend amdDev;
    amdDev.enableAmdAm5Host(0x0B00u);
    amdDev.spdMr = img11.mrRegs;
    amdDev.spdNvm = img11.eeprom;
    r = runCmd(amdDev, {"r9-ddr5-mem", "spd-read", "--addr", "0xA0", "--json"});
    CHECK(r.code == 0 && r.opened == 1u);
    CHECK(r.json.find("\"revision_label\":\"Rev 0x11 (1.1)\"") != std::string::npos);
    CHECK(r.json.find("\"stored_enhanced_timings\":[") != std::string::npos);
    CHECK(r.json.find("\"tRRD_L minimum\"") != std::string::npos);
}

void testIntelOnlyLiveGuardsOnAmd() {
    // Tier 2 D10 (#585): dimm-flex live & dram-tuners live (--msr / --mchbar / --resolve-mchbar)
    // MUST refuse on AuthenticAMD with -ENODEV and ZERO EC/MSR/MMIO/PCI-0x48 ops!
    const std::string enodevErr = "\"error\":" + std::to_string(-ENODEV);
    MockDdr5Backend amdDev;
    amdDev.enableAmdAm5Host(0x0B00u);

    // 1. dimm-flex live read (default nvl & explicit arl) -> -ENODEV, 0 EC ops
    amdDev.ecReadCount = 0u;
    amdDev.ecWriteCount = 0u;
    RunResult r = runCmd(amdDev, {"r9-ddr5-mem", "dimm-flex", "--gen", "nvl", "--json"});
    CHECK(r.code == 3 && r.opened == 1u);
    CHECK(r.json.find("\"ok\":false") != std::string::npos);
    CHECK(r.json.find(enodevErr) != std::string::npos);
    CHECK(r.json.find("AuthenticAMD") != std::string::npos);
    CHECK(amdDev.ecReadCount == 0u && amdDev.ecWriteCount == 0u);

    r = runCmd(amdDev, {"r9-ddr5-mem", "dimm-flex", "--gen", "arl", "--board-product", "ROG STRIX Z890", "--json"});
    CHECK(r.code == 3 && r.opened == 1u);
    CHECK(r.json.find(enodevErr) != std::string::npos);
    CHECK(amdDev.ecReadCount == 0u && amdDev.ecWriteCount == 0u);

    // 2. dimm-flex live write without --apply still rejected before hardware open (exit 2, opened == 0)
    r = runCmd(amdDev, {"r9-ddr5-mem", "dimm-flex", "--gen", "nvl", "--enable", "true"});
    CHECK(r.code == 2 && r.opened == 0u);

    // 3. dimm-flex live write WITH --apply -> -ENODEV, 0 EC ops
    r = runCmd(amdDev, {
        "r9-ddr5-mem", "dimm-flex", "--gen", "nvl",
        "--enable", "true", "--l1", "45", "--l2", "55", "--apply", "--json"
    });
    CHECK(r.code == 3 && r.opened == 1u);
    CHECK(r.json.find(enodevErr) != std::string::npos);
    CHECK(r.json.find("AuthenticAMD") != std::string::npos);
    CHECK(amdDev.ecReadCount == 0u && amdDev.ecWriteCount == 0u);

    // 4. dimm-flex offline CSV remains fully available on AMD (0 HW opened)
    r = runCmd(amdDev, {"r9-ddr5-mem", "dimm-flex", "--csv", "30,36,36,76", "--json"});
    CHECK(r.code == 0 && r.opened == 0u);
    CHECK(r.json.find("\"canonical_csv\":\"30,36,36,76\"") != std::string::npos);

    // 5. dram-tuners live --msr read & write -> -ENODEV, 0 MSR ops
    amdDev.msrReadCount = 0u;
    amdDev.msrWriteCount = 0u;
    r = runCmd(amdDev, {"r9-ddr5-mem", "dram-tuners", "--msr", "0x150", "--json"});
    CHECK(r.code == 3 && r.opened == 1u);
    CHECK(r.json.find(enodevErr) != std::string::npos);
    CHECK(r.json.find("AuthenticAMD") != std::string::npos);
    CHECK(amdDev.msrReadCount == 0u && amdDev.msrWriteCount == 0u);

    r = runCmd(amdDev, {"r9-ddr5-mem", "dram-tuners", "--msr", "0x150", "--value", "0x1234", "--apply", "--json"});
    CHECK(r.code == 3 && r.opened == 1u);
    CHECK(r.json.find(enodevErr) != std::string::npos);
    CHECK(amdDev.msrReadCount == 0u && amdDev.msrWriteCount == 0u);

    // 6. dram-tuners live explicit --mchbar & --resolve-mchbar MMIO read/write -> -ENODEV, 0 MMIO/PCI-0x48 ops
    amdDev.mmioReadCount = 0u;
    amdDev.mmioWriteCount = 0u;
    amdDev.pci48Reads = 0u;
    r = runCmd(amdDev, {
        "r9-ddr5-mem", "dram-tuners", "--mchbar", "0xFED10000", "--offset", "0x100", "--width", "4", "--json"
    });
    CHECK(r.code == 3 && r.opened == 1u);
    CHECK(r.json.find(enodevErr) != std::string::npos);
    CHECK(r.json.find("AuthenticAMD") != std::string::npos);
    CHECK(amdDev.mmioReadCount == 0u && amdDev.mmioWriteCount == 0u && amdDev.pci48Reads == 0u);

    r = runCmd(amdDev, {
        "r9-ddr5-mem", "dram-tuners", "--mchbar", "0xFED10000",
        "--offset", "0x100", "--value", "0x12345678", "--apply", "--json"
    });
    CHECK(r.code == 3 && r.opened == 1u);
    CHECK(r.json.find(enodevErr) != std::string::npos);
    CHECK(amdDev.mmioReadCount == 0u && amdDev.mmioWriteCount == 0u && amdDev.pci48Reads == 0u);

    r = runCmd(amdDev, {
        "r9-ddr5-mem", "dram-tuners", "--resolve-mchbar", "--offset", "0x100", "--json"
    });
    CHECK(r.code == 3 && r.opened == 1u);
    CHECK(r.json.find(enodevErr) != std::string::npos);
    CHECK(amdDev.mmioReadCount == 0u && amdDev.mmioWriteCount == 0u && amdDev.pci48Reads == 0u);

    // 7. dram-tuners offline meta/path remains fully available on AMD (0 HW opened)
    r = runCmd(amdDev, {"r9-ddr5-mem", "dram-tuners", "--meta", "--path", "mrcreg\\adl\\reg1.txt", "--json"});
    CHECK(r.code == 0 && r.opened == 0u);
    CHECK(r.json.find("\"normalized_path\":\"mrcreg/adl/reg1.txt\"") != std::string::npos);
}

void testR16SprW790SafetyAndTopology() {
    const std::string enodevErr = "\"error\":" + std::to_string(-ENODEV);
    const std::string eopnotsuppErr = "\"error\":" + std::to_string(-EOPNOTSUPP);
    const std::string enxioErr = "\"error\":" + std::to_string(-ENXIO);

    // 1. P0 RCD Safety: discover emits ZERO SMBus writes + --bus ec-smbus refused on rcd-{read,write,errors}
    {
        MockDdr5Backend dev;
        dev.rcdWriteByteCount = 0u;
        RunResult r = runCmd(dev, {"r9-ddr5-mem", "rcd-read", "--discover", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"0xb2\"") != std::string::npos);
        CHECK(dev.rcdWriteByteCount == 0u);

        const std::vector<std::vector<std::string>> ecRcdCalls = {
            {"r9-ddr5-mem", "rcd-read", "--discover", "--bus", "ec-smbus", "--json"},
            {"r9-ddr5-mem", "rcd-read", "--addr", "0xBE", "--bus", "ec-smbus", "--json"},
            {"r9-ddr5-mem", "rcd-write", "--addr", "0xBE", "--cmd", "0x01", "--bus", "ec-smbus", "--apply", "--json"},
            {"r9-ddr5-mem", "rcd-errors", "--addr", "0xBE", "--bus", "ec-smbus", "--json"}
        };
        for (std::size_t i = 0; i < ecRcdCalls.size(); ++i) {
            dev.ecReadCount = 0u;
            dev.ecWriteCount = 0u;
            r = runCmd(dev, ecRcdCalls[i]);
            CHECK(r.code == 3 && r.opened == 0u);
            CHECK(r.json.find("\"ok\":false") != std::string::npos);
            CHECK(r.json.find(enodevErr) != std::string::npos);
            CHECK(r.json.find("\"hardware_accessed\":false") != std::string::npos);
            CHECK(r.json.find("DDR5 RCD is not wired to ASUS EC SMBus Port 1 (0xBC/0xBE are motherboard VRMs)") != std::string::npos);
            CHECK(dev.ecReadCount == 0u && dev.ecWriteCount == 0u);
        }
    }

    // 2. SPR-WS (06_8F) IMC Topology on memtime --platform auto|spr + refusal of client/GNR/SAGV ops
    {
        MockDdr5Backend sprDev;
        sprDev.enableSprW790Host(true, true);

        for (const char *plat : {"auto", "spr"}) {
            sprDev.pci48Reads = 0u;
            sprDev.mmioWriteCount = 0u;
            RunResult r = runCmd(sprDev, {"r9-ddr5-mem", "memtime", "--platform", plat, "--json"});
            CHECK(r.code == 0 && r.opened == 1u);
            CHECK(r.json.find("\"mode\":\"live-spr-imc-topology\"") != std::string::npos);
            CHECK(r.json.find("\"platform\":\"spr\"") != std::string::npos);
            CHECK(r.json.find("\"timings_supported\":false") != std::string::npos);
            CHECK(r.json.find("\"ubox_bus\":\"0xfe\"") != std::string::npos);
            CHECK(r.json.find("\"mmio_base\":\"0x00000000df800000\"") != std::string::npos);
            CHECK(r.json.find("\"ecc_enabled\":true") != std::string::npos);
            CHECK(r.json.find("\"populated_dimm_count\":2") != std::string::npos);
            CHECK(r.json.find("\"rank_label\":\"1R\"") != std::string::npos);
            CHECK(r.json.find("\"rank_label\":\"2R\"") != std::string::npos);
            CHECK(r.json.find("\"clock_gated\":true") != std::string::npos);
            CHECK(sprDev.pci48Reads == 0u && sprDev.mmioWriteCount == 0u);
        }

        // Explicit --platform spr write refused with -EOPNOTSUPP before opening hardware
        RunResult rw = runCmd(sprDev, {
            "r9-ddr5-mem", "memtime", "--platform", "spr", "--reg", "0x02", "--value", "16", "--apply", "--json"
        });
        CHECK(rw.code == 2 && rw.opened == 0u);
        CHECK(rw.json.find(eopnotsuppErr) != std::string::npos);
        CHECK(rw.json.find("\"hardware_accessed\":false") != std::string::npos);

        // Explicit --platform nvl|arl|gnr & --sagv-read/--sagv-set/--trdpden refused with -ENODEV, hardware_accessed:false, 0 MCHBAR/MMIO reads
        const std::vector<std::vector<std::string>> sprRefused = {
            {"r9-ddr5-mem", "memtime", "--platform", "nvl", "--json"},
            {"r9-ddr5-mem", "memtime", "--platform", "arl", "--json"},
            {"r9-ddr5-mem", "memtime", "--platform", "gnr", "--json"},
            {"r9-ddr5-mem", "memtime", "--platform", "gnr", "--mc-bar", "0x200000000", "--json"},
            {"r9-ddr5-mem", "memtime", "--sagv-read", "--json"},
            {"r9-ddr5-mem", "memtime", "--sagv-set", "2", "--apply", "--json"},
            {"r9-ddr5-mem", "memtime", "--trdpden", "0x5A", "--apply", "--json"}
        };
        for (std::size_t i = 0; i < sprRefused.size(); ++i) {
            sprDev.pci48Reads = 0u;
            sprDev.mmioReadCount = 0u;
            sprDev.mmioWriteCount = 0u;
            sprDev.msrWriteCount = 0u;
            RunResult r = runCmd(sprDev, sprRefused[i]);
            CHECK(r.code == 3 && r.opened == 1u);
            CHECK(r.json.find(enodevErr) != std::string::npos);
            CHECK(r.json.find("\"hardware_accessed\":false") != std::string::npos);
            CHECK(sprDev.pci48Reads == 0u && sprDev.mmioReadCount == 0u &&
                  sprDev.mmioWriteCount == 0u && sprDev.msrWriteCount == 0u);
        }
    }

    // 3. dimm-flex SPR-WS + PCI 00:00.0 0x09A0..0x09B0 guard (kills bogus 147 C!) + --gen auto|adl|arl|nvl
    {
        MockDdr5Backend sprDev;
        sprDev.enableSprW790Host(true, true);

        const std::vector<std::vector<std::string>> flexRefused = {
            {"r9-ddr5-mem", "dimm-flex", "--json"},
            {"r9-ddr5-mem", "dimm-flex", "--gen", "auto", "--json"},
            {"r9-ddr5-mem", "dimm-flex", "--gen", "nvl", "--json"},
            {"r9-ddr5-mem", "dimm-flex", "--gen", "arl", "--json"},
            {"r9-ddr5-mem", "dimm-flex", "--gen", "adl", "--json"},
            {"r9-ddr5-mem", "dimm-flex", "--enable", "true", "--l1", "45", "--l2", "55", "--apply", "--json"}
        };
        for (std::size_t i = 0; i < flexRefused.size(); ++i) {
            sprDev.ecReadCount = 0u;
            sprDev.ecWriteCount = 0u;
            RunResult r = runCmd(sprDev, flexRefused[i]);
            CHECK(r.code == 3 && r.opened == 1u);
            CHECK(r.json.find(enodevErr) != std::string::npos);
            CHECK(r.json.find("\"hardware_accessed\":false") != std::string::npos);
            CHECK(r.json.find("147") == std::string::npos);
            CHECK(sprDev.ecReadCount == 0u && sprDev.ecWriteCount == 0u);
        }

        // Defense-in-depth Layer A (CPUID leaf 1 guard independent of PCI 00:00.0 0x09A0..0x09B0):
        // e.g. SPR (06_8F) or RKL (06_A7) with non-server PCI ID MUST still refuse with 0 EC ops!
        {
            MockDdr5Backend cpuidOnlySpr;
            cpuidOnlySpr.intelCpuid = true;
            cpuidOnlySpr.cpuidLeaf1Eax = 0x000806F8u; // SPR 06_8F
            cpuidOnlySpr.pci000Id = 0x4C438086u;      // Non-0x09A0..0x09B0 PCI ID
            cpuidOnlySpr.ecRam[0x010Du] = 0x93u;
            cpuidOnlySpr.ecReadCount = 0u;
            cpuidOnlySpr.ecWriteCount = 0u;
            RunResult rc1 = runCmd(cpuidOnlySpr, {"r9-ddr5-mem", "dimm-flex", "--json"});
            CHECK(rc1.code == 3 && rc1.opened == 1u);
            CHECK(rc1.json.find(enodevErr) != std::string::npos);
            CHECK(rc1.json.find("\"hardware_accessed\":false") != std::string::npos);
            CHECK(cpuidOnlySpr.ecReadCount == 0u && cpuidOnlySpr.ecWriteCount == 0u);
        }

        // Defense-in-depth Layer B (PCI 00:00.0 0x09A0..0x09B0 guard even when CPUID leaf 1 == 0!)
        sprDev.cpuidLeaf1Eax = 0u;
        sprDev.ecReadCount = 0u;
        sprDev.ecWriteCount = 0u;
        RunResult rp = runCmd(sprDev, {"r9-ddr5-mem", "dimm-flex", "--json"});
        CHECK(rp.code == 3 && rp.opened == 1u);
        CHECK(rp.json.find(enodevErr) != std::string::npos);
        CHECK(rp.json.find("\"hardware_accessed\":false") != std::string::npos);
        CHECK(sprDev.ecReadCount == 0u && sprDev.ecWriteCount == 0u);

        // Offline CSV remains 100% ungated on SPR-WS
        RunResult rcsv = runCmd(sprDev, {"r9-ddr5-mem", "dimm-flex", "--csv", "30,36,36,76", "--json"});
        CHECK(rcsv.code == 0 && rcsv.opened == 0u);

        // Auto-gen & per-gen enforcement on ARL (06_C6)
        MockDdr5Backend arlDev;
        arlDev.intelCpuid = true;
        arlDev.cpuidLeaf1Eax = 0x000C0660u; // Family 6, Model 0xC6 (ARL)
        arlDev.pci000Id = 0x7D008086u;
        RunResult rArlAuto = runCmd(arlDev, {"r9-ddr5-mem", "dimm-flex", "--board-product", "ROG STRIX Z890", "--json"});
        CHECK(rArlAuto.code == 0 && rArlAuto.opened == 1u);
        CHECK(rArlAuto.json.find("\"gen\":\"arl\"") != std::string::npos);
        CHECK(rArlAuto.json.find("\"temp_ec_reg\":\"0x05\"") != std::string::npos);

        arlDev.ecReadCount = 0u;
        RunResult rArlWrongGen = runCmd(arlDev, {"r9-ddr5-mem", "dimm-flex", "--gen", "adl", "--json"});
        CHECK(rArlWrongGen.code == 3 && rArlWrongGen.opened == 1u);
        CHECK(rArlWrongGen.json.find(enodevErr) != std::string::npos);
        CHECK(rArlWrongGen.json.find("\"hardware_accessed\":false") != std::string::npos);
        CHECK(arlDev.ecReadCount == 0u);
    }

    // 4. ensureMbSmb (W790 PCI 00:1f.4 8086:7aa3 class 0x0c05 BAR4 0x0781 -> 0x0780) + SPR-WS I3C diagnostic
    {
        MockDdr5Backend pch0780Dev;
        pch0780Dev.enableSprW790Host(true, true);

        // Auto-discovers 0x0780 on pmic-read, rcd-errors, and spd-read with 0 touches to 0xEFA0!
        RunResult r = runCmd(pch0780Dev, {"r9-ddr5-mem", "pmic-read", "--addr", "0x90", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(pch0780Dev.customSmbTouches > 0u && pch0780Dev.intelEfa0Touches == 0u);

        pch0780Dev.customSmbTouches = 0u;
        r = runCmd(pch0780Dev, {"r9-ddr5-mem", "rcd-errors", "--addr", "0xB2", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(pch0780Dev.customSmbTouches > 0u && pch0780Dev.intelEfa0Touches == 0u);

        pch0780Dev.customSmbTouches = 0u;
        r = runCmd(pch0780Dev, {"r9-ddr5-mem", "spd-read", "--addr", "0xA0", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(pch0780Dev.customSmbTouches > 0u && pch0780Dev.intelEfa0Touches == 0u);

        // Explicit --smbus-base override honored without overwriting
        pch0780Dev.customSmbTouches = 0u;
        r = runCmd(pch0780Dev, {"r9-ddr5-mem", "pmic-read", "--smbus-base", "0x0780", "--addr", "0x90", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(pch0780Dev.customSmbTouches > 0u && pch0780Dev.intelEfa0Touches == 0u);

        // SPR-WS with 0 DDR5 devices on PCH SMBus -> clear CPU-internal I3C BIOS SAI-locked diagnostic
        pch0780Dev.useSpdAddrList = true;
        pch0780Dev.spdAddrs.clear();
        pch0780Dev.pmicRegs.clear();
        pch0780Dev.pmicAdcByMux.clear();
        pch0780Dev.ckdAddr = 0x00u;
        pch0780Dev.rcdAddr = 0x00u;

        r = runCmd(pch0780Dev, {"r9-ddr5-mem", "spd-read", "--addr", "auto", "--json"});
        CHECK(r.code == 3 && r.opened == 1u);
        CHECK(r.json.find(enxioErr) != std::string::npos);
        CHECK(r.json.find("BIOS SAI-locked") != std::string::npos);
        CHECK(pch0780Dev.intelEfa0Touches == 0u);

        r = runCmd(pch0780Dev, {"r9-ddr5-mem", "pmic-read", "--addr", "auto", "--json"});
        CHECK(r.code == 3 && r.opened == 1u);
        CHECK(r.json.find(enxioErr) != std::string::npos);
        CHECK(r.json.find("BIOS SAI-locked") != std::string::npos);

        r = runCmd(pch0780Dev, {"r9-ddr5-mem", "pmic-raw", "--addr", "auto", "--json"});
        CHECK(r.code == 3 && r.opened == 1u);
        CHECK(r.json.find(enxioErr) != std::string::npos);
        CHECK(r.json.find("BIOS SAI-locked") != std::string::npos);

        r = runCmd(pch0780Dev, {"r9-ddr5-mem", "ckd-read", "--discover", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"discovered_addrs\":[]") != std::string::npos);
        CHECK(r.json.find("BIOS SAI-locked") != std::string::npos);

        r = runCmd(pch0780Dev, {"r9-ddr5-mem", "rcd-read", "--discover", "--json"});
        CHECK(r.code == 0 && r.opened == 1u);
        CHECK(r.json.find("\"discovered_addrs\":[]") != std::string::npos);
        CHECK(r.json.find("BIOS SAI-locked") != std::string::npos);
    }
}

} // namespace

int main() {
    testApiAndCatalogParity();
    testSpdSubcommands();
    testPmicAndCriticalCf9Gate();
    testCkdAndRcdSubcommands();
    testDimmFlexMemtimeAndDramTuners();
    testAmdAm5FchSmbAutoAndExplicit();
    testAutoAddrDiscovery();
    testMemtimeAmdUmcAndMchbarRefusal();
    testExpo11PerProfileParity();
    testIntelOnlyLiveGuardsOnAmd();
    testR16SprW790SafetyAndTopology();
    std::cout << "r9_d10_cli_test: ALL PASS (" << gChecks << " checks)\n";
    return 0;
}
