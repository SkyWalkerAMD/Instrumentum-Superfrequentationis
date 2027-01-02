// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d05_cmd.h"

#include "core/r8_bus_vrm.h"
#include "core/r84_s02b_board_eng.h"
#include "core/r9_parity_catalog.h"

#include <algorithm>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cmath>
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

using namespace octool::cli;
using namespace octool::core;

namespace {

int gChecksPassed = 0;

// Cross-platform temp directory selection (NEVER writes to C:\ on Windows if TEMP/TMPDIR set).
std::string testTempDir() {
    const char *envKeys[3] = {"TMPDIR", "TEMP", "TMP"};
    for (std::size_t i = 0; i < 3u; ++i) {
        const char *val = std::getenv(envKeys[i]);
        if (val && val[0] != '\0') {
            std::string s(val);
            while (!s.empty() && (s.back() == '/' || s.back() == '\\')) s.pop_back();
            return s;
        }
    }
    return "/tmp";
}

struct TempFileGuard {
    std::string path;
    explicit TempFileGuard(const std::string &name)
        : path(testTempDir() + "/" + name) {}
    ~TempFileGuard() {
        if (!path.empty()) (void)std::remove(path.c_str());
    }
};

void writeTextFile(const std::string &path, const std::string &content) {
    std::ofstream ofs(path.c_str(), std::ios::binary | std::ios::trunc);
    assert(ofs.is_open());
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.flush();
    assert(ofs.good());
}

void writeBinFile(const std::string &path, const std::vector<std::uint8_t> &bytes) {
    std::ofstream ofs(path.c_str(), std::ios::binary | std::ios::trunc);
    assert(ofs.is_open());
    if (!bytes.empty()) {
        ofs.write(reinterpret_cast<const char *>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    ofs.flush();
    assert(ofs.good());
}

std::vector<std::uint8_t> readBinFile(const std::string &path) {
    std::ifstream ifs(path.c_str(), std::ios::binary);
    assert(ifs.is_open());
    return std::vector<std::uint8_t>(
        (std::istreambuf_iterator<char>(ifs)),
        std::istreambuf_iterator<char>());
}

bool hasSubstr(const std::string &haystack, const std::string &needle) {
    return haystack.find(needle) != std::string::npos;
}

double extractJsonDouble(const std::string &json, const std::string &key) {
    const std::string pat = "\"" + key + "\":";
    const std::size_t pos = json.find(pat);
    assert(pos != std::string::npos);
    const char *start = json.c_str() + pos + pat.size();
    char *end = nullptr;
    const double val = std::strtod(start, &end);
    assert(end != start && std::isfinite(val));
    return val;
}

std::string errnoJsonField(int negErr) {
    return "\"error\":" + std::to_string(negErr);
}

// ============================================================================
// Full-Fidelity Mock HardwareBackend for End-to-End D05 Live CLI Testing
// Simulates:
//   - EC Port 0x66/0x62 banked RAM + EC-SMBus mailbox (0x06..0x0b) + EC-I2C (0x30/0x31)
//   - PCH SMBus at 0xEFA0 (byte/word/block/probe + bounded I2C Read)
//   - Nuvoton SuperIO (0x2E/0x2F cfg, 0x295/0x296 HWM banks 0..7 incl. PECI Bank 7)
//   - SIO_SMB at 0x0B00..0x0B0F & SB-RMI at 0x0B20..0x0B2F
// ============================================================================

struct D05MockState {
    // EC state (0x66/0x62)
    std::uint8_t ecBank = 0u;
    std::uint8_t ecPendingCmd = 0u;
    int ecWriteStage = 0; // 0=idle, 1=expect offset, 2=expect data
    std::uint8_t ecPendingOffset = 0u;
    std::uint8_t ecObfData = 0u;
    bool ecObfReady = false;
    std::map<std::uint16_t, std::uint8_t> ecRam;      // (bank << 8) | offset
    std::map<std::uint32_t, std::uint8_t> fivrDomain; // (dom << 16) | (1 << 8) | offset

    // EC-SMBus virtual devices (paged for MPS2971)
    std::map<std::uint8_t, std::uint8_t> ecSmbPage;
    std::map<std::uint32_t, std::uint8_t> ecSmbByte;  // (addr << 16) | (page << 8) | reg
    std::map<std::uint32_t, std::uint16_t> ecSmbWord; // (addr << 16) | (page << 8) | reg
    std::map<std::uint16_t, std::vector<std::uint8_t>> ecSmbBlock; // (addr << 8) | reg
    std::vector<std::uint8_t> ecSmbPresentAddrs;

    // EC-I2C devices (e.g. ADL ClockGen @ 0xD2)
    std::map<std::uint16_t, std::vector<std::uint8_t>> ecI2cRegs; // (addr << 8) | reg

    // PCH SMBus at pchIoBase (default 0xEFA0) + optional PCI 0:1f.4 BAR4/BAR0 discovery config
    std::uint16_t pchIoBase = 0xEFA0u;
    std::uint32_t pciPchSmbId = 0x00000000u;       // PCI 0:1f.4 +0x00
    std::uint32_t pciPchSmbCmd = 0x00000000u;      // PCI 0:1f.4 +0x04
    std::uint32_t pciPchSmbClassRev = 0x00000000u; // PCI 0:1f.4 +0x08
    std::uint32_t pciPchSmbBar0Lo = 0x00000000u;   // PCI 0:1f.4 +0x10
    std::uint32_t pciPchSmbBar0Hi = 0x00000000u;   // PCI 0:1f.4 +0x14
    std::uint32_t pciPchSmbBar4 = 0x00000000u;     // PCI 0:1f.4 +0x20
    unsigned pchDefaultEfa0IoOps = 0u;
    std::uint8_t pchHstSts = 0u;
    std::uint8_t pchHstCmd = 0u;
    std::uint8_t pchXmitSlva = 0u;
    std::uint8_t pchD0 = 0u;
    std::uint8_t pchD1 = 0u;
    std::uint8_t pchAuxCtl = 0u;
    std::vector<std::uint8_t> pchBlockBuf;
    std::size_t pchBlockPos = 0u;
    std::map<std::uint16_t, std::uint8_t> pchByte;  // (addr << 8) | cmd
    std::map<std::uint16_t, std::uint16_t> pchWord; // (addr << 8) | cmd
    std::vector<std::uint8_t> pchPresentAddrs;
    unsigned pchIntelIoOps = 0u;

    // EC Bank-1 write counter (for verifying zero EC[1,0x37] writes on unpopulated FIVR)
    unsigned ecWriteCount = 0u;
    bool peciLiveSelfClear = false;
    unsigned peciBusyReadsLeft = 0u;

    // Optional PCI host + AMD FCH SMBus mock (disabled by default for legacy Intel test preservation)
    bool amdCpu = false;
    unsigned totalIoOps = 0u;
    std::uint32_t pciHostId = 0x00000000u;     // PCI 0:0.0
    std::uint32_t pciFchSmbId = 0x00000000u;   // PCI 0:20.0 (0:0x14.0)
    bool enableAmdFchSmb = false;
    std::uint16_t amdFchIoBase = 0x0B00u;
    std::uint8_t fchHstSts = 0u;
    std::uint8_t fchHstCmd = 0u;
    std::uint8_t fchXmitSlva = 0u;
    std::uint8_t fchD0 = 0u;
    std::uint8_t fchD1 = 0u;
    std::map<std::uint16_t, std::uint8_t> fchByte;  // (addr << 8) | cmd
    std::map<std::uint16_t, std::uint16_t> fchWord; // (addr << 8) | cmd
    std::vector<std::uint8_t> fchPresentAddrs;
    std::vector<std::uint8_t> fchSendByteLog;
    unsigned amdFchIoOps = 0u;

    // Nuvoton SuperIO (0x2E/0x2F, HWM 0x295/0x296, SIO_SMB 0x0B00, SB-RMI 0x0B20)
    std::uint8_t sioIdx = 0u;
    std::uint8_t sioLdn = 0u;
    std::map<std::uint16_t, std::uint8_t> sioCfg; // (ldn << 8) | reg
    std::uint8_t hwmIdx = 0u;
    std::uint8_t hwmBank = 0u;
    std::map<std::uint16_t, std::uint8_t> hwmReg; // (bank << 8) | reg
    unsigned peciTriggerCount = 0u;
    unsigned sioPort022dWrites = 0u;
    std::uint8_t sioPort022dLastVal = 0u;

    // SIO_SMB @ 0x0B00 (real Nuvoton offsets: +0x00/+0x01 data, +0x02 proto, +0x03 reg,
    //                   +0x04 ctrl/start, +0x05 slave addr, +0x09 err status, +0x0E busy/done, +0x0F bank)
    std::uint8_t sioSmbDataLo = 0u;
    std::uint8_t sioSmbDataHi = 0u;
    std::uint8_t sioSmbProto = 0u;
    std::uint8_t sioSmbAddr = 0u;
    std::uint8_t sioSmbReg = 0u;
    std::uint8_t sioSmbCtrl = 0u;
    std::uint8_t sioSmbErr = 0u;
    std::uint8_t sioSmbBusy = 0x02u;
    std::uint8_t sioSmbBank = 0u;
    std::map<std::uint8_t, std::uint8_t> sioSmbCfg;
    std::map<std::uint16_t, std::uint8_t> sioSmbByte;  // (addr << 8) | reg
    std::map<std::uint16_t, std::uint16_t> sioSmbWord; // (addr << 8) | reg
    std::vector<std::uint8_t> sioSmbPresentAddrs;

    // SB-RMI @ 0x0B20 (real Nuvoton SIO SMBus port map + reg 0x40=0x01 trigger / 0x02 bit 1 poll)
    std::uint8_t sbrmiAddr = 0u;
    std::uint8_t sbrmiProto = 0u;
    std::uint8_t sbrmiReg = 0u;
    std::uint8_t sbrmiVal = 0u;
    std::uint8_t sbrmiCtrl = 0u;
    std::uint8_t sbrmiErr = 0u;
    std::uint8_t sbrmiBusy = 0x02u;
    std::uint8_t sbrmiBank = 0u;
    std::uint8_t sbrmiTsiCtrl = 0u;
    bool sbrmiMailboxTriggered = false;
    std::vector<std::uint8_t> sbrmiPcWr;
    std::vector<std::uint8_t> sbrmiPcRd;
    std::size_t sbrmiPcRdPos = 0u;
    std::map<std::uint16_t, std::uint8_t> sbrmiRegs; // (addr << 8) | reg
    std::vector<std::uint8_t> sbrmiPresentAddrs;

    D05MockState() {
        // EC defaults
        ecRam[(0u << 8u) | 0x01u] = 0x00u; // ADL ClockGen gate open
        ecRam[(0u << 8u) | 0x38u] = 0xAAu; // Bank 0 0x38 sentinel (BUG-06: stopEcPeci must NOT touch!)
        ecRam[(1u << 8u) | 0x38u] = 0x01u; // Bank 1 0x38 EC PECI enable (BUG-06: cleared to 0 by stopEcPeci!)
        ecRam[(0u << 8u) | 0x3Bu] = 42u;   // EC CPU temp = 42 C
        ecRam[(0u << 8u) | 0x40u] = 0xFFu; // VRM flag bit 6 set initially
        ecRam[(0u << 8u) | 0xF1u] = 0x2Cu; // EC LL code -> 0.97 mOhm for checkvrm=4
        // Mode 0 ClockGen: N=1000 (0x3E8), divCode=9 (div=10) -> BCLK = 100.0 MHz
        ecRam[(2u << 8u) | 0xC3u] = 0x93u;
        ecRam[(2u << 8u) | 0xC4u] = 0xE8u;
        // ADL ClockGen 0xD2 reg 0xE0: div = 100.0 -> {100, 0,0,0, 0,0,0,0}
        ecI2cRegs[(0xD2u << 8u) | 0xE0u] = {100u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};

        // FIVR domains: set domain 4 (Core) normal = 1000 mV (320 << 6 = 0x5000)
        fivrDomain[(4u << 16u) | (1u << 8u) | 0x28u] = 0x50u;
        fivrDomain[(4u << 16u) | (1u << 8u) | 0x29u] = 0x00u;
        // FIVR ADC Core0 (Bank 3 0x20/0x21) = 1200 mV (384 << 6 = 0x6000)
        ecRam[(3u << 8u) | 0x20u] = 0x60u;
        ecRam[(3u << 8u) | 0x21u] = 0x00u;

        // EC-SMBus devices: 0x40 (MPS2971), 0x44 (Zenith SOC / vrm1405), 0x80 (general)
        ecSmbPresentAddrs = {0x40u, 0x44u, 0x80u};
        ecSmbByte[(0x80u << 16u) | 0x10u] = 0x5Au;
        ecSmbWord[(0x80u << 16u) | 0x20u] = 0x1234u;
        ecSmbBlock[(0x80u << 8u) | 0x30u] = {0x11u, 0x22u, 0x33u, 0x44u};
        // MPS2971 @ 0x40
        ecSmbWord[(0x40u << 16u) | (2u << 8u) | 0x09u] = 0x000Fu;
        ecSmbWord[(0x40u << 16u) | (2u << 8u) | 0x06u] = 0x1200u;
        ecSmbWord[(0x40u << 16u) | (0u << 8u) | 0x21u] = 0x0200u;
        ecSmbWord[(0x40u << 16u) | (0u << 8u) | 0x6Bu] = 0x007Fu;
        ecSmbWord[(0x40u << 16u) | (2u << 8u) | 0x03u] = 0x0001u;
        ecSmbWord[(0x40u << 16u) | (0u << 8u) | 0x5Fu] = 0x0000u;
        // Zenith SOC / vrm1405 @ 0x44
        for (unsigned i = 0; i < 84u; ++i) {
            ecSmbByte[(0x44u << 16u) | i] = static_cast<std::uint8_t>(i & 0xFFu);
        }
        ecSmbByte[(0x44u << 16u) | 0x8Bu] = 80u;  // 1250 mV
        ecSmbByte[(0x44u << 16u) | 0x8Cu] = 20u;  // 20 A
        ecSmbByte[(0x44u << 16u) | 0x8Du] = 45u;  // 45 C
        ecSmbByte[(0x44u << 16u) | 0x88u] = 96u;  // 12000 mV
        ecSmbByte[(0x44u << 16u) | 0x89u] = 16u;  // 2 A
        // VRM132 Page 7 telemetry words @ 0x44 with 0xF800 high-bit garbage (BUG-09)
        ecSmbWord[(0x44u << 16u) | (7u << 8u) | 0x16u] = 4000u;                              // 976.0 mV
        ecSmbWord[(0x44u << 16u) | (7u << 8u) | 0x18u] = static_cast<std::uint16_t>(0xF800u | 200u); // 50.0 A
        ecSmbWord[(0x44u << 16u) | (7u << 8u) | 0x2Cu] = static_cast<std::uint16_t>(0xF800u | 300u); // 150.0 W
        ecSmbWord[(0x44u << 16u) | (7u << 8u) | 0x1Au] = static_cast<std::uint16_t>(0xF800u | 48u);  // 48.0 C
        ecSmbWord[(0x44u << 16u) | (7u << 8u) | 0x10u] = static_cast<std::uint16_t>(0xF800u | 384u); // 12000.0 mV
        ecSmbWord[(0x44u << 16u) | (7u << 8u) | 0x12u] = static_cast<std::uint16_t>(0xF800u | 64u);  // 8.0 A
        ecSmbWord[(0x44u << 16u) | (7u << 8u) | 0x2Eu] = static_cast<std::uint16_t>(0xF800u | 192u); // 96.0 W

        // PCH SMBus devices: 0x50, 0x76 (IR3520)
        pchPresentAddrs = {0x50u, 0x76u};
        pchByte[(0x50u << 8u) | 0x01u] = 0xABu;
        pchWord[(0x50u << 8u) | 0x02u] = 0xBEEFu;
        pchByte[(0x76u << 8u) | 0xFCu] = 0x49u; // IR3520 ID
        for (unsigned i = 0; i < 84u; ++i) {
            pchByte[(0x76u << 8u) | i] = static_cast<std::uint8_t>((i + 1u) & 0xFFu);
        }
        pchBlockBuf = {0xDEu, 0xADu, 0xBEu, 0xEFu};

        // SuperIO config (LDN 0x0B): HWM base 0x0290, SIO_SMB base 0x0B00, SB-RMI base 0x0B20
        sioCfg[(0x0Bu << 8u) | 0x60u] = 0x02u;
        sioCfg[(0x0Bu << 8u) | 0x61u] = 0x90u;
        sioCfg[(0x0Bu << 8u) | 0x62u] = 0x0Bu;
        sioCfg[(0x0Bu << 8u) | 0x63u] = 0x00u;
        sioCfg[(0x0Bu << 8u) | 0x66u] = 0x0Bu;
        sioCfg[(0x0Bu << 8u) | 0x67u] = 0x20u;
        // HWM Bank 0 reg 0x4F = Nuvoton VID Hi 0xA3
        hwmReg[(0u << 8u) | 0x4Fu] = 0xA3u;
        // HWM Bank 4 VCORE (0x80) = 150 -> 1200 mV, TSI0_TEMP (0x09) = 55 C
        hwmReg[(4u << 8u) | 0x80u] = 150u;
        hwmReg[(4u << 8u) | 0x09u] = 55u;
        // HWM Bank 7 PECI (BUG-06): TjMax = 100 C, FCS @ 0x25 (NOT 0x24), GetTemp @ 0x31/0x32 (NOT 0x2B/0x2C)
        // delta = -30 C (-(30 << 6) = 0xF880 -> lo=0x80, hi=0xF8)
        hwmReg[(7u << 8u) | 0x09u] = 100u;
        hwmReg[(7u << 8u) | 0x24u] = 0x11u; // Wrong legacy reg sentinel
        hwmReg[(7u << 8u) | 0x25u] = 0x80u; // Real FCS done reg
        hwmReg[(7u << 8u) | 0x2Au] = 0x40u; // CC Pass
        hwmReg[(7u << 8u) | 0x2Bu] = 0x00u; // Deliberately 0 to prove GetTemp reads 0x31/0x32
        hwmReg[(7u << 8u) | 0x2Cu] = 0x00u;
        hwmReg[(7u << 8u) | 0x2Du] = 0x34u;
        hwmReg[(7u << 8u) | 0x2Eu] = 0x12u;
        hwmReg[(7u << 8u) | 0x31u] = 0x80u;
        hwmReg[(7u << 8u) | 0x32u] = 0xF8u;

        // SIO_SMB devices
        sioSmbPresentAddrs = {0x52u};
        sioSmbByte[(0x52u << 8u) | 0x00u] = 0x33u;
        sioSmbWord[(0x52u << 8u) | 0x04u] = 0xCAFEu;

        // SB-RMI devices (BUG-04: reg 0x02 bit 1 starts 0 and latches 0x02 on trigger 0x40 = 0x01!)
        sbrmiPresentAddrs = {0x78u};
        sbrmiRegs[(0x78u << 8u) | 0x00u] = 0x01u;
        sbrmiRegs[(0x78u << 8u) | 0x01u] = 0x21u;
        sbrmiRegs[(0x78u << 8u) | 0x02u] = 0x00u; // Not ready until trigger 0x40 = 0x01
        sbrmiRegs[(0x78u << 8u) | 0x37u] = 0x00u; // Mailbox Success
        sbrmiRegs[(0x78u << 8u) | 0x3Fu] = 0x80u; // Left 0x80 to prove reg 0x02 bit 1 is polled
        sbrmiRegs[(0x78u << 8u) | 0x31u] = 0x11u;
        sbrmiRegs[(0x78u << 8u) | 0x32u] = 0x22u;
        sbrmiRegs[(0x78u << 8u) | 0x33u] = 0x33u;
        sbrmiRegs[(0x78u << 8u) | 0x34u] = 0x44u;
        sbrmiPcRd = {0x00u, 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0x01u, 0x02u, 0x03u, 0x04u};
    }

    std::uint32_t ecSmbPagedKey(std::uint8_t addr, std::uint8_t reg) const {
        auto it = ecSmbPage.find(addr);
        const std::uint8_t page = (it != ecSmbPage.end()) ? it->second : 0u;
        return (static_cast<std::uint32_t>(addr) << 16u) |
               (static_cast<std::uint32_t>(page) << 8u) | reg;
    }

    std::uint8_t readEcRam(std::uint8_t bank, std::uint8_t offset) const {
        const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | offset);
        if (bank == 1u && (offset == 0x28u || offset == 0x29u || offset == 0x2Cu || offset == 0x2Du)) {
            auto domIt = ecRam.find(static_cast<std::uint16_t>((1u << 8u) | 0x37u));
            const std::uint8_t dom = (domIt != ecRam.end()) ? domIt->second : 0u;
            const std::uint32_t dk = (static_cast<std::uint32_t>(dom) << 16u) | k;
            auto it = fivrDomain.find(dk);
            return (it != fivrDomain.end()) ? it->second : 0u;
        }
        auto it = ecRam.find(k);
        return (it != ecRam.end()) ? it->second : 0u;
    }

    void writeEcRam(std::uint8_t bank, std::uint8_t offset, std::uint8_t val) {
        ++ecWriteCount;
        const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | offset);
        ecRam[k] = val;
        if (bank == 1u && (offset == 0x28u || offset == 0x29u || offset == 0x2Cu || offset == 0x2Du)) {
            const std::uint8_t dom = ecRam[static_cast<std::uint16_t>((1u << 8u) | 0x37u)];
            const std::uint32_t dk = (static_cast<std::uint32_t>(dom) << 16u) | k;
            fivrDomain[dk] = val;
        }
        if (bank == 0u && offset == 0x00u) {
            handleEcMailboxCommand(val);
        }
    }

    void handleEcMailboxCommand(std::uint8_t op) {
        const std::uint8_t addr = ecRam[(0u << 8u) | 0x02u];
        const std::uint8_t reg = ecRam[(0u << 8u) | 0x03u];
        const std::uint8_t len = ecRam[(0u << 8u) | 0x24u];
        const bool present = std::find(ecSmbPresentAddrs.begin(), ecSmbPresentAddrs.end(), addr) != ecSmbPresentAddrs.end();

        if (op == 0x31u) { // Rd_EC_I2C_Cmd
            const std::uint16_t ik = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | reg);
            const auto &vec = ecI2cRegs[ik];
            for (std::size_t i = 0; i < 32u && i < len; ++i) {
                ecRam[static_cast<std::uint16_t>(0x04u + i)] = (i < vec.size()) ? vec[i] : 0u;
            }
            ecRam[(0u << 8u) | 0x01u] = 0x80u;
            return;
        }
        if (op == 0x30u) { // Wr_EC_I2C_Cmd
            const std::uint16_t ik = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | reg);
            std::vector<std::uint8_t> vec;
            for (std::size_t i = 0; i < 32u && i < len; ++i) {
                vec.push_back(ecRam[static_cast<std::uint16_t>(0x04u + i)]);
            }
            ecI2cRegs[ik] = vec;
            ecRam[(0u << 8u) | 0x01u] = 0x80u;
            return;
        }

        if (!present) {
            ecRam[(0u << 8u) | 0x01u] = 0x90u; // Done + error
            return;
        }
        if (op == 0x07u) { // RdSmbByte
            ecRam[(0u << 8u) | 0x04u] = ecSmbByte[ecSmbPagedKey(addr, reg)];
            ecRam[(0u << 8u) | 0x01u] = 0x80u;
        } else if (op == 0x06u) { // WrSmbByte
            const std::uint8_t v = ecRam[(0u << 8u) | 0x04u];
            if (reg == 0x00u || reg == 0xFFu) ecSmbPage[addr] = v;
            ecSmbByte[ecSmbPagedKey(addr, reg)] = v;
            ecRam[(0u << 8u) | 0x01u] = 0x80u;
        } else if (op == 0x09u) { // RdSmbWord
            const std::uint16_t w = ecSmbWord[ecSmbPagedKey(addr, reg)];
            ecRam[(0u << 8u) | 0x04u] = static_cast<std::uint8_t>(w & 0xFFu);
            ecRam[(0u << 8u) | 0x05u] = static_cast<std::uint8_t>((w >> 8u) & 0xFFu);
            ecRam[(0u << 8u) | 0x01u] = 0x80u;
        } else if (op == 0x08u) { // WrSmbWord
            const std::uint16_t w = static_cast<std::uint16_t>(
                ecRam[(0u << 8u) | 0x04u] | (static_cast<unsigned>(ecRam[(0u << 8u) | 0x05u]) << 8u));
            ecSmbWord[ecSmbPagedKey(addr, reg)] = w;
            ecRam[(0u << 8u) | 0x01u] = 0x80u;
        } else if (op == 0x0Bu) { // RdSmbBlock
            const std::uint16_t bk = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | reg);
            const auto &vec = ecSmbBlock[bk];
            for (std::size_t i = 0; i < 32u && i < len; ++i) {
                ecRam[static_cast<std::uint16_t>(0x04u + i)] = (i < vec.size()) ? vec[i] : 0u;
            }
            ecRam[(0u << 8u) | 0x01u] = 0x80u;
        } else if (op == 0x0Au) { // WrSmbBlock
            const std::uint16_t bk = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | reg);
            std::vector<std::uint8_t> vec;
            for (std::size_t i = 0; i < 32u && i < len; ++i) {
                vec.push_back(ecRam[static_cast<std::uint16_t>(0x04u + i)]);
            }
            ecSmbBlock[bk] = vec;
            ecRam[(0u << 8u) | 0x01u] = 0x80u;
        } else if (op == 0x05u) { // Rd_ECSMB_Receive_Byte
            ecRam[(0u << 8u) | 0x04u] = 0x6Du;
            ecRam[(0u << 8u) | 0x01u] = 0x80u;
        } else if (op == 0x04u) { // Wr_ECSMB_Send_Byte
            ecSmbByte[ecSmbPagedKey(addr, reg)] = reg;
            ecRam[(0u << 8u) | 0x01u] = 0x80u;
        } else if (op == 0x0Cu) { // Process Call (byte-swap echo)
            const std::uint8_t lo = ecRam[(0u << 8u) | 0x04u];
            const std::uint8_t hi = ecRam[(0u << 8u) | 0x05u];
            ecRam[(0u << 8u) | 0x04u] = hi;
            ecRam[(0u << 8u) | 0x05u] = lo;
            ecRam[(0u << 8u) | 0x01u] = 0x80u;
        } else if (op == 0x0Du) { // Block Process Call (increment echo)
            for (std::size_t i = 0; i < 32u && i < len; ++i) {
                ecRam[static_cast<std::uint16_t>(0x04u + i)] =
                    static_cast<std::uint8_t>(ecRam[static_cast<std::uint16_t>(0x04u + i)] + 1u);
            }
            ecRam[(0u << 8u) | 0x24u] = len;
            ecRam[(0u << 8u) | 0x01u] = 0x80u;
        } else {
            ecRam[(0u << 8u) | 0x01u] = 0x80u;
        }
    }
};

class D05MockHardwareBackend final : public HardwareBackend {
public:
    explicit D05MockHardwareBackend(D05MockState &state) : s_(state) {}

    Reply execute(const Request &req) override {
        Reply r;
        if (req.space == Space::Pci) {
            r.error = 0;
            if (!req.write && req.bus == 0u && req.device == 0u && req.function == 0u && req.address == 0x00u) {
                r.value = s_.pciHostId;
            } else if (!req.write && req.bus == 0u && req.device == 0x14u && req.function == 0u && req.address == 0x00u) {
                r.value = s_.pciFchSmbId;
            } else if (!req.write && req.bus == 0u && req.device == 0x1Fu && req.function == 4u) {
                if (req.address == 0x00u) r.value = s_.pciPchSmbId;
                else if (req.address == 0x04u) r.value = s_.pciPchSmbCmd;
                else if (req.address == 0x08u) r.value = s_.pciPchSmbClassRev;
                else if (req.address == 0x10u) r.value = s_.pciPchSmbBar0Lo;
                else if (req.address == 0x14u) r.value = s_.pciPchSmbBar0Hi;
                else if (req.address == 0x20u) r.value = s_.pciPchSmbBar4;
                else r.value = 0u;
            } else {
                r.value = 0u;
            }
            return r;
        }
        if (req.space == Space::Memory) {
            r.error = 0;
            if (s_.enableAmdFchSmb && !req.write && req.address == R8AmdFchSmbConfig::DefaultPmioBase) {
                r.value = static_cast<std::uint64_t>(s_.amdFchIoBase);
            } else {
                r.value = 0u;
            }
            return r;
        }
        if (req.space != Space::Io) {
            r.error = 0;
            r.value = 0u;
            return r;
        }
        const std::uint16_t port = static_cast<std::uint16_t>(req.address);
        ++s_.totalIoOps;
        if (port >= 0xEFA0u && port <= 0xEFAFu) {
            ++s_.pchDefaultEfa0IoOps;
        }
        if (!req.write) {
            r.value = handleIoRead(port);
        } else {
            handleIoWrite(port, static_cast<std::uint8_t>(req.value & 0xFFu));
        }
        return r;
    }

    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override {
        CpuIdReply r;
        if (s_.amdCpu) {
            // AuthenticAMD
            r.words[0] = 0x10u;
            r.words[1] = 0x68747541u;
            r.words[2] = 0x444D4163u;
            r.words[3] = 0x69746E65u;
            return r;
        }
        // GenuineIntel
        r.words[0] = 1u;
        r.words[1] = 0x756E6547u;
        r.words[2] = 0x6C65746Eu;
        r.words[3] = 0x49656E69u;
        return r;
    }

    Backend backend(Space) const override { return Backend::Direct; }

private:
    std::uint8_t handleIoRead(std::uint16_t port) {
        // EC 0x66/0x62
        if (port == 0x66u) return s_.ecObfReady ? 0x01u : 0x00u;
        if (port == 0x62u) {
            s_.ecObfReady = false;
            return s_.ecObfData;
        }

        // SuperIO 0x2E/0x2F
        if (port == 0x2Fu) {
            if (s_.sioIdx == 0x28u) return 0x00u;
            const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(s_.sioLdn) << 8u) | s_.sioIdx);
            auto it = s_.sioCfg.find(k);
            return (it != s_.sioCfg.end()) ? it->second : 0u;
        }

        // HWM 0x295/0x296
        if (port == 0x296u) {
            const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(s_.hwmBank) << 8u) | s_.hwmIdx);
            if (s_.peciLiveSelfClear && s_.hwmBank == 7u && s_.hwmIdx == 0x01u) {
                auto it = s_.hwmReg.find(k);
                if (it != s_.hwmReg.end() && (it->second & 0x02u) != 0u) {
                    if (s_.peciBusyReadsLeft > 0u) {
                        --s_.peciBusyReadsLeft;
                    } else {
                        it->second = 0x84u;
                    }
                }
            }
            auto it = s_.hwmReg.find(k);
            return (it != s_.hwmReg.end()) ? it->second : 0u;
        }

        // AMD FCH SMBus @ amdFchIoBase..+0x0F (when enabled in AM5 tests)
        if (s_.enableAmdFchSmb &&
            port >= s_.amdFchIoBase && port <= static_cast<std::uint16_t>(s_.amdFchIoBase + 0x0Fu)) {
            ++s_.amdFchIoOps;
            const std::uint8_t off = static_cast<std::uint8_t>(port - s_.amdFchIoBase);
            if (off == 0x00u) return s_.fchHstSts;
            if (off == 0x03u) return s_.fchHstCmd;
            if (off == 0x04u) return s_.fchXmitSlva;
            if (off == 0x05u) return s_.fchD0;
            if (off == 0x06u) return s_.fchD1;
            return 0u;
        }

        // SIO_SMB @ 0x0B00..0x0B0F (exact Nuvoton offsets: +0x09 err, +0x0E busy/done, +0x04 ctrl, +0x0F bank)
        if (port >= 0x0B00u && port <= 0x0B0Fu) {
            const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0B00u);
            if (off == 0x00u) return s_.sioSmbDataLo;
            if (off == 0x01u) return s_.sioSmbDataHi;
            if (off == 0x04u) return s_.sioSmbCtrl;
            if (off == 0x09u) return s_.sioSmbErr;
            if (off == 0x0Eu) return s_.sioSmbBusy;
            if (off == 0x0Fu) return s_.sioSmbBank;
            const std::uint8_t cfgKey = static_cast<std::uint8_t>((s_.sioSmbBank << 4u) | off);
            auto it = s_.sioSmbCfg.find(cfgKey);
            return (it != s_.sioSmbCfg.end()) ? it->second : 0u;
        }

        // SB-RMI @ 0x0B20..0x0B2F (exact Nuvoton SIO SMBus port map)
        if (port >= 0x0B20u && port <= 0x0B2Fu) {
            const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0B20u);
            if (off == 0x04u) return s_.sbrmiCtrl;
            if (off == 0x09u) return s_.sbrmiErr;
            if (off == 0x0Du) return s_.sbrmiTsiCtrl;
            if (off == 0x0Eu) return s_.sbrmiBusy;
            if (off == 0x0Fu) return s_.sbrmiBank;
            if (off == 0x00u) {
                if (!s_.sbrmiPcRd.empty() && s_.sbrmiPcRdPos < s_.sbrmiPcRd.size()) {
                    return s_.sbrmiPcRd[s_.sbrmiPcRdPos++];
                }
                const std::uint8_t baseAddr = static_cast<std::uint8_t>(s_.sbrmiAddr & 0xFEu);
                const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(baseAddr) << 8u) | s_.sbrmiReg);
                auto it = s_.sbrmiRegs.find(k);
                return (it != s_.sbrmiRegs.end()) ? it->second : 0u;
            }
            return 0u;
        }

        // PCH SMBus @ pchIoBase..+0x0F
        if (port >= s_.pchIoBase && port <= static_cast<std::uint16_t>(s_.pchIoBase + 0x0Fu)) {
            ++s_.pchIntelIoOps;
            const std::uint8_t off = static_cast<std::uint8_t>(port - s_.pchIoBase);
            if (off == 0x00u) return s_.pchHstSts;
            if (off == 0x02u) { s_.pchBlockPos = 0u; return 0u; } // E32B FIFO ptr reset
            if (off == 0x05u) return s_.pchD0;
            if (off == 0x06u) return s_.pchD1;
            if (off == 0x07u) {
                if (s_.pchBlockPos < s_.pchBlockBuf.size()) {
                    return s_.pchBlockBuf[s_.pchBlockPos++];
                }
                return 0u;
            }
            if (off == 0x0Du) return s_.pchAuxCtl;
            return 0u;
        }
        return 0u;
    }

    void handleIoWrite(std::uint16_t port, std::uint8_t val) {
        // EC 0x66/0x62
        if (port == 0x66u) {
            s_.ecPendingCmd = val;
            s_.ecWriteStage = 1;
            return;
        }
        if (port == 0x62u) {
            if (s_.ecPendingCmd == 0x80u && s_.ecWriteStage == 1) {
                s_.ecObfData = s_.readEcRam(s_.ecBank, val);
                s_.ecObfReady = true;
                s_.ecWriteStage = 0;
            } else if (s_.ecPendingCmd == 0x81u && s_.ecWriteStage == 1) {
                s_.ecPendingOffset = val;
                s_.ecWriteStage = 2;
            } else if (s_.ecPendingCmd == 0x81u && s_.ecWriteStage == 2) {
                if (s_.ecPendingOffset == 0xFFu) s_.ecBank = val;
                else s_.writeEcRam(s_.ecBank, s_.ecPendingOffset, val);
                s_.ecWriteStage = 0;
            }
            return;
        }

        // SuperIO 0x2E/0x2F
        if (port == 0x2Eu) { s_.sioIdx = val; return; }
        if (port == 0x2Fu) {
            if (s_.sioIdx == 0x07u) s_.sioLdn = val;
            else if (s_.sioIdx != 0x28u) {
                s_.sioCfg[static_cast<std::uint16_t>((static_cast<unsigned>(s_.sioLdn) << 8u) | s_.sioIdx)] = val;
            }
            return;
        }

        // HWM 0x295/0x296
        if (port == 0x295u) { s_.hwmIdx = val; return; }
        if (port == 0x296u) {
            if (s_.hwmIdx == 0x4Eu) {
                s_.hwmBank = val;
            } else {
                s_.hwmReg[static_cast<std::uint16_t>((static_cast<unsigned>(s_.hwmBank) << 8u) | s_.hwmIdx)] = val;
                if (s_.hwmBank == 7u && s_.hwmIdx == 0x01u && val == 0x86u) {
                    ++s_.peciTriggerCount;
                    if (s_.peciLiveSelfClear) {
                        s_.peciBusyReadsLeft = 1u;
                    }
                }
            }
            return;
        }

        // AMD SIO quirk I/O port 0x022D (0x0220 + 0x0D)
        if (port == 0x022Du) {
            ++s_.sioPort022dWrites;
            s_.sioPort022dLastVal = val;
            return;
        }

        // AMD FCH SMBus @ amdFchIoBase..+0x0F (when enabled in AM5 tests)
        if (s_.enableAmdFchSmb &&
            port >= s_.amdFchIoBase && port <= static_cast<std::uint16_t>(s_.amdFchIoBase + 0x0Fu)) {
            ++s_.amdFchIoOps;
            const std::uint8_t off = static_cast<std::uint8_t>(port - s_.amdFchIoBase);
            if (off == 0x00u) s_.fchHstSts = static_cast<std::uint8_t>(s_.fchHstSts & ~val);
            else if (off == 0x03u) s_.fchHstCmd = val;
            else if (off == 0x04u) s_.fchXmitSlva = val;
            else if (off == 0x05u) s_.fchD0 = val;
            else if (off == 0x06u) s_.fchD1 = val;
            else if (off == 0x02u && (val & 0x40u) != 0u) {
                const std::uint8_t addr = static_cast<std::uint8_t>(s_.fchXmitSlva & 0xFEu);
                const bool isRead = (s_.fchXmitSlva & 0x01u) != 0u;
                const bool hit = std::find(s_.fchPresentAddrs.begin(), s_.fchPresentAddrs.end(),
                                           addr) != s_.fchPresentAddrs.end();
                if (!hit) {
                    s_.fchHstSts = 0x04u; // DEV_ERR (NACK)
                    return;
                }
                const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | s_.fchHstCmd);
                const std::uint8_t proto = static_cast<std::uint8_t>(val & 0x1Cu);
                if (proto == 0x04u) { // Send / Receive Byte (kFchSmbProtoByte = 1)
                    if (isRead) s_.fchD0 = 0x7Cu;
                    else s_.fchSendByteLog.push_back(s_.fchHstCmd);
                    s_.fchHstSts = 0x02u;
                } else if (proto == 0x08u) { // Byte data
                    if (isRead) s_.fchD0 = s_.fchByte[k];
                    else s_.fchByte[k] = s_.fchD0;
                    s_.fchHstSts = 0x02u;
                } else if (proto == 0x0Cu) { // Word data
                    if (isRead) {
                        const std::uint16_t w = s_.fchWord[k];
                        s_.fchD0 = static_cast<std::uint8_t>(w & 0xFFu);
                        s_.fchD1 = static_cast<std::uint8_t>((w >> 8u) & 0xFFu);
                    } else {
                        s_.fchWord[k] = static_cast<std::uint16_t>(
                            s_.fchD0 | (static_cast<unsigned>(s_.fchD1) << 8u));
                    }
                    s_.fchHstSts = 0x02u;
                } else {
                    s_.fchHstSts = 0x02u;
                }
            }
            return;
        }

        // SIO_SMB @ 0x0B00..0x0B0F (exact Nuvoton offsets: +0x05 addr, +0x03 reg, +0x02 proto, +0x09 clear, +0x04 |= 0x80)
        if (port >= 0x0B00u && port <= 0x0B0Fu) {
            const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0B00u);
            if (off == 0x0Fu) { s_.sioSmbBank = static_cast<std::uint8_t>(val & 0x03u); return; }
            const std::uint8_t cfgKey = static_cast<std::uint8_t>((s_.sioSmbBank << 4u) | off);
            s_.sioSmbCfg[cfgKey] = val;
            if (off == 0x00u) s_.sioSmbDataLo = val;
            else if (off == 0x01u) s_.sioSmbDataHi = val;
            else if (off == 0x02u) s_.sioSmbProto = val;
            else if (off == 0x03u) s_.sioSmbReg = val;
            else if (off == 0x05u) s_.sioSmbAddr = val;
            else if (off == 0x09u && val == 0x3Eu) s_.sioSmbErr = 0x00u;
            else if (off == 0x04u) {
                s_.sioSmbCtrl = static_cast<std::uint8_t>(val & 0x7Fu);
                if ((val & 0x80u) != 0u) {
                    const bool hit = std::find(s_.sioSmbPresentAddrs.begin(), s_.sioSmbPresentAddrs.end(),
                                               s_.sioSmbAddr) != s_.sioSmbPresentAddrs.end();
                    if (!hit) {
                        s_.sioSmbErr = 0x04u;
                        s_.sioSmbBusy = 0x02u;
                        return;
                    }
                    s_.sioSmbErr = 0x00u;
                    s_.sioSmbBusy = 0x02u;
                    const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(s_.sioSmbAddr) << 8u) | s_.sioSmbReg);
                    if (s_.sioSmbProto == 0x00u) s_.sioSmbDataLo = s_.sioSmbByte[k];
                    else if (s_.sioSmbProto == 0x08u) s_.sioSmbByte[k] = s_.sioSmbDataLo;
                    else if (s_.sioSmbProto == 0x01u) {
                        const std::uint16_t w = s_.sioSmbWord[k];
                        s_.sioSmbDataLo = static_cast<std::uint8_t>(w & 0xFFu);
                        s_.sioSmbDataHi = static_cast<std::uint8_t>((w >> 8u) & 0xFFu);
                    } else if (s_.sioSmbProto == 0x09u) {
                        s_.sioSmbWord[k] = static_cast<std::uint16_t>(
                            s_.sioSmbDataLo | (static_cast<unsigned>(s_.sioSmbDataHi) << 8u));
                    }
                }
            }
            return;
        }

        // SB-RMI @ 0x0B20..0x0B2F (exact Nuvoton SIO SMBus port map + BUG-04 reg 0x40=0x01 trigger)
        if (port >= 0x0B20u && port <= 0x0B2Fu) {
            const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0B20u);
            if (off == 0x0Fu) {
                s_.sbrmiBank = static_cast<std::uint8_t>(val & 0x03u);
            } else if (off == 0x00u) {
                s_.sbrmiVal = val;
                s_.sbrmiPcWr.push_back(val);
            } else if (off == 0x02u) {
                s_.sbrmiProto = val;
            } else if (off == 0x03u) {
                s_.sbrmiReg = val;
            } else if (off == 0x05u) {
                s_.sbrmiAddr = val;
                s_.sbrmiPcWr.clear();
            } else if (off == 0x09u && val == 0x3Eu) {
                s_.sbrmiErr = 0x00u;
            } else if (off == 0x0Du) {
                s_.sbrmiTsiCtrl = val;
            } else if (off == 0x04u) {
                s_.sbrmiCtrl = static_cast<std::uint8_t>(val & 0x7Fu);
                if ((val & 0x80u) != 0u) {
                    const std::uint8_t baseAddr = static_cast<std::uint8_t>(s_.sbrmiAddr & 0xFEu);
                    const bool hit = std::find(s_.sbrmiPresentAddrs.begin(), s_.sbrmiPresentAddrs.end(),
                                               baseAddr) != s_.sbrmiPresentAddrs.end();
                    if (!hit) {
                        s_.sbrmiErr = 0x04u;
                        s_.sbrmiBusy = 0x02u;
                        return;
                    }
                    s_.sbrmiErr = 0x00u;
                    s_.sbrmiBusy = 0x02u;
                    if (s_.sbrmiProto == 0x08u) { // WriteRegByte
                        const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(baseAddr) << 8u) | s_.sbrmiReg);
                        s_.sbrmiRegs[k] = s_.sbrmiVal;
                        if (s_.sbrmiReg == 0x40u && s_.sbrmiVal == 0x01u) {
                            // BUG-04: mandatory reg 0x40 = 0x01 trigger completes mailbox -> reg 0x02 bit 1 = 1!
                            s_.sbrmiMailboxTriggered = true;
                            s_.sbrmiRegs[static_cast<std::uint16_t>((static_cast<unsigned>(baseAddr) << 8u) | 0x02u)] = 0x02u;
                            s_.sbrmiRegs[static_cast<std::uint16_t>((static_cast<unsigned>(baseAddr) << 8u) | 0x37u)] = 0x00u;
                        }
                        s_.sbrmiPcRdPos = s_.sbrmiPcRd.size();
                    } else if (s_.sbrmiProto == 0x00u) { // ReadRegByte
                        s_.sbrmiPcRdPos = s_.sbrmiPcRd.size();
                    } else if (s_.sbrmiProto == 0x03u) { // Process Call
                        s_.sbrmiPcRdPos = 0u;
                    }
                }
            }
            return;
        }

        // PCH SMBus @ pchIoBase..+0x0F
        if (port >= s_.pchIoBase && port <= static_cast<std::uint16_t>(s_.pchIoBase + 0x0Fu)) {
            ++s_.pchIntelIoOps;
            const std::uint8_t off = static_cast<std::uint8_t>(port - s_.pchIoBase);
            if (off == 0x00u) s_.pchHstSts = 0u;
            else if (off == 0x03u) s_.pchHstCmd = val;
            else if (off == 0x04u) s_.pchXmitSlva = val;
            else if (off == 0x05u) s_.pchD0 = val;
            else if (off == 0x06u) s_.pchD1 = val;
            else if (off == 0x07u) {
                if (s_.pchBlockPos == 0u) s_.pchBlockBuf.clear();
                s_.pchBlockBuf.push_back(val);
                ++s_.pchBlockPos;
            }
            else if (off == 0x0Du) s_.pchAuxCtl = val;
            else if (off == 0x02u) {
                const std::uint8_t addr = static_cast<std::uint8_t>(s_.pchXmitSlva & 0xFEu);
                const bool isRead = (s_.pchXmitSlva & 0x01u) != 0u;
                const bool hit = std::find(s_.pchPresentAddrs.begin(), s_.pchPresentAddrs.end(),
                                           addr) != s_.pchPresentAddrs.end();
                if (!hit) {
                    s_.pchHstSts = 0x04u; // DEV_ERR (NACK)
                    return;
                }
                const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | s_.pchHstCmd);
                if (val == 0x5Cu && isRead) { // I2C_READ
                    s_.pchBlockPos = 0u;
                    s_.pchHstSts = 0x82u; // BYTE_DONE | INTR
                } else if (val == 0x5Cu && !isRead) { // Block Process Call
                    for (std::size_t i = 0; i < s_.pchBlockBuf.size(); ++i) {
                        s_.pchBlockBuf[i] = static_cast<std::uint8_t>(s_.pchBlockBuf[i] ^ 0xFFu);
                    }
                    s_.pchD0 = static_cast<std::uint8_t>(s_.pchBlockBuf.size());
                    s_.pchBlockPos = 0u;
                    s_.pchHstSts = 0x02u;
                } else if ((val & 0x1Cu) == 0x04u) { // Send / Receive Byte
                    if (isRead) s_.pchD0 = 0x9Eu;
                    else s_.pchByte[k] = s_.pchHstCmd;
                    s_.pchHstSts = 0x02u;
                } else if ((val & 0x1Cu) == 0x10u) { // Process Call
                    const std::uint8_t lo = s_.pchD0;
                    const std::uint8_t hi = s_.pchD1;
                    s_.pchD0 = hi;
                    s_.pchD1 = lo;
                    s_.pchHstSts = 0x02u;
                } else if ((val & 0x1Cu) == 0x08u) { // Byte data
                    if (isRead) s_.pchD0 = s_.pchByte[k];
                    else s_.pchByte[k] = s_.pchD0;
                    s_.pchHstSts = 0x02u; // INTR
                } else if ((val & 0x1Cu) == 0x0Cu) { // Word data
                    if (isRead) {
                        const std::uint16_t w = s_.pchWord[k];
                        s_.pchD0 = static_cast<std::uint8_t>(w & 0xFFu);
                        s_.pchD1 = static_cast<std::uint8_t>((w >> 8u) & 0xFFu);
                    } else {
                        s_.pchWord[k] = static_cast<std::uint16_t>(
                            s_.pchD0 | (static_cast<unsigned>(s_.pchD1) << 8u));
                    }
                    s_.pchHstSts = 0x02u;
                } else {
                    s_.pchHstSts = 0x02u;
                }
            }
        }
    }

    D05MockState &s_;
};

std::string invoke(D05MockState &state,
                   unsigned &factoryCalls,
                   const std::vector<std::string> &args,
                   int expectedExit) {
    std::ostringstream out;
    BackendFactory factory = [&]() -> std::unique_ptr<HardwareBackend> {
        ++factoryCalls;
        return std::unique_ptr<HardwareBackend>(new D05MockHardwareBackend(state));
    };
    const int rc = runR9D05Command(args, out, factory);
    if (rc != expectedExit) {
        std::cerr << "FAIL: command `" << (args.empty() ? "" : args[0]) << " "
                  << (args.size() > 1u ? args[1] : "") << "` expected exit " << expectedExit
                  << " got " << rc << "\nOutput: " << out.str() << "\n";
    }
    assert(rc == expectedExit);
    ++gChecksPassed;
    return out.str();
}

std::vector<std::uint8_t> makeSampleEcRom(const std::string &ver4, std::uint8_t brd) {
    std::vector<std::uint8_t> rom(R84FlashEcEngine::kImageSizeBytes, 0xFFu);
    const auto &sigA = R84SlipstreamEcEngine::signatureA();
    std::memcpy(rom.data(), sigA.data(), sigA.size());
    const std::string tag = "MBEC-" + ver4;
    std::memcpy(rom.data() + R84FlashEcEngine::kFastMarkerOffsetA, tag.data(), tag.size());
    // Place Slipstream MB version at 0x2010 (inside [0x200F..0x2018]) so 0x200F brdTypeA doesn't overwrite 'M'.
    std::memcpy(rom.data() + R84SlipstreamEcEngine::kVersionScanBegin + 1u, tag.data(), tag.size());
    rom[R84SlipstreamEcEngine::kVersionScanBegin + 1u + tag.size()] = 0u;
    rom[R84FlashEcEngine::kBrdTypeOffsetA] = brd;
    rom[R84FlashEcEngine::kBrdTypeOffsetB] = brd;
    return rom;
}

// ============================================================================
// Test Suites
// ============================================================================

void testCatalogAndDispatchBasics() {
    assert(isR9D05Command("r9-board-eng"));
    assert(isR9D05Command("r9-flashec"));
    assert(!isR9D05Command("r9-rw-debug"));
    assert(!isR9D05Command(""));

    const char *help = r9D05HelpAppendix();
    assert(help != nullptr);
    assert(hasSubstr(help, "r9-board-eng"));
    assert(hasSubstr(help, "r9-flashec"));

    const auto d05Entries = listR9ParityByDomain("D05");
    assert(d05Entries.size() == 2u);
    for (std::size_t i = 0; i < d05Entries.size(); ++i) {
        assert(isR9D05Command(d05Entries[i]->cliCommand));
    }

    D05MockState st;
    unsigned opens = 0u;
    (void)invoke(st, opens, {}, 2);
    (void)invoke(st, opens, {"unknown-cmd"}, 2);
    (void)invoke(st, opens, {"r9-board-eng"}, 2);
    (void)invoke(st, opens, {"r9-board-eng", "no-such-sub"}, 2);
    (void)invoke(st, opens, {"r9-flashec"}, 2);
    (void)invoke(st, opens, {"r9-flashec", "no-such-sub"}, 2);
    assert(opens == 0u);
}

void testEcSmbSubcommand() {
    D05MockState st;
    unsigned opens = 0u;

    // 1. Offline capture
    TempFileGuard cap("d05_ecsmb_cap.json");
    writeTextFile(cap.path,
        "{\"schema\":1,\"board\":\"global\",\"action\":\"s02b-ecsmbus\","
        "\"pci_vendor\":32902,\"inputs\":{\"port\":1,\"protocol\":0,\"byte_count\":8}}");
    std::string out = invoke(st, opens, {"r9-board-eng", "ecsmb", "--capture", cap.path, "--json"}, 0);
    assert(hasSubstr(out, "\"offline\":true") && hasSubstr(out, "\"s02b-ecsmbus\""));
    assert(opens == 0u);

    // 2. Write without --apply rejected before factory()
    out = invoke(st, opens, {"r9-board-eng", "ecsmb", "--op", "write", "--addr", "0x80", "--cmd", "0x10", "--value", "0x77"}, 2);
    assert(hasSubstr(out, "--apply") && opens == 0u);

    // 3. Live read byte & word & scan
    out = invoke(st, opens, {"r9-board-eng", "ecsmb", "--op", "read", "--protocol", "byte", "--addr", "0x80", "--cmd", "0x10", "--hex"}, 0);
    assert(hasSubstr(out, "\"value\":90") && hasSubstr(out, "\"formatted_value\":\"0x5a\""));
    assert(opens == 1u);

    out = invoke(st, opens, {"r9-board-eng", "ecsmb", "--op", "read", "--protocol", "word", "--addr", "0x80", "--cmd", "0x20"}, 0);
    assert(hasSubstr(out, "\"value\":4660")); // 0x1234

    out = invoke(st, opens, {"r9-board-eng", "ecsmb", "--op", "scan", "--port", "2"}, 0);
    assert(hasSubstr(out, "\"0x40\"") && hasSubstr(out, "\"0x44\"") && hasSubstr(out, "\"0x80\""));

    // 4. Live write with --apply + verify readback
    out = invoke(st, opens, {"r9-board-eng", "ecsmb", "--op", "write", "--protocol", "byte", "--addr", "0x80", "--cmd", "0x10", "--value", "0x99", "--apply"}, 0);
    assert(hasSubstr(out, "\"ok\":true"));
    out = invoke(st, opens, {"r9-board-eng", "ecsmb", "--op", "read", "--protocol", "byte", "--addr", "0x80", "--cmd", "0x10"}, 0);
    assert(hasSubstr(out, "\"value\":153")); // 0x99

    // 5. D05-05: Full 7-protocol EC-SMBus support via LiveEcSmbusAdapter (send-rec, process-call, block-process, quick).
    out = invoke(st, opens, {"r9-board-eng", "ecsmb", "--op", "read", "--protocol", "send-rec", "--addr", "0x80", "--cmd", "0x01", "--hex"}, 0);
    assert(hasSubstr(out, "\"value\":109") && hasSubstr(out, "\"formatted_value\":\"0x6d\""));
    out = invoke(st, opens, {"r9-board-eng", "ecsmb", "--op", "write", "--protocol", "send-rec", "--addr", "0x80", "--cmd", "0x22", "--apply"}, 0);
    assert(hasSubstr(out, "\"ok\":true"));
    out = invoke(st, opens, {"r9-board-eng", "ecsmb", "--op", "read", "--protocol", "process-call", "--addr", "0x80", "--cmd", "0x10", "--value", "0x1234", "--hex"}, 0);
    assert(hasSubstr(out, "\"formatted_value\":\"0x3412\""));
    out = invoke(st, opens, {"r9-board-eng", "ecsmb", "--op", "read", "--protocol", "block-process", "--addr", "0x80", "--cmd", "0x10", "--count", "2", "--data", "0x10,0x20"}, 0);
    assert(hasSubstr(out, "\"0x11\"") && hasSubstr(out, "\"0x21\""));
}

void testPchSmbSubcommand() {
    D05MockState st;
    unsigned opens = 0u;

    TempFileGuard cap("d05_pchsmb_cap.json");
    writeTextFile(cap.path,
        "{\"schema\":1,\"board\":\"global\",\"action\":\"s02b-pch-smbus\","
        "\"pci_vendor\":32902,\"inputs\":{\"protocol\":5,\"byte_count\":8}}");
    std::string out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--capture", cap.path}, 0);
    assert(hasSubstr(out, "\"s02b-pch-smbus\"") && opens == 0u);

    // Missing --apply
    (void)invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "write", "--addr", "0x50", "--cmd", "0x01", "--value", "0xCD"}, 2);
    assert(opens == 0u);

    // Live read byte, word, bounded i2c-read, scan
    out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "byte", "--addr", "0x50", "--cmd", "0x01", "--hex"}, 0);
    assert(hasSubstr(out, "\"value\":171") && hasSubstr(out, "\"formatted_value\":\"0xab\""));

    out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "word", "--addr", "0x50", "--cmd", "0x02"}, 0);
    assert(hasSubstr(out, "\"value\":48879")); // 0xBEEF

    out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "i2c-read", "--addr", "0x50", "--cmd", "0x00", "--count", "4"}, 0);
    assert(hasSubstr(out, "\"0xde\"") && hasSubstr(out, "\"0xef\""));

    out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "scan"}, 0);
    assert(hasSubstr(out, "\"0x50\"") && hasSubstr(out, "\"0x76\""));

    // Live write byte + verify readback
    (void)invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "write", "--protocol", "byte", "--addr", "0x50", "--cmd", "0x01", "--value", "0x42", "--apply"}, 0);
    out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "byte", "--addr", "0x50", "--cmd", "0x01"}, 0);
    assert(hasSubstr(out, "\"value\":66"));

    // H06 fix: write on i2c-read cleanly rejected
    out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "write", "--protocol", "i2c-read", "--addr", "0x50", "--cmd", "0x00", "--apply"}, 3);
    assert(hasSubstr(out, "REJECT_I2C_READ_WRITE"));

    // D05-05: Full PCH SMBus protocol coverage via LivePchSmbusAdapter (quick, send-rec, process-call, block-process).
    out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "quick", "--addr", "0x50"}, 0);
    assert(hasSubstr(out, "\"RD_QUICK\""));
    out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "send-rec", "--addr", "0x50", "--hex"}, 0);
    assert(hasSubstr(out, "\"formatted_value\":\"0x9e\""));
    out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "write", "--protocol", "send-rec", "--addr", "0x50", "--cmd", "0x33", "--apply"}, 0);
    assert(hasSubstr(out, "\"WR_SEND_BYTE\""));
    out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "process-call", "--addr", "0x50", "--cmd", "0x05", "--value", "0xABCD", "--hex"}, 0);
    assert(hasSubstr(out, "\"formatted_value\":\"0xcdab\""));
    out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "block-process", "--addr", "0x50", "--cmd", "0x06", "--count", "2", "--data", "0x0F,0xF0"}, 0);
    assert(hasSubstr(out, "\"0xf0\"") && hasSubstr(out, "\"0x0f\""));
}

void testNctSioSubcommand() {
    D05MockState st;
    unsigned opens = 0u;

    TempFileGuard cap("d05_nctsio_cap.json");
    writeTextFile(cap.path,
        "{\"schema\":1,\"board\":\"global\",\"action\":\"s02b-nct-sio\","
        "\"pci_vendor\":32902,\"inputs\":{\"vendor_id_hi\":163,\"vcore_raw\":150}}");
    std::string out = invoke(st, opens, {"r9-board-eng", "nct-sio", "--capture", cap.path}, 0);
    assert(hasSubstr(out, "\"1200\"") && opens == 0u);

    // Offline smb-table
    out = invoke(st, opens, {"r9-board-eng", "nct-sio", "--op", "smb-table"}, 0);
    assert(hasSubstr(out, "\"count\":18") && hasSubstr(out, "SMB_DATA_LO") && opens == 0u);

    // Write without --apply
    (void)invoke(st, opens, {"r9-board-eng", "nct-sio", "--op", "hwm-write", "--bank", "4", "--reg", "0x80", "--value", "0x90"}, 2);
    assert(opens == 0u);

    // Live gate + poll (with EC CPU temp + NVL 22 voltages)
    out = invoke(st, opens, {"r9-board-eng", "nct-sio", "--op", "gate"}, 0);
    assert(hasSubstr(out, "\"supported\":true") && hasSubstr(out, "\"0x0b00\""));

    out = invoke(st, opens, {"r9-board-eng", "nct-sio", "--op", "poll", "--nvl", "--ec-present", "--asus"}, 0);
    assert(hasSubstr(out, "\"VCORE\"") && hasSubstr(out, "\"VIN14\"") && hasSubstr(out, "\"ec_cpu_temp_c\":42"));

    // Live smb-read / smb-write word (H07 16-bit hi byte preserved!) + block write rejected (-ENOTSUP)
    (void)invoke(st, opens, {"r9-board-eng", "nct-sio", "--op", "smb-write", "--proto", "word", "--addr", "0x52", "--reg", "0x04", "--value", "0x5678", "--apply"}, 0);
    out = invoke(st, opens, {"r9-board-eng", "nct-sio", "--op", "smb-read", "--proto", "word", "--addr", "0x52", "--reg", "0x04"}, 0);
    assert(hasSubstr(out, "\"0x5678\""));

    out = invoke(st, opens, {"r9-board-eng", "nct-sio", "--op", "smb-write", "--proto", "block", "--addr", "0x52", "--reg", "0x04", "--value", "0x1234", "--apply"}, 3);
    assert(hasSubstr(out, "BLOCK Write Not Supported"));
}

void testPchSmbAm5FchRouting() {
    // 1. Validation gates (ZERO factory calls!)
    {
        D05MockState st;
        unsigned opens = 0u;
        (void)invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "scan", "--bus", "bogus"}, 2);
        (void)invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "scan", "--bus", "i2c-dev", "--io-base", "0xefa0"}, 2);
        assert(opens == 0u);
    }

    // 2. AMD AM5 (1022:14d8) + FCH SMBus (1022:790b @ 0x0B00):
    //    default --bus auto MUST route to amd-fch-smb with ZERO touches to Intel 0xEFA0!
    {
        D05MockState st;
        st.pciHostId = 0x14D81022u;
        st.pciFchSmbId = 0x790B1022u;
        st.enableAmdFchSmb = true;
        st.amdFchIoBase = 0x0B00u;
        st.fchPresentAddrs = {0x92u, 0x96u, 0xA2u, 0xA6u};
        st.fchByte[(0xA2u << 8u) | 0x02u] = 0x12u; // DDR5 SPD type
        st.fchWord[(0x92u << 8u) | 0x04u] = 0x5A3Cu;

        unsigned opens = 0u;
        std::string out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "scan", "--json"}, 0);
        assert(hasSubstr(out, "\"bus\":\"amd-fch-smb\""));
        assert(hasSubstr(out, "\"io_base\":\"0x0b00\""));
        assert(hasSubstr(out, "\"0x92\"") && hasSubstr(out, "\"0xa2\"") && hasSubstr(out, "\"0xa6\""));
        assert(st.pchIntelIoOps == 0u); // STRICT: zero 0xefa0 touches on AMD!
        assert(st.amdFchIoOps > 0u);

        // Live byte read, word read, byte write + readback over AMD FCH 0x0B00
        out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "byte", "--addr", "0xa2", "--cmd", "0x02", "--hex"}, 0);
        assert(hasSubstr(out, "\"bus\":\"amd-fch-smb\"") && hasSubstr(out, "\"formatted_value\":\"0x12\""));
        assert(st.pchIntelIoOps == 0u);

        out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "word", "--addr", "0x92", "--cmd", "0x04"}, 0);
        assert(hasSubstr(out, "\"bus\":\"amd-fch-smb\"") && hasSubstr(out, "\"value\":23100")); // 0x5A3C
        assert(st.pchIntelIoOps == 0u);

        out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "write", "--protocol", "byte", "--addr", "0x92", "--cmd", "0x10", "--value", "0x7E", "--apply"}, 0);
        assert(hasSubstr(out, "\"bus\":\"amd-fch-smb\"") && hasSubstr(out, "\"ok\":true"));
        assert(st.pchIntelIoOps == 0u);

        out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "byte", "--addr", "0x92", "--cmd", "0x10", "--hex"}, 0);
        assert(hasSubstr(out, "\"formatted_value\":\"0x7e\""));
        assert(st.pchIntelIoOps == 0u);

        // Send/Receive Byte & Quick Read over AMD FCH
        out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "send-rec", "--addr", "0x92", "--hex"}, 0);
        assert(hasSubstr(out, "\"formatted_value\":\"0x7c\""));
        out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "write", "--protocol", "send-rec", "--addr", "0x92", "--cmd", "0x55", "--apply"}, 0);
        assert(!st.fchSendByteLog.empty() && st.fchSendByteLog.back() == 0x55u);
        out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "quick", "--addr", "0xa2"}, 0);
        assert(hasSubstr(out, "\"ok\":true"));
        assert(st.pchIntelIoOps == 0u);

        // Intel-only i2c-read cleanly returns -EOPNOTSUPP on AMD FCH (zero 0xefa0 touches!)
        out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "i2c-read", "--addr", "0xa2", "--cmd", "0x00", "--count", "4"}, 3);
        assert(hasSubstr(out, errnoJsonField(-EOPNOTSUPP)) && st.pchIntelIoOps == 0u);

        // Explicit --bus amd and --bus amd-fch-smb
        out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "scan", "--bus", "amd"}, 0);
        assert(hasSubstr(out, "\"bus\":\"amd-fch-smb\"") && st.pchIntelIoOps == 0u);
        out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "scan", "--bus", "amd-fch-smb"}, 0);
        assert(hasSubstr(out, "\"bus\":\"amd-fch-smb\"") && st.pchIntelIoOps == 0u);

        // Explicit --io-base WITHOUT --bus preserves exact Intel mbSmb backward compatibility!
        out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "scan", "--io-base", "0xefa0"}, 0);
        assert(hasSubstr(out, "\"bus\":\"pch\"") && hasSubstr(out, "\"io_base\":\"0xefa0\"") && hasSubstr(out, "\"0x76\""));
        assert(st.pchIntelIoOps > 0u);
    }

    // 3. AMD host with missing FCH PCI 0:20.0 -> -ENODEV, ZERO Intel 0xEFA0 touches!
    {
        D05MockState st;
        st.pciHostId = 0x14D81022u;
        st.pciFchSmbId = 0xFFFFFFFFu;
        unsigned opens = 0u;
        std::string out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "scan"}, 3);
        assert(hasSubstr(out, "\"bus\":\"amd-fch-smb\"") && hasSubstr(out, errnoJsonField(-ENODEV)));
        assert(st.pchIntelIoOps == 0u);
    }

    // 4. Intel host (8086:a700): auto stays on Intel PCH, explicit --bus amd-fch-smb fails -ENODEV
    {
        D05MockState st;
        st.pciHostId = 0xA7008086u;
        st.pciFchSmbId = 0xFFFFFFFFu;
        unsigned opens = 0u;
        std::string out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "scan", "--bus", "amd-fch-smb"}, 3);
        assert(hasSubstr(out, errnoJsonField(-ENODEV)) && st.pchIntelIoOps == 0u);

        out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "scan"}, 0);
        assert(hasSubstr(out, "\"bus\":\"pch\"") && hasSubstr(out, "\"io_base\":\"0xefa0\"") && hasSubstr(out, "\"0x50\""));
        assert(st.pchIntelIoOps > 0u && st.amdFchIoOps == 0u);
    }
}

void testNctSioAutoAmdQuirk() {
    // 1. Conflicting --amd-quirk + --no-amd-quirk -> exit 2, ZERO factory calls
    {
        D05MockState st;
        unsigned opens = 0u;
        std::string out = invoke(st, opens, {"r9-board-eng", "nct-sio", "--op", "gate", "--amd-quirk", "--no-amd-quirk"}, 2);
        assert(hasSubstr(out, "Conflicting options") && opens == 0u);
    }

    // 2. AMD Granite Ridge 1022:14d8 -> auto enables amdQuirk (LDN 0x0B CR 0x30 = 0x03 & port 0x022D = 0x03)
    {
        D05MockState st;
        st.pciHostId = 0x14D81022u;
        unsigned opens = 0u;
        std::string out = invoke(st, opens, {"r9-board-eng", "nct-sio", "--op", "gate"}, 0);
        assert(hasSubstr(out, "\"amd_quirk\":true"));
        assert(hasSubstr(out, "\"amd_quirk_auto_detected\":true"));
        assert(st.sioCfg[(0x0Bu << 8u) | 0x30u] == 0x03u);
        assert(st.sioPort022dWrites == 1u && st.sioPort022dLastVal == 0x03u);
    }

    // 3. AMD Rembrandt 1022:14b5 -> auto enables amdQuirk on poll too
    {
        D05MockState st;
        st.pciHostId = 0x14B51022u;
        unsigned opens = 0u;
        std::string out = invoke(st, opens, {"r9-board-eng", "nct-sio", "--op", "poll"}, 0);
        assert(hasSubstr(out, "\"amd_quirk\":true"));
        assert(hasSubstr(out, "\"amd_quirk_auto_detected\":true"));
        assert(st.sioCfg[(0x0Bu << 8u) | 0x30u] == 0x03u);
        assert(st.sioPort022dWrites == 1u);
    }

    // 4. AMD 1022:14d8 WITH explicit --no-amd-quirk -> suppresses quirk cleanly
    {
        D05MockState st;
        st.pciHostId = 0x14D81022u;
        unsigned opens = 0u;
        std::string out = invoke(st, opens, {"r9-board-eng", "nct-sio", "--op", "gate", "--no-amd-quirk"}, 0);
        assert(hasSubstr(out, "\"amd_quirk\":false"));
        assert(hasSubstr(out, "\"amd_quirk_auto_detected\":true"));
        assert(st.sioCfg.count((0x0Bu << 8u) | 0x30u) == 0u);
        assert(st.sioPort022dWrites == 0u);
    }

    // 5. Intel 8086:a700 -> auto disables quirk; explicit --amd-quirk still works
    {
        D05MockState st;
        st.pciHostId = 0xA7008086u;
        unsigned opens = 0u;
        std::string out = invoke(st, opens, {"r9-board-eng", "nct-sio", "--op", "gate"}, 0);
        assert(hasSubstr(out, "\"amd_quirk\":false"));
        assert(hasSubstr(out, "\"amd_quirk_auto_detected\":false"));
        assert(st.sioPort022dWrites == 0u);

        out = invoke(st, opens, {"r9-board-eng", "nct-sio", "--op", "gate", "--amd-quirk"}, 0);
        assert(hasSubstr(out, "\"amd_quirk\":true"));
        assert(hasSubstr(out, "\"amd_quirk_auto_detected\":false"));
        assert(st.sioCfg[(0x0Bu << 8u) | 0x30u] == 0x03u);
        assert(st.sioPort022dWrites == 1u);
    }
}

void testPeciSubcommand() {
    D05MockState st;
    unsigned opens = 0u;

    TempFileGuard cap("d05_peci_cap.json");
    writeTextFile(cap.path,
        "{\"schema\":1,\"board\":\"global\",\"action\":\"s02b-peci\","
        "\"pci_vendor\":32902,\"inputs\":{\"completion_code\":64,\"host_id\":4}}");
    std::string out = invoke(st, opens, {"r9-board-eng", "peci", "--capture", cap.path}, 0);
    assert(hasSubstr(out, "\"Pass\"") && opens == 0u);

    // Offline decode & preset
    out = invoke(st, opens, {"r9-board-eng", "peci", "--op", "decode", "--cc", "0x40", "--fcs", "0x80", "--host-id", "0x04"}, 0);
    assert(hasSubstr(out, "\"completion_text\":\"Pass\"") && hasSubstr(out, "\"fcs_done\":true") && opens == 0u);

    out = invoke(st, opens, {"r9-board-eng", "peci", "--op", "preset", "--group", "ia-msr", "--is-write", "true"}, 0);
    assert(hasSubstr(out, "\"cmd\":\"0xb5\"") && hasSubstr(out, "\"wr_len\":14") && opens == 0u);

    // Write without --apply
    (void)invoke(st, opens, {"r9-board-eng", "peci", "--op", "write", "--cmd", "0xA5", "--wr-data", "0x00,0x01"}, 2);
    assert(opens == 0u);

    // Live init (BUG-06: EC[1,0x38]=0, NOT EC[0,0x38]=1!), get-temp (Bank 7 0x31/0x32), fcs (Bank 7 0x25), custom write (H05 single-shot check!)
    (void)invoke(st, opens, {"r9-board-eng", "peci", "--op", "init", "--apply"}, 0);
    assert(st.ecRam[(1u << 8u) | 0x38u] == 0x00u);
    assert(st.ecRam[(0u << 8u) | 0x38u] == 0xAAu);
    out = invoke(st, opens, {"r9-board-eng", "peci", "--op", "get-temp", "--addr", "0x30"}, 0);
    assert(hasSubstr(out, "\"temp_c\":70") && hasSubstr(out, "\"shots_executed\":1"));

    out = invoke(st, opens, {"r9-board-eng", "peci", "--op", "fcs"}, 0);
    assert(hasSubstr(out, "\"fcs_raw\":\"0x80\""));

    const unsigned beforeWr = st.peciTriggerCount;
    out = invoke(st, opens, {"r9-board-eng", "peci", "--op", "write", "--addr", "0x30", "--cmd", "0xA5", "--wr-len", "6", "--wr-data", "0x00,0x01,0x02", "--apply"}, 0);
    assert(hasSubstr(out, "\"shots_executed\":1") && st.peciTriggerCount == beforeWr + 1u);
    assert(st.hwmReg[(7u << 8u) | 0x06u] == 6u); // D05-02 explicit --wr-len honored!
}

void testSbRmiSubcommand() {
    D05MockState st;
    st.amdCpu = true; // R16: SB-RMI is AMD-only; live tests run on AuthenticAMD!
    unsigned opens = 0u;

    TempFileGuard cap("d05_sbrmi_cap.json");
    writeTextFile(cap.path,
        "{\"schema\":1,\"board\":\"global\",\"action\":\"s02b-sbrmi\","
        "\"pci_vendor\":32902,\"inputs\":{\"status_code\":0,\"mailbox_preset\":3}}");
    std::string out = invoke(st, opens, {"r9-board-eng", "sbrmi", "--capture", cap.path}, 0);
    assert(hasSubstr(out, "\"Success\"") && opens == 0u);

    // Offline decode & presets
    out = invoke(st, opens, {"r9-board-eng", "sbrmi", "--op", "decode", "--status", "0x41"}, 0);
    assert(hasSubstr(out, "\"Unknown CMD\"") && opens == 0u);

    out = invoke(st, opens, {"r9-board-eng", "sbrmi", "--op", "presets"}, 0);
    assert(hasSubstr(out, "PPL Fast") && hasSubstr(out, "THM Limit") && opens == 0u);

    // Missing --apply for write/mailbox/process-call
    (void)invoke(st, opens, {"r9-board-eng", "sbrmi", "--op", "mailbox", "--cmd", "0x31", "--data", "0x01,0x02,0x03,0x04"}, 2);
    assert(opens == 0u);

    // Live read, write, mailbox (H08 fix!), process-call, scan-addrs
    out = invoke(st, opens, {"r9-board-eng", "sbrmi", "--op", "read", "--addr", "0x78", "--reg", "0x01"}, 0);
    assert(hasSubstr(out, "\"value_hex\":\"0x21\""));

    (void)invoke(st, opens, {"r9-board-eng", "sbrmi", "--op", "write", "--addr", "0x78", "--reg", "0x01", "--value", "0x55", "--apply"}, 0);
    out = invoke(st, opens, {"r9-board-eng", "sbrmi", "--op", "read", "--addr", "0x78", "--reg", "0x01"}, 0);
    assert(hasSubstr(out, "\"value_hex\":\"0x55\""));

    assert(!st.sbrmiMailboxTriggered);
    out = invoke(st, opens, {"r9-board-eng", "sbrmi", "--op", "mailbox", "--addr", "0x78", "--cmd", "0x31", "--data", "0x01,0x02,0x03,0x04", "--apply"}, 0);
    assert(st.sbrmiMailboxTriggered);
    assert(hasSubstr(out, "\"status_text\":\"Success\"") && hasSubstr(out, "\"0x11\"") && hasSubstr(out, "\"0x44\""));

    out = invoke(st, opens, {"r9-board-eng", "sbrmi", "--op", "process-call", "--addr", "0x78", "--cmd", "0x73", "--data", "0x86,0x00,0x00,0x00,0x00,0x00,0x00", "--apply"}, 0);
    assert(hasSubstr(out, "\"status_text\":\"Success\"") && hasSubstr(out, "\"0xaa\""));

    out = invoke(st, opens, {"r9-board-eng", "sbrmi", "--op", "scan-addrs"}, 0);
    assert(hasSubstr(out, "\"0x78\""));
}

void testClkGenAndFivrSubcommands() {
    D05MockState st;
    unsigned opens = 0u;

    // --- clkgen ---
    TempFileGuard capClk("d05_clkgen_cap.json");
    writeTextFile(capClk.path,
        "{\"schema\":1,\"board\":\"global\",\"action\":\"s02b-clkgen\","
        "\"pci_vendor\":32902,\"inputs\":{\"is_adl\":false,\"n\":1000,\"div_code\":9}}");
    std::string out = invoke(st, opens, {"r9-board-eng", "clkgen", "--capture", capClk.path}, 0);
    assert(hasSubstr(out, "\"100\"") && opens == 0u);

    // Offline calc (Mode 0 + Mode 1 ADL)
    out = invoke(st, opens, {"r9-board-eng", "clkgen", "--op", "calc", "--n", "1200", "--div", "10"}, 0);
    assert(hasSubstr(out, "\"bclk_mhz\":120") && opens == 0u);
    out = invoke(st, opens, {"r9-board-eng", "clkgen", "--op", "calc", "--adl", "--div", "100"}, 0);
    assert(hasSubstr(out, "\"bclk_mhz\":100") && opens == 0u);

    // Write without --apply
    (void)invoke(st, opens, {"r9-board-eng", "clkgen", "--op", "apply-n", "--n", "1050"}, 2);
    assert(opens == 0u);

    // Live Mode 0 read + apply-n + readback
    out = invoke(st, opens, {"r9-board-eng", "clkgen", "--op", "read"}, 0);
    assert(hasSubstr(out, "\"bclk_mhz\":100"));
    (void)invoke(st, opens, {"r9-board-eng", "clkgen", "--op", "apply-n", "--n", "1050", "--immediate", "--apply"}, 0);
    out = invoke(st, opens, {"r9-board-eng", "clkgen", "--op", "read"}, 0);
    assert(hasSubstr(out, "\"bclk_mhz\":105"));

    // Live Mode 1 ADL read + apply-n (no-op) + apply-div
    out = invoke(st, opens, {"r9-board-eng", "clkgen", "--adl", "--op", "read"}, 0);
    assert(hasSubstr(out, "\"is_adl\":true") && hasSubstr(out, "\"bclk_mhz\":100"));
    out = invoke(st, opens, {"r9-board-eng", "clkgen", "--adl", "--op", "apply-n", "--n", "1000", "--apply"}, 0);
    assert(hasSubstr(out, "\"was_noop\":true"));

    // --- fivr ---
    opens = 0u;
    TempFileGuard capFivr("d05_fivr_cap.json");
    writeTextFile(capFivr.path,
        "{\"schema\":1,\"board\":\"global\",\"action\":\"s02b-fivr-vtargets\","
        "\"pci_vendor\":32902,\"inputs\":{\"domain\":4,\"target_mv\":1000}}");
    out = invoke(st, opens, {"r9-board-eng", "fivr", "--capture", capFivr.path}, 0);
    assert(hasSubstr(out, "\"Core\"") && opens == 0u);

    out = invoke(st, opens, {"r9-board-eng", "fivr", "--op", "spec"}, 0);
    assert(hasSubstr(out, "\"Core\"") && hasSubstr(out, "\"Core3\"") && opens == 0u);

    out = invoke(st, opens, {"r9-board-eng", "fivr", "--op", "encode", "--mv", "1000"}, 0);
    assert(hasSubstr(out, "\"0x5000\"") && opens == 0u);

    (void)invoke(st, opens, {"r9-board-eng", "fivr", "--op", "apply", "--domain", "core", "--mv", "1250"}, 2);
    assert(opens == 0u);

    out = invoke(st, opens, {"r9-board-eng", "fivr", "--op", "refresh"}, 0);
    assert(hasSubstr(out, "\"normal_mv\":1000") && hasSubstr(out, "\"mv\":1200"));

    (void)invoke(st, opens, {"r9-board-eng", "fivr", "--op", "apply", "--domain", "core", "--mv", "1250", "--apply"}, 0);
    out = invoke(st, opens, {"r9-board-eng", "fivr", "--op", "refresh"}, 0);
    assert(hasSubstr(out, "\"normal_mv\":1250"));
}

void testEzValuesAndBiosCapSubcommands() {
    D05MockState st;
    unsigned opens = 0u;

    // --- ezvalues ---
    TempFileGuard capEz("d05_ez_cap.json");
    writeTextFile(capEz.path,
        "{\"schema\":1,\"board\":\"global\",\"action\":\"s02b-ezvalues\","
        "\"pci_vendor\":32902,\"inputs\":{\"dword\":2779096485,\"start\":0,\"end_or_width\":32,\"use_width\":true}}");
    std::string out = invoke(st, opens, {"r9-board-eng", "ezvalues", "--capture", capEz.path}, 0);
    assert(hasSubstr(out, "2779096485") && opens == 0u);

    // H11 full 32-bit width UB-free extract & insert
    out = invoke(st, opens, {"r9-board-eng", "ezvalues", "--op", "extract", "--dword", "0xCAFEBABE", "--start", "0", "--width", "32"}, 0);
    assert(hasSubstr(out, "\"0xcafebabe\"") && opens == 0u);

    out = invoke(st, opens, {"r9-board-eng", "ezvalues", "--op", "insert", "--dword", "0x00000000", "--start", "8", "--end", "15", "--value", "0xAB"}, 0);
    assert(hasSubstr(out, "\"0x0000ab00\"") && opens == 0u);

    // --- bios-cap ---
    TempFileGuard hdr("d05_hdr.bin");
    TempFileGuard bios("d05_bios.bin");
    TempFileGuard outCap("d05_out.cap");
    writeBinFile(hdr.path, std::vector<std::uint8_t>(64u, 0xAAu));
    writeBinFile(bios.path, std::vector<std::uint8_t>(256u, 0x55u));

    // Reject overwriting input
    (void)invoke(st, opens, {"r9-board-eng", "bios-cap", "--header", hdr.path, "--bios", bios.path, "--output", bios.path}, 2);
    assert(opens == 0u);

    out = invoke(st, opens, {"r9-board-eng", "bios-cap", "--header", hdr.path, "--bios", bios.path, "--output", outCap.path}, 0);
    assert(hasSubstr(out, "\"written_bytes\":320") && opens == 0u);
    const std::vector<std::uint8_t> capBytes = readBinFile(outCap.path);
    assert(capBytes.size() == 320u && capBytes[0] == 0xAAu && capBytes[64] == 0x55u);
}

void testLegacyVrmAndMps2971Subcommands() {
    D05MockState st;
    unsigned opens = 0u;

    // --- legacy-vrm ---
    TempFileGuard capVrm("d05_ir3520_cap.json");
    writeTextFile(capVrm.path,
        "{\"schema\":1,\"board\":\"global\",\"action\":\"s02b-ir3520-pch\","
        "\"pci_vendor\":32902,\"inputs\":{\"pch_76_fc\":73}}");
    std::string out = invoke(st, opens, {"r9-board-eng", "legacy-vrm", "--capture", capVrm.path}, 0);
    assert(hasSubstr(out, "Read-Only") && opens == 0u);

    // Offline compute (vrm1405 + vrm6926 step + BUG-09 vrm132 11-bit mask & 0.25/0.5/0.125 scaling)
    out = invoke(st, opens, {"r9-board-eng", "legacy-vrm", "--mode", "compute", "--vrm-type", "1405", "--raw-v", "80", "--raw-i", "10", "--vout-mode", "0x02"}, 0);
    assert(hasSubstr(out, "\"vout_mv\":1250") && hasSubstr(out, "\"vrm6926_step_mv\":6.25") && opens == 0u);

    out = invoke(st, opens, {
        "r9-board-eng", "legacy-vrm", "--mode", "compute", "--vrm-type", "132",
        "--raw-v", "4000", "--raw-i", "63688", "--raw-pout", "63788", "--raw-t", "63536",
        "--raw-vin", "63872", "--raw-iin", "63552", "--raw-pin", "63680"
    }, 0);
    assert(std::fabs(extractJsonDouble(out, "vout_mv") - 976.0) < 1e-6);
    assert(std::fabs(extractJsonDouble(out, "iout_a") - 50.0) < 1e-6);
    assert(std::fabs(extractJsonDouble(out, "pout_w") - 150.0) < 1e-6);
    assert(std::fabs(extractJsonDouble(out, "temp_c") - 48.0) < 1e-6);
    assert(std::fabs(extractJsonDouble(out, "vin_mv") - 12000.0) < 1e-6);
    assert(std::fabs(extractJsonDouble(out, "iin_a") - 8.0) < 1e-6);
    assert(std::fabs(extractJsonDouble(out, "pin_w") - 96.0) < 1e-6);
    assert(opens == 0u);

    // IR3520 PCH strictly read-only (-EPERM even with --apply, 0 factory opens)
    out = invoke(st, opens, {"r9-board-eng", "legacy-vrm", "--mode", "ir3520-pch", "--op", "write", "--index", "0", "--value", "0x01", "--apply"}, 3);
    assert(hasSubstr(out, errnoJsonField(-EPERM)) && opens == 0u);

    // Live IR3520 PCH read (84 entries)
    out = invoke(st, opens, {"r9-board-eng", "legacy-vrm", "--mode", "ir3520-pch", "--op", "read"}, 0);
    assert(hasSubstr(out, "\"count\":84"));

    // Live Zenith SOC read + write gate
    (void)invoke(st, opens, {"r9-board-eng", "legacy-vrm", "--mode", "zenith-soc", "--op", "write", "--index", "5", "--value", "0x7E"}, 2);
    (void)invoke(st, opens, {"r9-board-eng", "legacy-vrm", "--mode", "zenith-soc", "--op", "write", "--index", "5", "--value", "0x7E", "--apply"}, 0);
    out = invoke(st, opens, {"r9-board-eng", "legacy-vrm", "--mode", "vrmread-sa"}, 0);
    assert(hasSubstr(out, "\"vout_mv\":1250") && hasSubstr(out, "\"iout_a\":20"));

    // Live VRM132 telemetry via Page 7 regs 0x16/0x18/0x2C/0x1A/0x10/0x12/0x2E (BUG-09)
    out = invoke(st, opens, {"r9-board-eng", "legacy-vrm", "--mode", "vrmread-sa", "--vrm-type", "132"}, 0);
    assert(std::fabs(extractJsonDouble(out, "vout_mv") - 976.0) < 1e-6);
    assert(std::fabs(extractJsonDouble(out, "iout_a") - 50.0) < 1e-6);
    assert(std::fabs(extractJsonDouble(out, "pout_w") - 150.0) < 1e-6);
    assert(std::fabs(extractJsonDouble(out, "iin_a") - 8.0) < 1e-6);
    assert(std::fabs(extractJsonDouble(out, "pin_w") - 96.0) < 1e-6);

    // --- mps2971 ---
    opens = 0u;
    out = invoke(st, opens, {"r9-board-eng", "mps2971", "--op", "lut"}, 0);
    assert(hasSubstr(out, "\"0x47\"") && hasSubstr(out, "\"0x00\"") && opens == 0u);

    out = invoke(st, opens, {"r9-board-eng", "mps2971", "--op", "gate", "--checkvrm", "2"}, 3);
    assert(hasSubstr(out, "VRM not supported") && opens == 0u);

    (void)invoke(st, opens, {"r9-board-eng", "mps2971", "--op", "set-loadline", "--level", "4"}, 2);
    assert(opens == 0u);

    (void)invoke(st, opens, {"r9-board-eng", "mps2971", "--op", "set-loadline", "--level", "4", "--apply"}, 0);
    assert((st.ecSmbWord[(0x40u << 16u) | (2u << 8u) | 0x06u] & 0xFFu) == 0x2Bu);
    (void)invoke(st, opens, {"r9-board-eng", "mps2971", "--op", "set-vcore", "--mv", "1300", "--apply"}, 0);
    assert((st.ecSmbWord[(0x40u << 16u) | (0u << 8u) | 0x21u] & 0x01FFu) == 260u);
    (void)invoke(st, opens, {"r9-board-eng", "mps2971", "--op", "disable-ocp", "--apply"}, 0);
    assert((st.ecRam[(0u << 8u) | 0x40u] & 0x40u) == 0u);
    (void)invoke(st, opens, {"r9-board-eng", "mps2971", "--op", "disable-otp", "--apply"}, 0);
    assert(st.ecSmbWord[(0x40u << 16u) | (0u << 8u) | 0x51u] == 0x00FFu);
}

void testUsbOscOscClampGetAcLlSlipstream() {
    D05MockState st;
    unsigned opens = 0u;

    // --- usb-osc ---
    std::string out = invoke(st, opens, {"r9-board-eng", "usb-osc", "--op", "prescaler", "--rate", "1000"}, 0);
    assert(hasSubstr(out, "\"prescaler\":1020") && hasSubstr(out, "\"0x62\"") && opens == 0u);

    out = invoke(st, opens, {"r9-board-eng", "usb-osc", "--op", "adc-to-mv", "--raw", "2048"}, 0);
    assert(hasSubstr(out, "\"raw_adc12\":2048") && opens == 0u);

    out = invoke(st, opens, {"r9-board-eng", "usb-osc", "--op", "filter-stub"}, 0);
    assert(hasSubstr(out, "\"setup_ui_called\":false") && hasSubstr(out, "Set Filter") && opens == 0u);

    TempFileGuard csvA("d05_osc_a.csv");
    TempFileGuard csvB("d05_osc_b.csv");
    writeTextFile(csvA.path, "1200,1210,1220,1230,1240,1250\n1300,1310,1320,1330,1340,1350\n");
    writeTextFile(csvB.path, "1180,1190,1200,1210,1220,1230\n");
    out = invoke(st, opens, {"r9-board-eng", "usb-osc", "--op", "parse-csv", "--file", csvA.path, "--csv-mode", "playback"}, 0);
    assert(hasSubstr(out, "\"columns\":6") && hasSubstr(out, "\"abs_lowest_mv\":1200") && opens == 0u);
    out = invoke(st, opens, {"r9-board-eng", "usb-osc", "--op", "compare-csv", "--file", csvA.path, "--compare", csvB.path}, 0);
    assert(hasSubstr(out, "\"compatible\":true") && opens == 0u);

    // H03: probe returns -ENODEV cleanly (never exit(0)!)
    out = invoke(st, opens, {"r9-board-eng", "usb-osc", "--op", "probe"}, 3);
    assert(hasSubstr(out, errnoJsonField(-ENODEV)) && hasSubstr(out, "Device not found"));
    (void)invoke(st, opens, {"r9-board-eng", "usb-osc", "--op", "set-rate", "--rate", "500"}, 2);

    // --- osc-clamp ---
    out = invoke(st, opens, {"r9-board-eng", "osc-clamp", "--op", "gate", "--motherboard", "ROG MAXIMUS Z690 APEX", "--pci-vendor", "0x1022", "--pci-device", "0x1480"}, 0);
    assert(hasSubstr(out, "\"board_supported\":true") && hasSubstr(out, "\"amd_smu_supported\":true") && opens == 0u);

    out = invoke(st, opens, {
        "r9-board-eng", "osc-clamp", "--op", "compute",
        "--light-v", "1350,1360,1370", "--light-t", "35,36,37",
        "--heavy-v", "1200,1210,1220", "--heavy-t", "80,82,84"
    }, 0);
    assert(hasSubstr(out, "\"offline\":true") && hasSubstr(out, "\"ec_base_offset\":\"0x80\"") && opens == 0u);

    // Write without --apply rejected
    (void)invoke(st, opens, {
        "r9-board-eng", "osc-clamp", "--op", "apply",
        "--light-v", "1350,1360", "--light-t", "35,36",
        "--heavy-v", "1200,1210", "--heavy-t", "80,82"
    }, 2);
    assert(opens == 0u);

    // Live apply writes 14 EC Bank-1 registers
    out = invoke(st, opens, {
        "r9-board-eng", "osc-clamp", "--op", "apply",
        "--light-v", "1350,1360", "--light-t", "35,36",
        "--heavy-v", "1200,1210", "--heavy-t", "80,82",
        "--apply"
    }, 0);
    assert(hasSubstr(out, "\"writes_applied\":14") && opens == 1u);

    // --- get-ac-ll ---
    opens = 0u;
    out = invoke(st, opens, {"r9-board-eng", "get-ac-ll", "--op", "lookup", "--checkvrm", "4", "--ec-f1", "0x2C"}, 0);
    assert(std::fabs(extractJsonDouble(out, "ec_loadline_mohm") - 0.97) < 1e-6 && opens == 0u);

    out = invoke(st, opens, {"r9-board-eng", "get-ac-ll", "--op", "compute", "--target-v-mv", "1350", "--min-osc-mv", "1150", "--min-sio-mv", "1100", "--max-i", "100"}, 0);
    assert(std::fabs(extractJsonDouble(out, "ac_ll") - 2.0) < 1e-6 &&
           std::fabs(extractJsonDouble(out, "dc_ll") - 1.29) < 1e-6 && opens == 0u);

    // D00-01 sub-1.0 mOhm regression: (1320 - 1200) / 150 = 0.8 (no truncation to 0!)
    out = invoke(st, opens, {"r9-board-eng", "get-ac-ll", "--op", "compute", "--target-v-mv", "1320", "--min-osc-mv", "1200", "--min-sio-mv", "1100", "--max-i", "150"}, 0);
    assert(std::fabs(extractJsonDouble(out, "ac_ll") - 0.8) < 1e-6 &&
           std::fabs(extractJsonDouble(out, "dc_ll") - 0.66) < 1e-6 && opens == 0u);

    // H09 divide-by-zero protection
    out = invoke(st, opens, {"r9-board-eng", "get-ac-ll", "--op", "compute", "--target-v-mv", "1350", "--min-osc-mv", "1150", "--min-sio-mv", "1100", "--max-i", "0"}, 3);
    assert(hasSubstr(out, errnoJsonField(-EDOM)) && opens == 0u);

    // Live lookup reads EC[0,0xF1] == 0x2C
    out = invoke(st, opens, {"r9-board-eng", "get-ac-ll", "--op", "lookup", "--checkvrm", "4", "--live"}, 0);
    assert(std::fabs(extractJsonDouble(out, "ec_loadline_mohm") - 0.97) < 1e-6 &&
           hasSubstr(out, "\"hardware_accessed\":true") && opens == 1u);

    // Live run requires --apply; with --apply cleanly returns -ENODEV (no USB OSC)
    (void)invoke(st, opens, {"r9-board-eng", "get-ac-ll", "--op", "run"}, 2);
    out = invoke(st, opens, {"r9-board-eng", "get-ac-ll", "--op", "run", "--apply"}, 3);
    assert(hasSubstr(out, errnoJsonField(-ENODEV)));

    // --- slipstream-ec ---
    opens = 0u;
    TempFileGuard biosFile("d05_slip_bios.bin");
    TempFileGuard ecFile("d05_slip_ec.bin");
    TempFileGuard extFile("d05_slip_ext.bin");
    TempFileGuard patchFile("d05_slip_patched.bin");

    std::vector<std::uint8_t> biosRom(0x40000u, 0x00u); // 256 KB
    const std::vector<std::uint8_t> oldEc = makeSampleEcRom("1001", 0x11u);
    const std::vector<std::uint8_t> newEc = makeSampleEcRom("2002", 0x22u);
    std::memcpy(biosRom.data() + 0x10000u, oldEc.data(), oldEc.size());
    writeBinFile(biosFile.path, biosRom);
    writeBinFile(ecFile.path, newEc);

    out = invoke(st, opens, {"r9-board-eng", "slipstream-ec", "--op", "inspect", "--bios", biosFile.path}, 0);
    assert(hasSubstr(out, "\"ec_offset\":\"0x10000\"") && hasSubstr(out, "\"cortex_m_sig_a\"") && hasSubstr(out, "MBEC-1001") && opens == 0u);

    out = invoke(st, opens, {"r9-board-eng", "slipstream-ec", "--op", "extract", "--bios", biosFile.path, "--output", extFile.path}, 0);
    assert(hasSubstr(out, "\"extracted_bytes\":131072") && readBinFile(extFile.path) == oldEc && opens == 0u);

    out = invoke(st, opens, {"r9-board-eng", "slipstream-ec", "--op", "patch", "--bios", biosFile.path, "--ec", ecFile.path, "--output", patchFile.path, "--override-ver", "MBEC-9999", "--override-brd", "55"}, 0);
    assert(hasSubstr(out, "\"ec_version\":\"MBEC-9999\"") && hasSubstr(out, "\"brd_type\":\"0x37\"") && opens == 0u);
    assert(readBinFile(biosFile.path) == biosRom); // original immutable

    // --live hard-blocked with -EPERM
    out = invoke(st, opens, {"r9-board-eng", "slipstream-ec", "--live", "--bios", biosFile.path}, 3);
    assert(hasSubstr(out, errnoJsonField(-EPERM)) && hasSubstr(out, "\"hard_blocked\":true") && opens == 0u);
}

void testFlashEcHardBlockAndOfflinePatch() {
    D05MockState st;
    unsigned opens = 0u;

    // 1. status (offline policy report)
    std::string out = invoke(st, opens, {"r9-flashec", "status", "--json"}, 0);
    assert(hasSubstr(out, "\"hard_blocked\":true") &&
           hasSubstr(out, "\"live_flash_allowed\":false") &&
           hasSubstr(out, "\"supports_live\":false") &&
           hasSubstr(out, "\"supports_offline\":true") &&
           hasSubstr(out, "\"hardware_accessed\":false") &&
           opens == 0u);

    // 2. status --capture with live_hardware=true -> -EPERM exit 3!
    TempFileGuard capLive("d05_flashec_live.json");
    writeTextFile(capLive.path,
        "{\"schema\":1,\"board\":\"global\",\"action\":\"s02b-flashec-mock\","
        "\"pci_vendor\":32902,\"inputs\":{\"live_hardware\":true}}");
    out = invoke(st, opens, {"r9-flashec", "status", "--capture", capLive.path}, 3);
    assert(hasSubstr(out, errnoJsonField(-EPERM)) && opens == 0u);

    // 3. Offline inspect + patch-offline + in-memory mock verification
    TempFileGuard ecIn("d05_flashec_in.bin");
    TempFileGuard ecOut("d05_flashec_out.bin");
    const std::vector<std::uint8_t> origRom = makeSampleEcRom("1234", 0x05u);
    writeBinFile(ecIn.path, origRom);

    out = invoke(st, opens, {"r9-flashec", "inspect", "--file", ecIn.path, "--json"}, 0);
    assert(hasSubstr(out, "\"version\":\"1234\"") &&
           hasSubstr(out, "\"used_fast_offset\":true") &&
           hasSubstr(out, "\"brd_type_a\":\"0x05\"") &&
           hasSubstr(out, "\"dont_update_flag\":false") &&
           hasSubstr(out, "\"hardware_accessed\":false") &&
           opens == 0u);

    out = invoke(st, opens, {
        "r9-flashec", "patch-offline",
        "--file", ecIn.path,
        "--output", ecOut.path,
        "--override-ver", "5678",
        "--override-brd", "9",
        "--dont-update",
        "--verify-mock",
        "--json"
    }, 0);
    assert(hasSubstr(out, "\"detected_version\":\"5678\"") &&
           hasSubstr(out, "\"dont_update_set\":true") &&
           hasSubstr(out, "\"mock_verified\":true") &&
           hasSubstr(out, "\"mock_pages_programmed\":512") &&
           hasSubstr(out, "\"live_flash_allowed\":false") &&
           hasSubstr(out, "\"hardware_accessed\":false") &&
           opens == 0u);

    const std::vector<std::uint8_t> patchedBytes = readBinFile(ecOut.path);
    assert(patchedBytes.size() == R84FlashEcEngine::kImageSizeBytes);
    assert(patchedBytes[R84FlashEcEngine::kBrdTypeOffsetA] == 9u);
    assert(patchedBytes[R84FlashEcEngine::kBrdTypeOffsetB] == 9u);
    assert(patchedBytes[R84FlashEcEngine::kDontUpdateOffset] == R84FlashEcEngine::kDontUpdateMarker);
    assert(readBinFile(ecIn.path) == origRom); // input ROM untouched

    // Inspect patched ROM confirms version & dont_update_flag
    out = invoke(st, opens, {"r9-flashec", "inspect", "--file", ecOut.path}, 0);
    assert(hasSubstr(out, "\"version\":\"5678\"") && hasSubstr(out, "\"dont_update_flag\":true") && opens == 0u);

    // D05-01 CLI regression: "MBEC-<BOARD>-<VVVV>" + 2-char left-padded override ("42" -> "0042") across both 0xE587 & 0xF436!
    {
        TempFileGuard ecDualIn("d05_flashec_dual_in.bin");
        TempFileGuard ecDualOut("d05_flashec_dual_out.bin");
        std::vector<std::uint8_t> dualRom(R84FlashEcEngine::kImageSizeBytes, 0xFFu);
        std::memcpy(dualRom.data() + R84FlashEcEngine::kFastMarkerOffsetA, "MBEC-Z690-0102", 14u);
        std::memcpy(dualRom.data() + R84FlashEcEngine::kFastMarkerOffsetB, "MBEC-Z690-0102", 14u);
        writeBinFile(ecDualIn.path, dualRom);
        out = invoke(st, opens, {"r9-flashec", "inspect", "--file", ecDualIn.path}, 0);
        assert(hasSubstr(out, "\"version\":\"0102\""));
        out = invoke(st, opens, {
            "r9-flashec", "patch-offline", "--file", ecDualIn.path,
            "--output", ecDualOut.path, "--override-ver", "42"
        }, 0);
        assert(hasSubstr(out, "\"detected_version\":\"0042\""));
        const std::vector<std::uint8_t> dualPatched = readBinFile(ecDualOut.path);
        assert(std::memcmp(dualPatched.data() + R84FlashEcEngine::kFastMarkerOffsetA, "MBEC-Z690-0042", 14u) == 0);
        assert(std::memcmp(dualPatched.data() + R84FlashEcEngine::kFastMarkerOffsetB, "MBEC-Z690-0042", 14u) == 0);
    }

    // 4. H01 CRITICAL HARD-BLOCK MATRIX: EVERY live flash / --apply / --live attempt -> -EPERM exit 3, ZERO factory calls!
    const std::vector<std::vector<std::string>> blockedAttempts = {
        {"r9-flashec", "status", "--apply"},
        {"r9-flashec", "status", "--live"},
        {"r9-flashec", "inspect", "--file", ecIn.path, "--apply"},
        {"r9-flashec", "inspect", "--file", ecIn.path, "--live"},
        {"r9-flashec", "patch-offline", "--file", ecIn.path, "--output", ecOut.path, "--apply"},
        {"r9-flashec", "patch-offline", "--file", ecIn.path, "--output", ecOut.path, "--live"},
        {"r9-flashec", "flash", "--file", ecIn.path},
        {"r9-flashec", "flash-live", "--file", ecIn.path},
        {"r9-flashec", "program", "--file", ecIn.path},
        {"r9-flashec", "erase"},
        {"r9-flashec", "write", "--file", ecIn.path},
        {"r9-flashec", "save-live", "--output", ecOut.path}
    };
    for (std::size_t i = 0; i < blockedAttempts.size(); ++i) {
        out = invoke(st, opens, blockedAttempts[i], 3);
        assert(hasSubstr(out, errnoJsonField(-EPERM)));
        assert(hasSubstr(out, "\"hard_blocked\":true"));
        assert(hasSubstr(out, "\"live_flash_allowed\":false"));
        assert(hasSubstr(out, "\"hardware_accessed\":false"));
        assert(opens == 0u);
    }
}

void testAmdHostRefusesIntelOnlyPeciAndFivr() {
    D05MockState st;
    st.amdCpu = true;
    st.pciHostId = 0x14D81022u;
    st.pciFchSmbId = 0x790B1022u;
    st.enableAmdFchSmb = true;
    st.amdFchIoBase = 0x0B00u;
    st.fchPresentAddrs = {0xA2u};
    unsigned opens = 0u;

    // 1. Offline peci & fivr ops still succeed with ZERO factory calls on AMD
    std::string out = invoke(st, opens, {"r9-board-eng", "peci", "--op", "decode", "--cc", "0x40", "--fcs", "0x80"}, 0);
    assert(hasSubstr(out, "\"offline\":true") && opens == 0u && st.totalIoOps == 0u);
    out = invoke(st, opens, {"r9-board-eng", "peci", "--op", "preset", "--group", "pkg-config"}, 0);
    assert(hasSubstr(out, "\"offline\":true") && opens == 0u && st.totalIoOps == 0u);
    out = invoke(st, opens, {"r9-board-eng", "fivr", "--op", "spec"}, 0);
    assert(hasSubstr(out, "\"offline\":true") && opens == 0u && st.totalIoOps == 0u);
    out = invoke(st, opens, {"r9-board-eng", "fivr", "--op", "encode", "--mv", "1000"}, 0);
    assert(hasSubstr(out, "\"0x5000\"") && opens == 0u && st.totalIoOps == 0u);

    // 2. Missing --apply still rejected at CLI parse stage with ZERO factory calls
    (void)invoke(st, opens, {"r9-board-eng", "peci", "--op", "init"}, 2);
    (void)invoke(st, opens, {"r9-board-eng", "fivr", "--op", "apply", "--domain", "core", "--mv", "1100"}, 2);
    assert(opens == 0u && st.totalIoOps == 0u);

    // 3. ALL live PECI ops refused on AuthenticAMD with -ENODEV and ZERO IO/SIO/EC/PECI ops!
    const std::vector<std::vector<std::string>> peciLiveCmds = {
        {"r9-board-eng", "peci", "--op", "get-dib"},
        {"r9-board-eng", "peci", "--op", "get-temp", "--addr", "0x30"},
        {"r9-board-eng", "peci", "--op", "fcs"},
        {"r9-board-eng", "peci", "--op", "read", "--cmd", "0xA1", "--wr-data", "0x00,0x01"},
        {"r9-board-eng", "peci", "--op", "scan-msrs", "--start-msr", "0x0000", "--end-msr", "0x0002"},
        {"r9-board-eng", "peci", "--op", "init", "--apply"},
        {"r9-board-eng", "peci", "--op", "write", "--cmd", "0xA5", "--wr-data", "0x00,0x01", "--apply"}
    };
    for (std::size_t i = 0; i < peciLiveCmds.size(); ++i) {
        out = invoke(st, opens, peciLiveCmds[i], 3);
        assert(hasSubstr(out, errnoJsonField(-ENODEV)));
        assert(hasSubstr(out, "\"hardware_accessed\":false"));
        assert(hasSubstr(out, "\"cpu_vendor\":\"AuthenticAMD\""));
        assert(st.totalIoOps == 0u);
        assert(st.peciTriggerCount == 0u);
        assert(st.ecRam[(1u << 8u) | 0x38u] == 0x01u); // EC Bank 1 PECI enable untouched
    }

    // 4. ALL live FIVR ops refused on AuthenticAMD with -ENODEV and ZERO IO/EC ops!
    const std::vector<std::vector<std::string>> fivrLiveCmds = {
        {"r9-board-eng", "fivr", "--op", "refresh"},
        {"r9-board-eng", "fivr", "--op", "apply", "--domain", "core", "--mv", "1250", "--apply"}
    };
    for (std::size_t i = 0; i < fivrLiveCmds.size(); ++i) {
        out = invoke(st, opens, fivrLiveCmds[i], 3);
        assert(hasSubstr(out, errnoJsonField(-ENODEV)));
        assert(hasSubstr(out, "\"hardware_accessed\":false"));
        assert(hasSubstr(out, "\"cpu_vendor\":\"AuthenticAMD\""));
        assert(st.totalIoOps == 0u);
        assert(st.fivrDomain[(4u << 16u) | (1u << 8u) | 0x28u] == 0x50u); // FIVR Core target untouched
    }

    // 5. Vendor-agnostic / AMD D05 commands stay 100% functional on AuthenticAMD!
    out = invoke(st, opens, {"r9-board-eng", "ecsmb", "--op", "scan"}, 0);
    assert(hasSubstr(out, "\"0x40\""));
    out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "scan"}, 0);
    assert(hasSubstr(out, "\"bus\":\"amd-fch-smb\"") && hasSubstr(out, "\"0xa2\""));
    out = invoke(st, opens, {"r9-board-eng", "nct-sio", "--op", "poll"}, 0);
    assert(hasSubstr(out, "\"amd_quirk\":true") && hasSubstr(out, "\"VCORE\""));
    out = invoke(st, opens, {"r9-board-eng", "get-ac-ll", "--op", "lookup", "--checkvrm", "4", "--live"}, 0);
    assert(hasSubstr(out, "\"hardware_accessed\":true"));
    out = invoke(st, opens, {"r9-flashec", "status"}, 0);
    assert(hasSubstr(out, "\"hard_blocked\":true"));
}

void testIntelHostRefusesAmdOnlySbRmi() {
    D05MockState st;
    st.amdCpu = false; // GenuineIntel
    unsigned opens = 0u;

    // 1. Offline sbrmi ops still succeed with ZERO factory calls on Intel
    std::string out = invoke(st, opens, {"r9-board-eng", "sbrmi", "--op", "decode", "--status", "0x41"}, 0);
    assert(hasSubstr(out, "\"offline\":true") && opens == 0u && st.totalIoOps == 0u);
    out = invoke(st, opens, {"r9-board-eng", "sbrmi", "--op", "presets"}, 0);
    assert(hasSubstr(out, "\"offline\":true") && opens == 0u && st.totalIoOps == 0u);

    // 2. Missing --apply still rejected at CLI parse stage with ZERO factory calls
    (void)invoke(st, opens, {"r9-board-eng", "sbrmi", "--op", "init"}, 2);
    (void)invoke(st, opens, {"r9-board-eng", "sbrmi", "--op", "write", "--addr", "0x78", "--reg", "0x01", "--value", "0x55"}, 2);
    assert(opens == 0u && st.totalIoOps == 0u);

    // 3. ALL 7 live SB-RMI ops refused on GenuineIntel with -ENODEV and ZERO IO/SIO/EC ops!
    const std::vector<std::vector<std::string>> sbRmiLiveCmds = {
        {"r9-board-eng", "sbrmi", "--op", "init", "--apply"},
        {"r9-board-eng", "sbrmi", "--op", "toggle-tsi", "--mask", "1", "--apply"},
        {"r9-board-eng", "sbrmi", "--op", "read", "--addr", "0x78", "--reg", "0x01"},
        {"r9-board-eng", "sbrmi", "--op", "write", "--addr", "0x78", "--reg", "0x01", "--value", "0x55", "--apply"},
        {"r9-board-eng", "sbrmi", "--op", "mailbox", "--addr", "0x78", "--cmd", "0x31", "--data", "0x01,0x02,0x03,0x04", "--apply"},
        {"r9-board-eng", "sbrmi", "--op", "process-call", "--addr", "0x78", "--cmd", "0x73", "--data", "0x86,0x00,0x00,0x00,0x00,0x00,0x00", "--apply"},
        {"r9-board-eng", "sbrmi", "--op", "scan-addrs"}
    };
    for (std::size_t i = 0; i < sbRmiLiveCmds.size(); ++i) {
        out = invoke(st, opens, sbRmiLiveCmds[i], 3);
        assert(hasSubstr(out, errnoJsonField(-ENODEV)));
        assert(hasSubstr(out, "\"hardware_accessed\":false"));
        assert(hasSubstr(out, "\"cpu_vendor\":\"GenuineIntel\""));
        assert(st.totalIoOps == 0u);
        assert(st.ecWriteCount == 0u);
        assert(!st.sbrmiMailboxTriggered);
    }
}

void testPchSmbAndIr3520EnsureMbSmbDiscovery() {
    D05MockState st;
    st.pciHostId = 0x09A08086u;
    st.pciPchSmbId = 0x7AA38086u;      // W790 Intel PCH SMBus 8086:7aa3
    st.pciPchSmbCmd = 0x0003u;         // IO + MEM enabled
    st.pciPchSmbClassRev = 0x0C050011u; // Class 0x0C05 (SMBus)
    st.pciPchSmbBar4 = 0x00000781u;    // BAR4 Port I/O -> 0x0780
    st.pchIoBase = 0x0780u;
    st.pchPresentAddrs = {0x88u, 0x76u};
    st.pchByte[(0x88u << 8u) | 0x00u] = 0x5Au;
    st.pchByte[(0x76u << 8u) | 0xFCu] = 0x49u; // IR3520 ID
    for (unsigned i = 0; i < 84u; ++i) {
        st.pchByte[(0x76u << 8u) | i] = static_cast<std::uint8_t>((i + 3u) & 0xFFu);
    }

    unsigned opens = 0u;
    // 1. pchsmb scan without --io-base MUST discover 0x0780 with ZERO touches to 0xEFA0!
    std::string out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "scan", "--json"}, 0);
    assert(hasSubstr(out, "\"bus\":\"pch\""));
    assert(hasSubstr(out, "\"io_base\":\"0x0780\""));
    assert(hasSubstr(out, "\"0x88\""));
    assert(st.pchDefaultEfa0IoOps == 0u);
    assert(st.pchIntelIoOps > 0u);

    // 2. pchsmb read without --io-base also discovers 0x0780!
    out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "read", "--protocol", "byte", "--addr", "0x88", "--cmd", "0x00", "--hex"}, 0);
    assert(hasSubstr(out, "\"io_base\":\"0x0780\"") && hasSubstr(out, "\"formatted_value\":\"0x5a\""));
    assert(st.pchDefaultEfa0IoOps == 0u);

    // 3. legacy-vrm ir3520-pch read without --io-base discovers 0x0780 with ZERO touches to 0xEFA0!
    out = invoke(st, opens, {"r9-board-eng", "legacy-vrm", "--mode", "ir3520-pch", "--op", "read"}, 0);
    assert(hasSubstr(out, "\"count\":84"));
    assert(st.pchDefaultEfa0IoOps == 0u);

    // 4. Explicit --io-base override bypasses discovery and uses the requested I/O port!
    out = invoke(st, opens, {"r9-board-eng", "pchsmb", "--op", "scan", "--io-base", "0xefa0"}, 0);
    assert(hasSubstr(out, "\"io_base\":\"0xefa0\""));
    assert(st.pchDefaultEfa0IoOps > 0u);
}

void testPeciValidationAndFivrSentinel() {
    // 1. PECI live-style busy-poll + W790 golden vectors + fail-closed diagnostics
    {
        D05MockState st;
        st.peciLiveSelfClear = true;
        st.hwmReg[(7u << 8u) | 0x01u] = 0x84u; // PECI enabled, GO clear
        st.hwmReg[(7u << 8u) | 0x09u] = 100u;  // TjMax = 100 C
        st.hwmReg[(7u << 8u) | 0x25u] = 0x00u; // Zero FCS errors
        st.hwmReg[(7u << 8u) | 0x31u] = 0x92u; // 0xF592 -> 58 C
        st.hwmReg[(7u << 8u) | 0x32u] = 0xF5u;
        unsigned opens = 0u;

        std::string out = invoke(st, opens, {"r9-board-eng", "peci", "--op", "get-temp", "--addr", "0x30"}, 0);
        assert(hasSubstr(out, "\"temp_c\":58"));

        // raw16 == 0x0000 -> -ENODEV (NEVER bogus temp_c: 100!)
        st.hwmReg[(7u << 8u) | 0x31u] = 0x00u;
        st.hwmReg[(7u << 8u) | 0x32u] = 0x00u;
        out = invoke(st, opens, {"r9-board-eng", "peci", "--op", "get-temp", "--addr", "0x30"}, 3);
        assert(hasSubstr(out, errnoJsonField(-ENODEV)) && !hasSubstr(out, "\"temp_c\""));

        // get-dib SPR Rev 4.1 (CC=0x00, eax=0x00004100) -> rc=0 with dib_domains & dib_revision!
        st.hwmReg[(7u << 8u) | 0x2Au] = 0x00u;
        for (std::uint8_t r = 0x2Bu; r <= 0x32u; ++r) st.hwmReg[(7u << 8u) | r] = 0x00u;
        st.hwmReg[(7u << 8u) | 0x2Cu] = 0x41u;
        out = invoke(st, opens, {"r9-board-eng", "peci", "--op", "get-dib", "--addr", "0x30"}, 0);
        assert(hasSubstr(out, "\"eax\":\"0x00004100\"") &&
               hasSubstr(out, "\"dib_domains\":0") &&
               hasSubstr(out, "\"dib_revision\":\"0x41\""));

        // get-dib all-zero -> -ENODEV with completion_code/completion_text diagnostics!
        st.hwmReg[(7u << 8u) | 0x2Cu] = 0x00u;
        out = invoke(st, opens, {"r9-board-eng", "peci", "--op", "get-dib", "--addr", "0x30"}, 3);
        assert(hasSubstr(out, errnoJsonField(-ENODEV)) &&
               hasSubstr(out, "\"completion_code\":\"0x00\"") &&
               hasSubstr(out, "No Response / Unimplemented"));

        // custom read with CC=0x00 -> -ENODEV retaining diagnostic fields!
        st.hwmReg[(7u << 8u) | 0x2Au] = 0x00u;
        st.hwmReg[(7u << 8u) | 0x2Bu] = 0xAAu;
        out = invoke(st, opens, {"r9-board-eng", "peci", "--op", "read", "--addr", "0x30", "--cmd", "0xA1", "--wr-data", "0x00,0x01"}, 3);
        assert(hasSubstr(out, errnoJsonField(-ENODEV)) &&
               hasSubstr(out, "\"completion_code\":\"0x00\"") &&
               hasSubstr(out, "\"completion_text\":\"No Response / Unimplemented\"") &&
               hasSubstr(out, "\"eax\":\"0x000000aa\"") &&
               hasSubstr(out, "\"fcs_status\":\"0x00\""));
    }

    // 2. FIVR Bank-3 all-0xFF sentinel -> -ENODEV with ZERO EC[1,0x37] writes on refresh & apply!
    {
        D05MockState st;
        const auto &adcs = R84FivrVTargetsController::adcChannelSpecs();
        for (std::size_t i = 0; i < adcs.size(); ++i) {
            st.ecRam[(3u << 8u) | adcs[i].hiReg] = 0xFFu;
            st.ecRam[(3u << 8u) | adcs[i].loReg] = 0xFFu;
        }
        st.ecRam[(1u << 8u) | 0x37u] = 0x00u;
        st.ecWriteCount = 0u;
        unsigned opens = 0u;

        std::string out = invoke(st, opens, {"r9-board-eng", "fivr", "--op", "refresh"}, 3);
        assert(hasSubstr(out, errnoJsonField(-ENODEV)) && hasSubstr(out, "0xFFFF"));
        assert(st.ecWriteCount == 0u);
        assert(st.ecRam[(1u << 8u) | 0x37u] == 0x00u);

        out = invoke(st, opens, {"r9-board-eng", "fivr", "--op", "apply", "--domain", "core", "--mv", "1100", "--apply"}, 3);
        assert(hasSubstr(out, errnoJsonField(-ENODEV)) && hasSubstr(out, "0xFFFF"));
        assert(st.ecWriteCount == 0u);
        assert(st.ecRam[(1u << 8u) | 0x37u] == 0x00u);
    }
}

} // namespace

int main() {
    testCatalogAndDispatchBasics();
    testEcSmbSubcommand();
    testPchSmbSubcommand();
    testPchSmbAm5FchRouting();
    testNctSioSubcommand();
    testNctSioAutoAmdQuirk();
    testPeciSubcommand();
    testSbRmiSubcommand();
    testClkGenAndFivrSubcommands();
    testEzValuesAndBiosCapSubcommands();
    testLegacyVrmAndMps2971Subcommands();
    testUsbOscOscClampGetAcLlSlipstream();
    testFlashEcHardBlockAndOfflinePatch();
    testAmdHostRefusesIntelOnlyPeciAndFivr();
    testIntelHostRefusesAmdOnlySbRmi();
    testPchSmbAndIr3520EnsureMbSmbDiscovery();
    testPeciValidationAndFivrSentinel();

    std::cout << "r9_d05_cli_test: PASS (" << gChecksPassed << " CLI invocations verified)\n";
    return 0;
}
