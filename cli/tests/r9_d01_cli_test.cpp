// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d01_cmd.h"
#include "r9_cli_common.h"

#include "core/r8_bus_vrm.h"
#include "core/r8_new_panels.h"
#include "core/r8_unported_panels.h"
#include "core/r9_parity_catalog.h"

#undef NDEBUG
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace octool::core;
using namespace octool::cli;

namespace octool { namespace cli {
int runR9D01CommandWithDmiBoard(const std::vector<std::string> &args,
                                std::ostream &out,
                                const BackendFactory &factory,
                                bool overrideDmiBoard,
                                const std::string &dmiBoardOverride);
} } // namespace octool::cli

namespace {

// ---------------------------------------------------------------------------
// Register-level mock HardwareBackend simulating:
//   - ACPI EC Ports 0x66/0x62 + Banked EC RAM + EC-SMBus / EC-I2C Mailbox
//   - Intel PCH SMBus Port I/O 0xefa0..0xefaf
//   - Synopsys DW_apb_i2c MMIO window (configurable base)
// ---------------------------------------------------------------------------
class D01MockHardwareBackend final : public HardwareBackend {
public:
    std::uint64_t nvlMmioBase = R8NvlI2cMasterConfig::DefaultMmioBase;
    std::uint16_t smbusIoBase = R8MbSmbConfig::DefaultIoBase;
    std::uint16_t amdFchIoBase = R8AmdFchSmbConfig::DefaultIoBase;
    bool enablePciMock = false;
    std::uint32_t pciHostId = 0x00000000u;     // PCI 0:0.0
    std::uint32_t pciFchSmbId = 0x00000000u;   // PCI 0:20.0 (0:0x14.0)
    bool enablePchSmbPciMock = false;
    std::uint32_t pciPchSmbId = 0x7aa38086u;    // PCI 0:1f.4 +0x00 (W790 8086:7aa3)
    std::uint32_t pciPchSmbCmd = 0x00000003u;   // PCI 0:1f.4 +0x04
    std::uint32_t pciPchSmbClass = 0x0c050011u; // PCI 0:1f.4 +0x08 (class 0x0c05)
    std::uint32_t pciPchSmbBar4 = 0x00000781u;  // PCI 0:1f.4 +0x20 (BAR4 I/O 0x0780)
    bool enableAmdFchSmb = false;

    // EC RAM: key = (bank << 8) | offset
    std::map<std::uint16_t, std::uint8_t> ecRam;

    // EC-SMBus devices: key = (mux << 24) | (addr << 16) | (page << 8) | reg
    std::set<std::uint8_t> ecSmbPresent;
    bool ecSmbStrictPresence = false;
    std::map<std::uint8_t, std::uint8_t> ecSmbPage;
    std::map<std::uint32_t, std::uint8_t> ecSmbBytes;
    std::map<std::uint32_t, std::uint16_t> ecSmbWords;
    std::map<std::uint32_t, std::uint32_t> ecSmbDwords;
    // VRM192C sub-block registers: key = (addr << 16) | (page << 8) | sub
    std::map<std::uint32_t, std::uint16_t> vrm192cSubs;
    std::uint8_t vrm192cPendingSub = 0;
    std::vector<std::array<std::uint8_t, 4> > vrm192cCdWrites;

    // Intel PCH SMBus devices: key = (addr << 8) | reg
    std::set<std::uint8_t> mbSmbPresent;
    std::map<std::uint16_t, std::uint8_t> mbSmbBytes;
    std::map<std::uint16_t, std::uint16_t> mbSmbWords;
    std::vector<std::uint8_t> dramRgbLedRamWrites;
    bool captureDramLedRam = false;
    std::uint16_t lastDramRgbPtr = 0;

    // AMD FCH SMBus devices (0x0B00..0x0B0F): key = (addr << 8) | reg
    std::set<std::uint8_t> amdFchPresent;
    std::map<std::uint16_t, std::uint8_t> amdFchBytes;
    std::map<std::uint16_t, std::uint16_t> amdFchWords;
    std::vector<std::uint8_t> amdFchDramRgbLedRamWrites;
    std::vector<std::uint8_t> amdFchSendByteLog;
    std::uint16_t lastAmdFchDramRgbPtr = 0;

    // NVL DW_apb_i2c devices: key = (addr << 16) | (page << 8) | reg
    std::map<std::uint8_t, std::uint8_t> i2cPage;
    std::map<std::uint32_t, std::uint8_t> i2cBytes;
    std::map<std::uint32_t, std::uint16_t> i2cWords;
    std::map<std::uint32_t, std::uint32_t> i2cDwords;

    unsigned ioOps = 0;
    unsigned memOps = 0;
    unsigned pciOps = 0;
    unsigned pchSmbPciReads = 0;
    unsigned intelMbSmbIoOps = 0;
    unsigned amdFchSmbIoOps = 0;
    bool mockAmdCpu = false;
    bool mockHygonCpu = false;
    bool mockIntelCpu = false;
    unsigned cpuidOps = 0;

    static std::uint16_t ecKey(std::uint8_t bank, std::uint8_t off) {
        return static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8) | off);
    }
    static std::uint32_t ecSmbKey(std::uint8_t mux, std::uint8_t addr,
                                  std::uint8_t page, std::uint8_t reg) {
        return (static_cast<std::uint32_t>(mux) << 24) |
               (static_cast<std::uint32_t>(addr) << 16) |
               (static_cast<std::uint32_t>(page) << 8) |
               static_cast<std::uint32_t>(reg);
    }
    static std::uint32_t i2cKey(std::uint8_t addr, std::uint8_t page, std::uint8_t reg) {
        return (static_cast<std::uint32_t>(addr) << 16) |
               (static_cast<std::uint32_t>(page) << 8) |
               static_cast<std::uint32_t>(reg);
    }
    static std::uint16_t mbKey(std::uint8_t addr, std::uint8_t reg) {
        return static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8) | reg);
    }

    Backend backend(Space) const override { return Backend::Module; }

    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        ++cpuidOps;
        CpuIdReply r;
        r.error = 0;
        if (leaf == 0u) {
            if (mockAmdCpu) {
                r.words[0] = 0x10u;
                r.words[1] = 0x68747541u; // "Auth"
                r.words[3] = 0x69746e65u; // "enti"
                r.words[2] = 0x444d4163u; // "cAMD"
            } else if (mockHygonCpu) {
                r.words[0] = 0x10u;
                r.words[1] = 0x6f677948u; // "Hygo"
                r.words[3] = 0x6e65476eu; // "nGen"
                r.words[2] = 0x656e6975u; // "uine"
            } else if (mockIntelCpu) {
                r.words[0] = 0x20u;
                r.words[1] = 0x756e6547u; // "Genu"
                r.words[3] = 0x49656e69u; // "ineI"
                r.words[2] = 0x6c65746eu; // "ntel"
            }
        }
        return r;
    }

    Reply execute(const Request &req) override {
        Reply rep;
        rep.error = 0;
        rep.value = 0;
        if (req.space == Space::Io) {
            ++ioOps;
            handleIo(req, rep);
            return rep;
        }
        if (req.space == Space::Memory) {
            ++memOps;
            handleMem(req, rep);
            return rep;
        }
        if (req.space == Space::Pci && enablePciMock) {
            ++pciOps;
            if (!req.write && req.bus == 0u && req.device == 0u && req.function == 0u && req.address == 0x00u) {
                rep.value = pciHostId;
                return rep;
            }
            if (!req.write && req.bus == 0u && req.device == 0x14u && req.function == 0u && req.address == 0x00u) {
                rep.value = pciFchSmbId;
                return rep;
            }
            if (!req.write && enablePchSmbPciMock &&
                req.bus == 0u && req.device == 0x1fu && req.function == 4u) {
                ++pchSmbPciReads;
                if (req.address == 0x00u) { rep.value = pciPchSmbId; return rep; }
                if (req.address == 0x04u) { rep.value = pciPchSmbCmd; return rep; }
                if (req.address == 0x08u) { rep.value = pciPchSmbClass; return rep; }
                if (req.address == 0x20u) { rep.value = pciPchSmbBar4; return rep; }
                rep.value = 0u;
                return rep;
            }
            rep.value = 0xffffffffULL;
            return rep;
        }
        rep.error = -EOPNOTSUPP;
        return rep;
    }

private:
    // EC 0x66/0x62 FSM state
    std::uint8_t ecBank_ = 0;
    std::uint8_t ecCmd_ = 0;
    bool ecExpectOffset_ = false;
    bool ecExpectValue_ = false;
    std::uint8_t ecOffset_ = 0;
    bool ecObfReady_ = false;
    std::uint8_t ecObfByte_ = 0;

    // PCH SMBus registers
    std::uint8_t smbSts_ = 0;
    std::uint8_t smbCmd_ = 0;
    std::uint8_t smbSlva_ = 0;
    std::uint8_t smbD0_ = 0;
    std::uint8_t smbD1_ = 0;

    // AMD FCH SMBus registers (PIIX4-compatible)
    std::uint8_t fchSts_ = 0;
    std::uint8_t fchCmd_ = 0;
    std::uint8_t fchSlva_ = 0;
    std::uint8_t fchD0_ = 0;
    std::uint8_t fchD1_ = 0;

    // DW_apb_i2c registers
    std::uint32_t dwCon_ = 0x25u;
    std::uint32_t dwTar_ = 0;
    std::uint32_t dwEnable_ = 1u;
    std::vector<std::uint8_t> dwTxBuf_;
    std::vector<std::uint8_t> dwRxResp_;
    std::size_t dwRxIdx_ = 0;
    bool dwRfne_ = false;
    std::uint8_t dwRxHead_ = 0;

    static bool isPagedAddr(std::uint8_t addr) {
        return addr == 0x40u || addr == 0x42u || addr == 0x48u ||
               addr == 0x84u || addr == 0x90u;
    }

    std::uint8_t currentEcPage(std::uint8_t addr) const {
        if (!isPagedAddr(addr)) return 0u;
        const auto it = ecSmbPage.find(addr);
        return (it != ecSmbPage.end()) ? it->second : 0u;
    }

    std::uint8_t currentI2cPage(std::uint8_t addr) const {
        if (!isPagedAddr(addr)) return 0u;
        const auto it = i2cPage.find(addr);
        return (it != i2cPage.end()) ? it->second : 0u;
    }

    void triggerEcMailbox(std::uint8_t opcode) {
        const std::uint8_t addr = ecRam[ecKey(0, 0x02)];
        const std::uint8_t reg = ecRam[ecKey(0, 0x03)];
        const std::uint8_t len = ecRam[ecKey(0, 0x24)];
        const std::uint8_t mux = ecRam[ecKey(0, 0x28)];
        const std::uint8_t page = currentEcPage(addr);

        if (ecSmbStrictPresence && ecSmbPresent.count(addr) == 0u) {
            ecRam[ecKey(0, 0x01)] = 0x81u; // Done + error (Miss)
            return;
        }

        if (opcode == 0x07u) { // Read SMBus byte
            const auto it = ecSmbBytes.find(ecSmbKey(mux, addr, page, reg));
            const auto it0 = ecSmbBytes.find(ecSmbKey(mux, addr, 0u, reg));
            std::uint8_t val = 0;
            if (it != ecSmbBytes.end()) val = it->second;
            else if (it0 != ecSmbBytes.end()) val = it0->second;
            ecRam[ecKey(0, 0x04)] = val;
            ecRam[ecKey(0, 0x01)] = 0x80u;
            return;
        }
        if (opcode == 0x06u) { // Write SMBus byte
            const std::uint8_t val = ecRam[ecKey(0, 0x04)];
            if (reg == 0x00u && isPagedAddr(addr)) {
                ecSmbPage[addr] = val;
            } else {
                ecSmbBytes[ecSmbKey(mux, addr, page, reg)] = val;
            }
            ecRam[ecKey(0, 0x01)] = 0x80u;
            return;
        }
        if (opcode == 0x09u) { // Read SMBus word
            const auto it = ecSmbWords.find(ecSmbKey(0u, addr, page, reg));
            const std::uint16_t w = (it != ecSmbWords.end()) ? it->second : 0u;
            ecRam[ecKey(0, 0x04)] = static_cast<std::uint8_t>(w & 0xffu);
            ecRam[ecKey(0, 0x05)] = static_cast<std::uint8_t>((w >> 8) & 0xffu);
            ecRam[ecKey(0, 0x01)] = 0x80u;
            return;
        }
        if (opcode == 0x08u) { // Write SMBus word
            const std::uint16_t w = static_cast<std::uint16_t>(
                static_cast<unsigned>(ecRam[ecKey(0, 0x04)]) |
                (static_cast<unsigned>(ecRam[ecKey(0, 0x05)]) << 8));
            ecSmbWords[ecSmbKey(0u, addr, page, reg)] = w;
            ecRam[ecKey(0, 0x01)] = 0x80u;
            return;
        }
        if (opcode == 0x0Au) { // Write SMBus block (VRM192C 0xCD)
            if (reg == 0xCDu && len == 4u) {
                const std::uint8_t b0 = ecRam[ecKey(0, 0x04)];
                const std::uint8_t b1 = ecRam[ecKey(0, 0x05)];
                const std::uint8_t b2 = ecRam[ecKey(0, 0x06)];
                const std::uint8_t b3 = ecRam[ecKey(0, 0x07)];
                vrm192cCdWrites.push_back(std::array<std::uint8_t, 4>{{b0, b1, b2, b3}});
                if (b0 == 0x00u) {
                    vrm192cPendingSub = b1;
                } else if (b0 == 0x01u) {
                    const std::uint16_t w = static_cast<std::uint16_t>(
                        static_cast<unsigned>(b2) | (static_cast<unsigned>(b3) << 8));
                    vrm192cSubs[i2cKey(addr, page, b1)] = w;
                }
            }
            ecRam[ecKey(0, 0x01)] = 0x80u;
            return;
        }
        if (opcode == 0x0Bu) { // Read SMBus block (VRM192C 0xCD)
            if (reg == 0xCDu && len == 4u) {
                const auto it = vrm192cSubs.find(i2cKey(addr, page, vrm192cPendingSub));
                const std::uint16_t w = (it != vrm192cSubs.end()) ? it->second : 0u;
                ecRam[ecKey(0, 0x04)] = 0x00u;
                ecRam[ecKey(0, 0x05)] = vrm192cPendingSub;
                ecRam[ecKey(0, 0x06)] = static_cast<std::uint8_t>(w & 0xffu);
                ecRam[ecKey(0, 0x07)] = static_cast<std::uint8_t>((w >> 8) & 0xffu);
            }
            ecRam[ecKey(0, 0x01)] = 0x80u;
            return;
        }
        if (opcode == 0x30u) { // Write EC I2C (vrm3701 4-byte block)
            if (len == 4u) {
                const std::uint32_t d =
                    static_cast<std::uint32_t>(ecRam[ecKey(0, 0x04)]) |
                    (static_cast<std::uint32_t>(ecRam[ecKey(0, 0x05)]) << 8) |
                    (static_cast<std::uint32_t>(ecRam[ecKey(0, 0x06)]) << 16) |
                    (static_cast<std::uint32_t>(ecRam[ecKey(0, 0x07)]) << 24);
                ecSmbDwords[ecSmbKey(0u, addr, page, reg)] = d;
            }
            ecRam[ecKey(0, 0x01)] = 0x80u;
            return;
        }
        if (opcode == 0x31u) { // Read EC I2C
            if (len == 4u) {
                const auto it = ecSmbDwords.find(ecSmbKey(0u, addr, page, reg));
                const std::uint32_t d = (it != ecSmbDwords.end()) ? it->second : 0u;
                ecRam[ecKey(0, 0x04)] = static_cast<std::uint8_t>(d & 0xffu);
                ecRam[ecKey(0, 0x05)] = static_cast<std::uint8_t>((d >> 8) & 0xffu);
                ecRam[ecKey(0, 0x06)] = static_cast<std::uint8_t>((d >> 16) & 0xffu);
                ecRam[ecKey(0, 0x07)] = static_cast<std::uint8_t>((d >> 24) & 0xffu);
            }
            ecRam[ecKey(0, 0x01)] = 0x80u;
            return;
        }
        ecRam[ecKey(0, 0x01)] = 0x80u;
    }

    void handleIo(const Request &req, Reply &rep) {
        const std::uint16_t port = static_cast<std::uint16_t>(req.address);
        const std::uint8_t val = static_cast<std::uint8_t>(req.value & 0xffu);

        // EC command port 0x66
        if (port == 0x66u) {
            if (!req.write) {
                rep.value = ecObfReady_ ? 0x01u : 0x00u; // IBF=0, OBF=ecObfReady_
                return;
            }
            ecCmd_ = val;
            ecExpectOffset_ = (val == 0x80u || val == 0x81u);
            ecExpectValue_ = false;
            ecObfReady_ = false;
            return;
        }

        // EC data port 0x62
        if (port == 0x62u) {
            if (!req.write) {
                rep.value = ecObfByte_;
                ecObfReady_ = false;
                return;
            }
            if (ecExpectOffset_) {
                ecOffset_ = val;
                ecExpectOffset_ = false;
                if (ecCmd_ == 0x80u) {
                    const auto it = ecRam.find(ecKey(ecBank_, ecOffset_));
                    ecObfByte_ = (it != ecRam.end()) ? it->second : 0u;
                    ecObfReady_ = true;
                } else if (ecCmd_ == 0x81u) {
                    ecExpectValue_ = true;
                }
                return;
            }
            if (ecExpectValue_) {
                ecExpectValue_ = false;
                if (ecOffset_ == 0xffu) {
                    ecBank_ = val;
                } else {
                    ecRam[ecKey(ecBank_, ecOffset_)] = val;
                    if (ecBank_ == 0u && ecOffset_ == 0x00u) {
                        triggerEcMailbox(val);
                    }
                }
                return;
            }
            return;
        }

        // AMD FCH SMBus Port I/O window (0x0B00..0x0B0F)
        if (enableAmdFchSmb &&
            port >= amdFchIoBase && port < static_cast<std::uint16_t>(amdFchIoBase + 0x10u)) {
            ++amdFchSmbIoOps;
            const std::uint8_t reg = static_cast<std::uint8_t>(port - amdFchIoBase);
            if (!req.write) {
                switch (reg) {
                case 0x00u: rep.value = fchSts_; break;
                case 0x03u: rep.value = fchCmd_; break;
                case 0x04u: rep.value = fchSlva_; break;
                case 0x05u: rep.value = fchD0_; break;
                case 0x06u: rep.value = fchD1_; break;
                default: rep.value = 0u; break;
                }
                return;
            }
            switch (reg) {
            case 0x00u:
                fchSts_ = static_cast<std::uint8_t>(fchSts_ & ~val);
                break;
            case 0x02u: // HST_CNT
                if ((val & 0x40u) != 0u) {
                    const std::uint8_t addr = static_cast<std::uint8_t>(fchSlva_ & 0xfeu);
                    const bool isRead = (fchSlva_ & 0x01u) != 0u;
                    const std::uint8_t proto = static_cast<std::uint8_t>(val & 0x1cu);
                    if (amdFchPresent.count(addr) == 0u) {
                        fchSts_ = 0x04u; // DEV_ERR (Miss / -ENXIO)
                    } else if (proto == 0x04u) { // SMBus Send/Receive Byte (kFchSmbProtoByte = 1)
                        if (!isRead) {
                            amdFchSendByteLog.push_back(fchCmd_);
                        } else {
                            const auto it = amdFchBytes.find(mbKey(addr, fchCmd_));
                            fchD0_ = (it != amdFchBytes.end()) ? it->second : 0u;
                        }
                        fchSts_ = 0x02u;
                    } else if (proto == 0x08u) { // Byte Data
                        if (isRead) {
                            const auto it = amdFchBytes.find(mbKey(addr, fchCmd_));
                            fchD0_ = (it != amdFchBytes.end()) ? it->second : 0u;
                        } else {
                            amdFchBytes[mbKey(addr, fchCmd_)] = fchD0_;
                            if (captureDramLedRam && fchCmd_ == 0x01u && lastAmdFchDramRgbPtr == 0x0081u) {
                                amdFchDramRgbLedRamWrites.push_back(fchD0_);
                            }
                        }
                        fchSts_ = 0x02u;
                    } else if (proto == 0x0cu) { // Word Data
                        if (isRead) {
                            const auto it = amdFchWords.find(mbKey(addr, fchCmd_));
                            const std::uint16_t w = (it != amdFchWords.end()) ? it->second : 0u;
                            fchD0_ = static_cast<std::uint8_t>(w & 0xffu);
                            fchD1_ = static_cast<std::uint8_t>((w >> 8) & 0xffu);
                        } else {
                            const std::uint16_t w = static_cast<std::uint16_t>(
                                static_cast<unsigned>(fchD0_) | (static_cast<unsigned>(fchD1_) << 8));
                            amdFchWords[mbKey(addr, fchCmd_)] = w;
                            if (fchCmd_ == 0x00u) {
                                lastAmdFchDramRgbPtr = w;
                            }
                        }
                        fchSts_ = 0x02u;
                    } else {
                        fchSts_ = 0x02u;
                    }
                }
                break;
            case 0x03u: fchCmd_ = val; break;
            case 0x04u: fchSlva_ = val; break;
            case 0x05u: fchD0_ = val; break;
            case 0x06u: fchD1_ = val; break;
            default: break;
            }
            return;
        }

        // Intel PCH SMBus Port I/O window
        if (port >= smbusIoBase && port < static_cast<std::uint16_t>(smbusIoBase + 0x10u)) {
            ++intelMbSmbIoOps;
            const std::uint8_t reg = static_cast<std::uint8_t>(port - smbusIoBase);
            if (!req.write) {
                switch (reg) {
                case 0x00u: rep.value = smbSts_; break;
                case 0x03u: rep.value = smbCmd_; break;
                case 0x04u: rep.value = smbSlva_; break;
                case 0x05u: rep.value = smbD0_; break;
                case 0x06u: rep.value = smbD1_; break;
                default: rep.value = 0u; break;
                }
                return;
            }
            switch (reg) {
            case 0x00u:
                smbSts_ = static_cast<std::uint8_t>(smbSts_ & ~val);
                break;
            case 0x02u: // HST_CNT
                if ((val & 0x40u) != 0u) {
                    const std::uint8_t addr = static_cast<std::uint8_t>(smbSlva_ & 0xfeu);
                    const bool isRead = (smbSlva_ & 0x01u) != 0u;
                    const std::uint8_t proto = static_cast<std::uint8_t>(val & 0x1cu);
                    if (mbSmbPresent.count(addr) == 0u) {
                        smbSts_ = 0x04u; // DEV_ERR (Miss / -ENXIO)
                    } else if (proto == 0x08u) { // Byte Data
                        if (isRead) {
                            const auto it = mbSmbBytes.find(mbKey(addr, smbCmd_));
                            smbD0_ = (it != mbSmbBytes.end()) ? it->second : 0u;
                        } else {
                            mbSmbBytes[mbKey(addr, smbCmd_)] = smbD0_;
                            if (captureDramLedRam && smbCmd_ == 0x01u && lastDramRgbPtr == 0x0081u) {
                                dramRgbLedRamWrites.push_back(smbD0_);
                            }
                        }
                        smbSts_ = 0x02u; // INTR
                    } else if (proto == 0x0cu) { // Word Data
                        if (isRead) {
                            const auto it = mbSmbWords.find(mbKey(addr, smbCmd_));
                            const std::uint16_t w = (it != mbSmbWords.end()) ? it->second : 0u;
                            smbD0_ = static_cast<std::uint8_t>(w & 0xffu);
                            smbD1_ = static_cast<std::uint8_t>((w >> 8) & 0xffu);
                        } else {
                            const std::uint16_t w = static_cast<std::uint16_t>(
                                static_cast<unsigned>(smbD0_) | (static_cast<unsigned>(smbD1_) << 8));
                            mbSmbWords[mbKey(addr, smbCmd_)] = w;
                            if (smbCmd_ == 0x00u) {
                                lastDramRgbPtr = w;
                            }
                        }
                        smbSts_ = 0x02u;
                    } else {
                        smbSts_ = 0x02u;
                    }
                }
                break;
            case 0x03u: smbCmd_ = val; break;
            case 0x04u: smbSlva_ = val; break;
            case 0x05u: smbD0_ = val; break;
            case 0x06u: smbD1_ = val; break;
            default: break;
            }
            return;
        }

        rep.error = -ENODEV;
    }

    void handleMem(const Request &req, Reply &rep) {
        if (enableAmdFchSmb && !req.write && req.address == R8AmdFchSmbConfig::DefaultPmioBase) {
            rep.value = static_cast<std::uint64_t>(amdFchIoBase);
            return;
        }
        if (req.address < nvlMmioBase || req.address >= nvlMmioBase + 0x1000ULL) {
            rep.error = -EFAULT;
            return;
        }
        const std::uint64_t off = req.address - nvlMmioBase;
        if (!req.write) {
            switch (off) {
            case 0x00u: rep.value = dwCon_; break;
            case 0x04u: rep.value = dwTar_; break;
            case 0x10u:
                rep.value = dwRxHead_;
                dwRfne_ = false;
                break;
            case 0x34u: rep.value = 0x10u; break; // TX_EMPTY
            case 0x6cu: rep.value = dwEnable_; break;
            case 0x70u: rep.value = dwRfne_ ? 0x08u : 0x00u; break; // RFNE
            case 0x80u: rep.value = 0x00u; break; // TX_ABRT_SOURCE = 0
            case 0x9cu: rep.value = dwEnable_ & 1u; break;
            default: rep.value = 0u; break;
            }
            return;
        }

        const std::uint32_t v = static_cast<std::uint32_t>(req.value & 0xffffffffULL);
        switch (off) {
        case 0x00u: dwCon_ = v; break;
        case 0x04u: dwTar_ = v; break;
        case 0x6cu: dwEnable_ = v; break;
        case 0x10u: { // IC_DATA_CMD
            const std::uint8_t addr8 = static_cast<std::uint8_t>((dwTar_ & 0x3ffu) << 1);
            const std::uint8_t page = currentI2cPage(addr8);
            const bool isRead = (v & 0x100u) != 0u;
            const bool isStop = (v & 0x200u) != 0u;
            if (!isRead) {
                dwTxBuf_.push_back(static_cast<std::uint8_t>(v & 0xffu));
                dwRxResp_.clear();
                dwRxIdx_ = 0;
                if (isStop) {
                    if (dwTxBuf_.size() == 2u) {
                        if (dwTxBuf_[0] == 0x00u && isPagedAddr(addr8)) {
                            i2cPage[addr8] = dwTxBuf_[1];
                        } else {
                            i2cBytes[i2cKey(addr8, page, dwTxBuf_[0])] = dwTxBuf_[1];
                        }
                    } else if (dwTxBuf_.size() == 3u) {
                        const std::uint16_t w = static_cast<std::uint16_t>(
                            static_cast<unsigned>(dwTxBuf_[1]) |
                            (static_cast<unsigned>(dwTxBuf_[2]) << 8));
                        i2cWords[i2cKey(addr8, page, dwTxBuf_[0])] = w;
                    } else if (dwTxBuf_.size() == 5u) {
                        const std::uint32_t d =
                            static_cast<std::uint32_t>(dwTxBuf_[1]) |
                            (static_cast<std::uint32_t>(dwTxBuf_[2]) << 8) |
                            (static_cast<std::uint32_t>(dwTxBuf_[3]) << 16) |
                            (static_cast<std::uint32_t>(dwTxBuf_[4]) << 24);
                        i2cDwords[i2cKey(addr8, page, dwTxBuf_[0])] = d;
                    }
                    dwTxBuf_.clear();
                }
            } else {
                if (dwRxResp_.empty() && !dwTxBuf_.empty()) {
                    const std::uint8_t cmd = dwTxBuf_[0];
                    const auto itW = i2cWords.find(i2cKey(addr8, page, cmd));
                    const auto itB = i2cBytes.find(i2cKey(addr8, page, cmd));
                    if (itW != i2cWords.end()) {
                        dwRxResp_.push_back(static_cast<std::uint8_t>(itW->second & 0xffu));
                        dwRxResp_.push_back(static_cast<std::uint8_t>((itW->second >> 8) & 0xffu));
                    } else if (itB != i2cBytes.end()) {
                        dwRxResp_.push_back(itB->second);
                        dwRxResp_.push_back(0u);
                    } else {
                        dwRxResp_.push_back(0u);
                        dwRxResp_.push_back(0u);
                    }
                    dwRxIdx_ = 0;
                }
                dwRxHead_ = (dwRxIdx_ < dwRxResp_.size()) ? dwRxResp_[dwRxIdx_++] : 0u;
                dwRfne_ = true;
                if (isStop) {
                    dwTxBuf_.clear();
                    dwRxResp_.clear();
                    dwRxIdx_ = 0;
                }
            }
            break;
        }
        default: break;
        }
    }
};

struct BorrowedBackend final : public HardwareBackend {
    HardwareBackend &inner;
    explicit BorrowedBackend(HardwareBackend &b) : inner(b) {}
    Reply execute(const Request &r) override { return inner.execute(r); }
    CpuIdReply cpuid(unsigned c, std::uint32_t l, std::uint32_t s) override {
        return inner.cpuid(c, l, s);
    }
    Backend backend(Space s) const override { return inner.backend(s); }
};

std::string runCmdWithDmi(D01MockHardwareBackend &hw,
                          const std::vector<std::string> &args,
                          int expectedExit,
                          const std::string &dmiBoard,
                          unsigned *factoryCallsOut = nullptr) {
    unsigned calls = 0;
    std::ostringstream out;
    const int rc = runR9D01CommandWithDmiBoard(
        args, out,
        [&]() -> std::unique_ptr<HardwareBackend> {
            ++calls;
            return std::unique_ptr<HardwareBackend>(new BorrowedBackend(hw));
        },
        true, dmiBoard);
    if (factoryCallsOut) *factoryCallsOut = calls;
    if (rc != expectedExit) {
        std::cerr << "Command failed (dmi='" << dmiBoard << "'): "
                  << (args.empty() ? "<empty>" : args[0])
                  << " expected exit=" << expectedExit << " got=" << rc
                  << "\nOutput: " << out.str() << '\n';
    }
    assert(rc == expectedExit);
    return out.str();
}

std::string runCmd(D01MockHardwareBackend &hw,
                   const std::vector<std::string> &args,
                   int expectedExit,
                   unsigned *factoryCallsOut = nullptr) {
    unsigned calls = 0;
    std::ostringstream out;
    const int rc = runR9D01Command(args, out, [&]() -> std::unique_ptr<HardwareBackend> {
        ++calls;
        return std::unique_ptr<HardwareBackend>(new BorrowedBackend(hw));
    });
    if (factoryCallsOut) *factoryCallsOut = calls;
    if (rc != expectedExit) {
        std::cerr << "Command failed: " << (args.empty() ? "<empty>" : args[0])
                  << " expected exit=" << expectedExit << " got=" << rc
                  << "\nOutput: " << out.str() << '\n';
    }
    assert(rc == expectedExit);
    return out.str();
}

std::string makeTempPath(const std::string &name) {
    const char *tmpEnv = std::getenv("TMP");
    if (!tmpEnv || !tmpEnv[0]) tmpEnv = std::getenv("TEMP");
    if (!tmpEnv || !tmpEnv[0]) tmpEnv = std::getenv("TMPDIR");
    std::string base = (tmpEnv && tmpEnv[0]) ? std::string(tmpEnv) : std::string(".");
    if (!base.empty() && base.back() != '/' && base.back() != '\\') base += '/';
    return base + "octool_r9_d01_test_" + name;
}

void writeTextFile(const std::string &path, const std::string &content) {
    std::ofstream f(path.c_str(), std::ios::binary | std::ios::trunc);
    assert(static_cast<bool>(f));
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
    assert(static_cast<bool>(f));
}

// ---------------------------------------------------------------------------
// Test 1: Parity Catalog & Exported API Contract
// ---------------------------------------------------------------------------
void testCatalogAndApiContract() {
    const auto d01 = listR9ParityByDomain("D01");
    assert(d01.size() == 9u);
    const std::string help = r9D01HelpAppendix();
    for (std::size_t i = 0; i < d01.size(); ++i) {
        assert(isR9D01Command(d01[i]->cliCommand));
        assert(help.find(d01[i]->cliCommand) != std::string::npos);
    }
    assert(!isR9D01Command("r9-arc-monitor"));
    assert(!isR9D01Command("r9-flashec"));
    assert(!isR9D01Command(""));
}

// ---------------------------------------------------------------------------
// Test 2: Invalid Args -> Exit 2, ZERO Factory Calls
// ---------------------------------------------------------------------------
void testInvalidArgsZeroFactory() {
    D01MockHardwareBackend hw;
    const std::vector<std::vector<std::string>> badCases = {
        {"r9-gpt-mb"},
        {"r9-gpt-mb", "bogus"},
        {"r9-gpt-mb", "refresh", "--unknown"},
        {"r9-gpt-mb", "refresh", "--json", "--json"},
        {"r9-gpt-mb", "refresh", "extra_positional"},
        {"r9-gpt-mb", "apply-voltages", "--apply"},
        {"r9-gpt-mb", "apply-voltages", "--apply", "--vcore", "9999"},
        {"r9-gpt-mb", "apply-voltages", "--apply", "--vddio-a", "100"},
        {"r9-gpt-mb", "apply-ocp", "--apply", "--vcore-ocp", "-5"},
        {"r9-gpt-mb", "apply-vlimits", "--apply", "--vmin", "1200", "--vmax", "1000"},
        {"r9-nvl-mb3-i2c"},
        {"r9-nvl-mb3-i2c", "bogus"},
        {"r9-nvl-mb3-i2c", "refresh", "--mmio-base", "0x0"},
        {"r9-nvl-mb3-i2c", "apply-voltages", "--apply", "--vcore", "100"},
        {"r9-nvl-mb3-i2c", "apply-tuning", "--apply", "--vcore-ll", "9"},
        {"r9-nvl-mb3-i2c", "load-vro", "--apply"},
        {"r9-nvl-mb3-ecsmb", "refresh", "--mmio-base", "0x2000029b000"},
        {"r9-nvl-mb3-ecsmb", "apply-tuning", "--apply", "--vcore-offset", "999"},
        {"r9-mount-compass"},
        {"r9-mount-compass", "led-set"},
        {"r9-mount-compass", "poll", "--apply"},
        {"r9-force-sensor"},
        {"r9-force-sensor", "spec", "--edition", "invalid"},
        {"r9-force-sensor", "led-set", "--apply"},
        {"r9-force-sensor", "led-set", "--apply", "--mode", "9"},
        {"r9-dram-rgb"},
        {"r9-dram-rgb", "probe", "--bus", "bogus"},
        {"r9-dram-rgb", "probe", "--bus", "amd-fch-smb", "--smbus-mmio-base", "0xfe000000"},
        {"r9-dram-rgb", "probe", "--bus", "amd", "--smbus-mmio-base", "0xfe000000"},
        {"r9-dram-rgb", "apply", "--apply", "--r", "300"},
        {"r9-dram-rgb", "apply", "--apply", "--mode", "rainbow"},
        {"r9-dram-rgb", "dark", "--apply", "--slot", "99"},
        {"r9-am5-tuners"},
        {"r9-am5-tuners", "apply", "--apply"},
        {"r9-am5-tuners", "apply", "--apply", "--values", "1,2,3"},
        {"r9-am5-tuners", "apply", "--apply", "--d5-a-test", "200"},
        {"r9-tr5-vrm0"},
        {"r9-tr5-vrm0", "apply-rail", "--apply"},
        {"r9-tr5-vrm0", "apply-rail", "--apply", "--rail", "bad"},
        {"r9-tr5-vrm0", "apply-rail", "--apply", "--rail", "vcore"},
        {"r9-tr5-vrm0", "apply-rail", "--apply", "--rail", "vcore", "--vmin-mv", "1500", "--vmax-mv", "1200"},
        {"r9-tr5-vrm1", "apply-rail", "--apply", "--rail", "vsoc", "--freq-khz", "100"}
    };

    for (std::size_t i = 0; i < badCases.size(); ++i) {
        unsigned calls = 99;
        const std::string out = runCmd(hw, badCases[i], 2, &calls);
        assert(calls == 0u);
        assert(out.find("\"ok\":false") != std::string::npos);
        assert(out.find("\"error\":-22") != std::string::npos ||
               out.find("\"error\":-" + std::to_string(EINVAL)) != std::string::npos);
    }

    // Also verify invalid .vro file rejects BEFORE factory is called!
    const std::string badVro = makeTempPath("invalid.vro");
    writeTextFile(badVro, "1200,\n1100,\n"); // Only 2 rows (< 14)
    {
        unsigned calls = 99;
        const std::string out = runCmd(
            hw, {"r9-nvl-mb3-i2c", "load-vro", "--file", badVro, "--apply"}, 2, &calls);
        assert(calls == 0u);
        assert(out.find("14 rows") != std::string::npos);
    }
    std::remove(badVro.c_str());
}

// ---------------------------------------------------------------------------
// Test 3: Every Write Subcommand Blocked Without --apply (ZERO Factory Calls)
// ---------------------------------------------------------------------------
void testMissingApplyBlockedZeroFactory() {
    D01MockHardwareBackend hw;
    const std::string goodVro = makeTempPath("apply_gate.vro");
    writeTextFile(
        goodVro,
        "1200,\n1100,\n770,\n770,\n3,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n850,\n1250,\n");

    const std::vector<std::vector<std::string>> writeCases = {
        {"r9-gpt-mb", "apply-voltages", "--vcore", "1200"},
        {"r9-gpt-mb", "apply-ocp", "--vcore-ocp", "200"},
        {"r9-gpt-mb", "apply-vlimits", "--vmax", "1500"},
        {"r9-nvl-mb3-i2c", "apply-voltages", "--vcore", "1250"},
        {"r9-nvl-mb3-i2c", "apply-tuning", "--vcore-ll", "4"},
        {"r9-nvl-mb3-i2c", "load-vro", "--file", goodVro},
        {"r9-nvl-mb3-ecsmb", "apply-voltages", "--vcore", "1250"},
        {"r9-nvl-mb3-ecsmb", "apply-tuning", "--vcore-ocp", "300"},
        {"r9-nvl-mb3-ecsmb", "load-vro", "--file", goodVro},
        {"r9-force-sensor", "led-set", "--mode", "2"},
        {"r9-dram-rgb", "apply", "--r", "255", "--g", "0", "--b", "128"},
        {"r9-dram-rgb", "dark", "--slot", "all"},
        {"r9-am5-tuners", "apply", "--d5-a-test", "10"},
        {"r9-tr5-vrm0", "apply-rail", "--rail", "vcore", "--vmax-mv", "1400"},
        {"r9-tr5-vrm1", "apply-rail", "--rail", "vsoc", "--freq-khz", "500"}
    };

    for (std::size_t i = 0; i < writeCases.size(); ++i) {
        unsigned calls = 99;
        const std::string out = runCmd(hw, writeCases[i], 2, &calls);
        assert(calls == 0u);
        assert(out.find("--apply") != std::string::npos);
    }
    std::remove(goodVro.c_str());
}

// ---------------------------------------------------------------------------
// Test 4: Live End-to-End Tests Across ALL 9 Commands
// ---------------------------------------------------------------------------
void testLiveGptMb() {
    D01MockHardwareBackend hw;
    hw.ecSmbStrictPresence = true;
    hw.ecSmbPresent.insert(0x42u);
    hw.ecSmbPresent.insert(0x48u);
    hw.ecSmbPresent.insert(0x28u);

    // Seed vrm2825 @ 0x42
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x42, 0, 0x5f)] = 0x0200u;
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x42, 0, 0x21)] = 240u; // 1200 mV
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x42, 0, 0x76)] = 0x6400u; // 200 A
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x42, 0, 0x2b)] = 160u; // vmin 800 mV
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x42, 0, 0x24)] = 80u;  // vmax 1600 mV
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x42, 1, 0x5f)] = 0x0200u;
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x42, 1, 0x21)] = 220u; // 1100 mV
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x42, 1, 0x76)] = 0x5000u; // 80 A
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x42, 2, 0x5f)] = 0x0200u;
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x42, 2, 0x21)] = 230u; // 1150 mV
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x42, 2, 0x76)] = 0x5000u; // 40 A

    // Seed vrm2901 @ 0x48 (Strix Halo)
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x48, 0, 0x62)] = 0x5007u;
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x48, 0, 0x21)] = 171u; // 245+855 = 1100 mV
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x48, 1, 0x62)] = 0x5007u;
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x48, 1, 0x21)] = 171u;
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x48, 2, 0x21)] = 211u; // 1300 mV
    hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x48, 3, 0x21)] = 211u;

    // Seed EC aux 0x28: cmd 2 (+50 mV = 5), cmd 3 (-30 mV = 0x83), cmd 1 (1850 mV = 0x85)
    hw.ecSmbBytes[D01MockHardwareBackend::ecSmbKey(0, 0x28, 0, 0x02)] = 0x05u;
    hw.ecSmbBytes[D01MockHardwareBackend::ecSmbKey(0, 0x28, 0, 0x03)] = 0x83u;
    hw.ecSmbBytes[D01MockHardwareBackend::ecSmbKey(0, 0x28, 0, 0x01)] = 0x85u;

    unsigned calls = 0;
    const std::string probeOut = runCmd(hw, {"r9-gpt-mb", "probe"}, 0, &calls);
    assert(calls == 1u);
    assert(probeOut.find("\"status\":\"hit\"") != std::string::npos);
    assert(probeOut.find("\"present\":true") != std::string::npos);

    const std::string refOut = runCmd(hw, {"r9-gpt-mb", "refresh"}, 0);
    assert(refOut.find("\"vcore_mv\":1200") != std::string::npos);
    assert(refOut.find("\"vddio_a_mv\":1100") != std::string::npos);
    assert(refOut.find("\"dram_vdd_a_offset_mv\":50") != std::string::npos);
    assert(refOut.find("\"dram_vdd_b_offset_mv\":-30") != std::string::npos);
    assert(refOut.find("\"rail_1v8_mv\":1850") != std::string::npos);

    const std::string vOut = runCmd(
        hw,
        {"r9-gpt-mb", "apply-voltages", "--vcore", "1250", "--dram-vdd-a-offset", "-40", "--rail-1v8", "1900", "--apply"},
        0);
    assert(vOut.find("\"writes_attempted\":3") != std::string::npos);
    assert(vOut.find("\"vcore_mv\":1250") != std::string::npos);
    assert(vOut.find("\"dram_vdd_a_offset_mv\":-40") != std::string::npos);
    assert(vOut.find("\"rail_1v8_mv\":1900") != std::string::npos);

    const std::string ocpOut = runCmd(
        hw, {"r9-gpt-mb", "apply-ocp", "--vcore-ocp", "240", "--vsoc-ocp", "60", "--apply"}, 0);
    assert(ocpOut.find("\"vcore_ocp_a\":240") != std::string::npos);
    assert(ocpOut.find("\"vsoc_ocp_a\":60") != std::string::npos);

    const std::string limOut = runCmd(
        hw, {"r9-gpt-mb", "apply-vlimits", "--vmax", "1700", "--vmin", "750", "--apply"}, 0);
    assert(limOut.find("\"vmax_mv\":1700") != std::string::npos);
    assert(limOut.find("\"vmin_mv\":750") != std::string::npos);
}

void seedNvlMode3(D01MockHardwareBackend &hw) {
    // VRM3701 @ 0x40 on DW_apb_i2c
    hw.i2cWords[D01MockHardwareBackend::i2cKey(0x40, 0, 0xcf)] = 0x0800u; // manual vcore
    hw.i2cWords[D01MockHardwareBackend::i2cKey(0x40, 0, 0x21)] = 191u;    // 245+955 = 1200 mV
    hw.i2cWords[D01MockHardwareBackend::i2cKey(0x40, 1, 0xcf)] = 0x0800u;
    hw.i2cWords[D01MockHardwareBackend::i2cKey(0x40, 1, 0x21)] = 151u;    // 1000 mV
    hw.i2cWords[D01MockHardwareBackend::i2cKey(0x40, 2, 0xcf)] = 0x0800u;
    hw.i2cWords[D01MockHardwareBackend::i2cKey(0x40, 2, 0x21)] = 171u;    // 1100 mV
    hw.i2cWords[D01MockHardwareBackend::i2cKey(0x40, 0x51, 0x02)] = 0x0078u; // LL 3
    hw.i2cWords[D01MockHardwareBackend::i2cKey(0x40, 0x55, 0x02)] = 0x00d9u; // LL 3
    hw.i2cBytes[D01MockHardwareBackend::i2cKey(0x40, 0x52, 0x64)] = 50u;     // 200 A
    hw.i2cBytes[D01MockHardwareBackend::i2cKey(0x40, 0x56, 0x64)] = 25u;     // 100 A

    // Aux rails on PCH SMBus (0x20, 0x22, 0x2a)
    hw.mbSmbPresent.insert(0x20u);
    hw.mbSmbPresent.insert(0x22u);
    hw.mbSmbPresent.insert(0x2au);
    hw.mbSmbBytes[D01MockHardwareBackend::mbKey(0x20, 1)] = 0x83u; // VNNAON 770+30 = 800
    hw.mbSmbBytes[D01MockHardwareBackend::mbKey(0x20, 2)] = 0x85u; // VCCIO 1250+50 = 1300
    hw.mbSmbBytes[D01MockHardwareBackend::mbKey(0x20, 3)] = 0x05u; // MC Volt 1100+50 = 1150
    hw.mbSmbBytes[D01MockHardwareBackend::mbKey(0x22, 1)] = 0x00u; // 1800
    hw.mbSmbBytes[D01MockHardwareBackend::mbKey(0x22, 2)] = 0x00u; // 1800
    hw.mbSmbBytes[D01MockHardwareBackend::mbKey(0x22, 3)] = 0x00u; // 1800
    hw.mbSmbBytes[D01MockHardwareBackend::mbKey(0x2a, 1)] = 0x00u; // 850
    hw.mbSmbBytes[D01MockHardwareBackend::mbKey(0x2a, 2)] = 0x00u; // 1800
    hw.mbSmbBytes[D01MockHardwareBackend::mbKey(0x2a, 3)] = 0x00u; // 1250
}

void testLiveNvlMb3I2cAndEcSmb() {
    // Mode 3 (NVL I2C + PCH SMBus) with custom --mmio-base
    {
        D01MockHardwareBackend hw;
        hw.nvlMmioBase = 0x0000020000300000ULL;
        seedNvlMode3(hw);

        const std::string ref = runCmd(
            hw, {"r9-nvl-mb3-i2c", "refresh", "--mmio-base", "0x20000300000"}, 0);
        assert(ref.find("\"mode\":3") != std::string::npos);
        assert(ref.find("\"vcore_mv\":1200") != std::string::npos);
        assert(ref.find("\"vccsa_mv\":1100") != std::string::npos);
        assert(ref.find("\"vcore_ll\":3") != std::string::npos);
        assert(hw.memOps > 0u && hw.ioOps > 0u);

        const std::string appV = runCmd(
            hw,
            {"r9-nvl-mb3-i2c", "apply-voltages", "--mmio-base", "0x20000300000",
             "--vcore", "1260", "--vnnaon", "820", "--apply"},
            0);
        assert(appV.find("\"vcore_mv\":1260") != std::string::npos);
        assert(appV.find("\"writes_attempted\":2") != std::string::npos);

        const std::string appT = runCmd(
            hw,
            {"r9-nvl-mb3-i2c", "apply-tuning", "--mmio-base", "0x20000300000",
             "--vcore-ll", "5", "--vcore-ocp", "320", "--apply"},
            0);
        assert(appT.find("\"vcore_ll\":5") != std::string::npos);
        assert(appT.find("\"vcore_ocp_a\":320") != std::string::npos);

        // Save .vro profile to file, then mutate & reload .vro back!
        const std::string vroPath = makeTempPath("mode3_roundtrip.vro");
        const std::string saveOut = runCmd(
            hw,
            {"r9-nvl-mb3-i2c", "save-vro", "--mmio-base", "0x20000300000", "--file", vroPath},
            0);
        assert(saveOut.find("\"row_count\":14") != std::string::npos);

        // Mutate vcore to 1300 then reload saved 1260 .vro
        runCmd(hw, {"r9-nvl-mb3-i2c", "apply-voltages", "--mmio-base", "0x20000300000",
                    "--vcore", "1300", "--apply"}, 0);
        const std::string loadOut = runCmd(
            hw,
            {"r9-nvl-mb3-i2c", "load-vro", "--mmio-base", "0x20000300000", "--file", vroPath, "--apply"},
            0);
        assert(loadOut.find("\"vcore_mv\":1260") != std::string::npos);
        assert(loadOut.find("\"vcore_ll\":5") != std::string::npos);
        std::remove(vroPath.c_str());
    }

    // Mode 0 (EC-SMBus)
    {
        D01MockHardwareBackend hw;
        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x40, 0, 0xcf)] = 0x0800u;
        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x40, 0, 0x21)] = 201u; // 1250 mV
        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x40, 1, 0xcf)] = 0x0800u;
        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x40, 1, 0x21)] = 161u; // 1050 mV
        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x40, 2, 0xcf)] = 0x0800u;
        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x40, 2, 0x21)] = 171u; // 1100 mV
        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x40, 0x51, 0x02)] = 0x0060u; // LL 4
        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x40, 0x55, 0x02)] = 0x00bau; // LL 4
        hw.ecSmbBytes[D01MockHardwareBackend::ecSmbKey(0, 0x40, 0x52, 0x64)] = 60u; // 240 A
        hw.ecSmbBytes[D01MockHardwareBackend::ecSmbKey(0, 0x40, 0x56, 0x64)] = 30u; // 120 A

        const std::string ref = runCmd(hw, {"r9-nvl-mb3-ecsmb", "refresh"}, 0);
        assert(ref.find("\"mode\":0") != std::string::npos);
        assert(ref.find("\"vcore_mv\":1250") != std::string::npos);
        assert(hw.memOps == 0u); // Mode 0 never touches DW_apb_i2c MMIO!

        const std::string appV = runCmd(
            hw, {"r9-nvl-mb3-ecsmb", "apply-voltages", "--vcore", "1280", "--apply"}, 0);
        assert(appV.find("\"vcore_mv\":1280") != std::string::npos);

        const std::string appT = runCmd(
            hw, {"r9-nvl-mb3-ecsmb", "apply-tuning", "--vccsa-ll", "2", "--apply"}, 0);
        assert(appT.find("\"vccsa_ll\":2") != std::string::npos);

        const std::string saveOut = runCmd(hw, {"r9-nvl-mb3-ecsmb", "save-vro"}, 0);
        assert(saveOut.find("\"vro_csv\":\"1280,") != std::string::npos);
    }
}

void testLiveMountCompassAndForceSensor() {
    D01MockHardwareBackend hw;
    // Offline specs (zero factory calls!)
    {
        unsigned calls = 99;
        const std::string mcSpec = runCmd(
            hw, {"r9-mount-compass", "spec", "--baseboard", "ROG MAXIMUS Z990 APEX"}, 0, &calls);
        assert(calls == 0u);
        assert(mcSpec.find("\"zone_count\":8") != std::string::npos);
        assert(mcSpec.find("\"menu_visible\":true") != std::string::npos);
        assert(mcSpec.find("\"supports_led_mode\":false") != std::string::npos);

        calls = 99;
        const std::string fsSpec = runCmd(
            hw, {"r9-force-sensor", "spec", "--baseboard", "EDITION 20"}, 0, &calls);
        assert(calls == 0u);
        assert(fsSpec.find("\"zone_count\":4") != std::string::npos);
        assert(fsSpec.find("\"supports_led_mode\":true") != std::string::npos);
        assert(fsSpec.find("\"menu_visible\":true") != std::string::npos);
    }

    // Live Mount Compass 8-zone EC bank 2 (0x0b..0x12) with empty DMI (mock isolation on Linux CI)
    for (std::uint8_t i = 0; i < 8u; ++i) {
        hw.ecRam[D01MockHardwareBackend::ecKey(2, static_cast<std::uint8_t>(0x0bu + i))] =
            static_cast<std::uint8_t>(20u + i * 10u);
    }
    const std::string mcPoll = runCmdWithDmi(hw, {"r9-mount-compass", "poll"}, 0, "");
    assert(mcPoll.find("\"Inner_NW\"") != std::string::npos);
    assert(mcPoll.find("\"Outer_SE\"") != std::string::npos);
    assert(mcPoll.find("\"display_percent\":90") != std::string::npos);

    // BUG-12 ELF parity checks (warmthColor cvttsd2si & lighter(108))
    assert((r8PressureWarmthBaseColor(37, true) == R8RgbColor{57, 163, 230}));
    assert((r8PressureWarmthBaseColor(87, true) == R8RgbColor{247, 74, 79}));
    const R8ForceSensorRgb fsBlue = r8ForceSensorWarmthColor(R8ForceSensorProtocol::Nvl8ZoneEcPage2, 0);
    assert(fsBlue.r == 20 && fsBlue.g == 20 && fsBlue.b == 255);

    // Live Force Sensor 4-zone EC bank 3 (0x00/01, 0x02/03, 0x0c/0d, 0x26/27) + LED EC[1,0xa0]
    // raw16 = 800 -> 800 * 3225 = 2580000 uV -> 2580 mV
    const std::uint8_t msbOffsets[4] = {0x00u, 0x02u, 0x0cu, 0x26u};
    for (std::size_t i = 0; i < 4u; ++i) {
        const std::uint16_t raw = static_cast<std::uint16_t>(800u + i * 20u);
        hw.ecRam[D01MockHardwareBackend::ecKey(3, msbOffsets[i])] =
            static_cast<std::uint8_t>((raw >> 8) & 0xffu);
        hw.ecRam[D01MockHardwareBackend::ecKey(3, static_cast<std::uint8_t>(msbOffsets[i] + 1u))] =
            static_cast<std::uint8_t>(raw & 0xffu);
    }
    hw.ecRam[D01MockHardwareBackend::ecKey(1, 0xa0u)] = 1u; // Blinking

    const std::string fsPoll = runCmdWithDmi(hw, {"r9-force-sensor", "poll"}, 0, "");
    assert(fsPoll.find("\"NW\"") != std::string::npos);
    assert(fsPoll.find("\"led_mode\":1") != std::string::npos);

    const std::string ledGet = runCmdWithDmi(hw, {"r9-force-sensor", "led-get"}, 0, "");
    assert(ledGet.find("\"led_mode\":1") != std::string::npos);
    assert(ledGet.find("Blinking") != std::string::npos);

    const std::string ledSet = runCmdWithDmi(
        hw, {"r9-force-sensor", "led-set", "--mode", "brightness", "--apply"}, 0, "");
    assert(ledSet.find("\"readback_mode\":2") != std::string::npos);
    assert(hw.ecRam[D01MockHardwareBackend::ecKey(1, 0xa0u)] == 2u);

    // Reject LED write on linux-r8 with -EOPNOTSUPP and ZERO factory calls
    unsigned calls = 99;
    const std::string noLed = runCmd(
        hw, {"r9-force-sensor", "led-set", "--edition", "linux-r8", "--mode", "1", "--apply"},
        3, &calls);
    assert(calls == 0u);
    assert(noLed.find("\"ok\":false") != std::string::npos);
}

void testLiveDramRgb() {
    D01MockHardwareBackend hw;
    // Two DIMM slots on PCH SMBus: SPD 0xA0 -> RGB 0xE0, SPD 0xA4 -> RGB 0xE4
    hw.mbSmbPresent.insert(0xA0u);
    hw.mbSmbPresent.insert(0xE0u);
    hw.mbSmbPresent.insert(0xA4u);
    hw.mbSmbPresent.insert(0xE4u);

    const std::string probeOut = runCmd(hw, {"r9-dram-rgb", "probe"}, 0);
    assert(probeOut.find("\"boundary\":\"ok\"") != std::string::npos);
    assert(probeOut.find("\"slot_count\":2") != std::string::npos);
    assert(probeOut.find("\"rgb_addr\":\"0xe0\"") != std::string::npos);
    assert(probeOut.find("\"rgb_addr\":\"0xe4\"") != std::string::npos);

    hw.captureDramLedRam = true;
    hw.dramRgbLedRamWrites.clear();
    const std::string appOut = runCmd(
        hw,
        {"r9-dram-rgb", "apply", "--slot", "0", "--mode", "static",
         "--r", "17", "--g", "34", "--b", "51", "--apply"},
        0);
    assert(appOut.find("\"rbg_wire_led0\":\"113322\"") != std::string::npos);
    // clearLedRamAndEnableDirectMode writes 24 zeroes, then writeLedRamRbg writes 24 bytes (R,B,G)
    assert(hw.dramRgbLedRamWrites.size() == 48u);
    assert(hw.dramRgbLedRamWrites[24] == 0x11u);
    assert(hw.dramRgbLedRamWrites[25] == 0x33u); // B before G!
    assert(hw.dramRgbLedRamWrites[26] == 0x22u);

    const std::string animOut = runCmd(
        hw,
        {"r9-dram-rgb", "apply", "--slot", "all", "--mode", "static-pulsate",
         "--r", "200", "--g", "100", "--b", "50", "--steps", "2", "--apply"},
        0);
    assert(animOut.find("\"steps_executed\":2") != std::string::npos);
    assert(animOut.find("\"animation_active\":true") != std::string::npos);

    // BUG-11 ELF parity (DRAM_RGB::set_dark): 24 zeros BEFORE 0x2080 AND 24 zeros AFTER 0x2080 (48/slot)
    hw.dramRgbLedRamWrites.clear();
    const std::string darkOut = runCmd(hw, {"r9-dram-rgb", "dark", "--slot", "all", "--apply"}, 0);
    assert(darkOut.find("\"mode\":\"dark\"") != std::string::npos);
    assert(darkOut.find("\"synch\":true") != std::string::npos);
    assert(hw.dramRgbLedRamWrites.size() == 96u); // 2 slots * (24 + 24)
    for (std::size_t i = 0; i < hw.dramRgbLedRamWrites.size(); ++i) {
        assert(hw.dramRgbLedRamWrites[i] == 0x00u);
    }
}

void testLiveDramRgbAm5Routing() {
    // 1. AMD AM5 Granite Ridge (1022:14d8) + FCH SMBus (1022:790b @ 0x0B00):
    //    default --bus auto MUST route to amd-fch-smb with ZERO touches to Intel 0xefa0!
    {
        D01MockHardwareBackend hw;
        hw.enablePciMock = true;
        hw.pciHostId = 0x14d81022u;
        hw.pciFchSmbId = 0x790b1022u;
        hw.enableAmdFchSmb = true;
        hw.amdFchIoBase = 0x0b00u;
        // 2-DIMM AM5 X870E layout: SPD 0xA2 -> RGB 0xE2, SPD 0xA6 -> RGB 0xE6
        hw.amdFchPresent.insert(0xA2u);
        hw.amdFchPresent.insert(0xE2u);
        hw.amdFchPresent.insert(0xA6u);
        hw.amdFchPresent.insert(0xE6u);

        const std::string probeOut = runCmd(hw, {"r9-dram-rgb", "probe", "--json"}, 0);
        assert(probeOut.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
        assert(probeOut.find("\"requested_bus\":\"auto\"") != std::string::npos);
        assert(probeOut.find("\"slot_count\":2") != std::string::npos);
        assert(probeOut.find("\"rgb_addr\":\"0xe2\"") != std::string::npos);
        assert(probeOut.find("\"rgb_addr\":\"0xe6\"") != std::string::npos);
        assert(hw.intelMbSmbIoOps == 0u); // STRICT: zero 0xefa0 touches on AMD!
        assert(hw.amdFchSmbIoOps > 0u);
        // Verified real SMBus Send Byte 0x81 during probe
        assert(!hw.amdFchSendByteLog.empty() && hw.amdFchSendByteLog.front() == 0x81u);

        hw.captureDramLedRam = true;
        hw.amdFchDramRgbLedRamWrites.clear();
        hw.amdFchSendByteLog.clear();
        const std::string appOut = runCmd(
            hw,
            {"r9-dram-rgb", "apply", "--slot", "0", "--mode", "static",
             "--r", "17", "--g", "34", "--b", "51", "--apply"},
            0);
        assert(appOut.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
        assert(appOut.find("\"rbg_wire_led0\":\"113322\"") != std::string::npos);
        assert(hw.intelMbSmbIoOps == 0u);
        assert(hw.amdFchDramRgbLedRamWrites.size() == 48u);
        assert(hw.amdFchDramRgbLedRamWrites[24] == 0x11u);
        assert(hw.amdFchDramRgbLedRamWrites[25] == 0x33u); // R, B, G wire order
        assert(hw.amdFchDramRgbLedRamWrites[26] == 0x22u);
        // Verify 0x80 preamble Send Byte on AMD FCH
        bool sawPreamble80 = false;
        for (std::size_t i = 0; i < hw.amdFchSendByteLog.size(); ++i) {
            if (hw.amdFchSendByteLog[i] == 0x80u) sawPreamble80 = true;
        }
        assert(sawPreamble80);

        // Explicit --bus amd and --bus amd-fch-smb
        const std::string amdOut = runCmd(hw, {"r9-dram-rgb", "probe", "--bus", "amd"}, 0);
        assert(amdOut.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
        assert(hw.intelMbSmbIoOps == 0u);

        const std::string fchOut = runCmd(hw, {"r9-dram-rgb", "probe", "--bus", "amd-fch-smb"}, 0);
        assert(fchOut.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
        assert(hw.intelMbSmbIoOps == 0u);

        // --bus auto --smbus-mmio-base on AMD host rejected cleanly with zero 0xefa0 touches
        const std::string mmioErr = runCmd(
            hw, {"r9-dram-rgb", "probe", "--bus", "auto", "--smbus-mmio-base", "0xfe000000"}, 3);
        assert(mmioErr.find("Port I/O only") != std::string::npos);
        assert(hw.intelMbSmbIoOps == 0u);

        // Explicit --bus mbsmb still honors backward-compatible explicit Intel SMBus request
        hw.mbSmbPresent.insert(0xA0u);
        hw.mbSmbPresent.insert(0xE0u);
        const std::string explicitIntel = runCmd(hw, {"r9-dram-rgb", "probe", "--bus", "mbsmb"}, 0);
        assert(explicitIntel.find("\"bus\":\"mbsmb\"") != std::string::npos);
        assert(explicitIntel.find("\"rgb_addr\":\"0xe0\"") != std::string::npos);
        assert(hw.intelMbSmbIoOps > 0u);
    }

    // 2. AMD host with missing FCH controller (0:20.0 absent): MUST fail -ENODEV, NEVER touch 0xefa0!
    {
        D01MockHardwareBackend hw;
        hw.enablePciMock = true;
        hw.pciHostId = 0x14d81022u;
        hw.pciFchSmbId = 0xffffffffu;
        hw.enableAmdFchSmb = false;
        const std::string errOut = runCmd(hw, {"r9-dram-rgb", "probe"}, 3);
        assert(errOut.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
        assert(hw.intelMbSmbIoOps == 0u);
    }

    // 3. Intel host (8086:a700): default --bus auto stays on Intel mbSmb (0xefa0),
    //    while explicit --bus amd-fch-smb fails -ENODEV without touching 0xefa0!
    {
        D01MockHardwareBackend hw;
        hw.enablePciMock = true;
        hw.pciHostId = 0xa7008086u;
        hw.pciFchSmbId = 0xffffffffu;
        hw.mbSmbPresent.insert(0xA0u);
        hw.mbSmbPresent.insert(0xE0u);

        const std::string noAmd = runCmd(hw, {"r9-dram-rgb", "probe", "--bus", "amd-fch-smb"}, 3);
        assert(noAmd.find("not detected") != std::string::npos);
        assert(hw.intelMbSmbIoOps == 0u);

        const std::string intelAuto = runCmd(hw, {"r9-dram-rgb", "probe"}, 0);
        assert(intelAuto.find("\"bus\":\"mbsmb\"") != std::string::npos);
        assert(intelAuto.find("\"rgb_addr\":\"0xe0\"") != std::string::npos);
        assert(hw.intelMbSmbIoOps > 0u);
        assert(hw.amdFchSmbIoOps == 0u);
    }
}

void testLiveAm5Tuners() {
    D01MockHardwareBackend hw;
    // Offline meta (zero factory calls!)
    {
        unsigned calls = 99;
        const std::string metaOut = runCmd(hw, {"r9-am5-tuners", "meta"}, 0, &calls);
        assert(calls == 0u);
        assert(metaOut.find("\"field_count\":11") != std::string::npos);
        assert(metaOut.find("\"flag_count\":11") != std::string::npos);
        assert(metaOut.find("\"D5_A_TEST\"") != std::string::npos);
        assert(metaOut.find("\"Raise RComp\"") != std::string::npos);
    }

    // Seed unmuxed (mux=0) and muxed (mux=1) EC-SMBus registers
    hw.ecSmbBytes[D01MockHardwareBackend::ecSmbKey(0, 0x28, 0, 0x01)] = 0x8Au; // +10
    hw.ecSmbBytes[D01MockHardwareBackend::ecSmbKey(1, 0x28, 0, 0x01)] = 0x05u; // -5
    hw.ecRam[D01MockHardwareBackend::ecKey(2, 0x5cu)] = 0x02u; // P_25_TEST_EN=true
    hw.ecRam[D01MockHardwareBackend::ecKey(2, 0x5du)] = 0x10u; // bit4=1 => Raise RComp=false (inverted)

    const std::string refOut = runCmd(hw, {"r9-am5-tuners", "refresh"}, 0);
    assert(refOut.find("\"mux_restored\":true") != std::string::npos);
    assert(refOut.find("\"raw_reg_5c\":\"0x02\"") != std::string::npos);
    assert(hw.ecRam[D01MockHardwareBackend::ecKey(0, 0x28)] == 0x00u);

    const std::string appOut = runCmd(
        hw,
        {"r9-am5-tuners", "apply", "--d5-a-test", "25", "--p25-test", "-12",
         "--p25-test-en", "true", "--raise-rcomp", "true", "--apply"},
        0);
    assert(appOut.find("\"write_attempted\":true") != std::string::npos);
    assert(appOut.find("\"mux_restored\":true") != std::string::npos);
    assert(hw.ecRam[D01MockHardwareBackend::ecKey(2, 0x58)] == 0xfeu);
    assert(hw.ecRam[D01MockHardwareBackend::ecKey(2, 0x59)] == 0x18u);
    assert((hw.ecRam[D01MockHardwareBackend::ecKey(2, 0x5d)] & 0x10u) == 0u); // inverted bit cleared
    assert(hw.ecSmbBytes[D01MockHardwareBackend::ecSmbKey(0, 0x28, 0, 0x01)] == 0x99u); // +25
    assert(hw.ecSmbBytes[D01MockHardwareBackend::ecSmbKey(1, 0x28, 0, 0x01)] == 0x0cu); // -12
}

void seedTr5Vrm(D01MockHardwareBackend &hw, std::uint8_t addr) {
    hw.ecSmbBytes[D01MockHardwareBackend::ecSmbKey(0, addr, 0, 0x20)] = 0x17u; // exponent -9
    for (std::uint8_t page = 0; page < 2u; ++page) {
        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, addr, page, 0x2b)] =
            r8Vrm192cEncodeLinear16Mv(700, -9);
        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, addr, page, 0x24)] =
            r8Vrm192cEncodeLinear16Mv(1300, -9);
        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, addr, page, 0x33)] =
            r8Vrm192cEncodeFrequencyKhz(350);
        hw.vrm192cSubs[D01MockHardwareBackend::i2cKey(addr, page, 0x07)] =
            r8Vrm192cEncodeGamerLl(1.0);
        hw.vrm192cSubs[D01MockHardwareBackend::i2cKey(addr, page, 0x01)] = 0u;
        hw.vrm192cSubs[D01MockHardwareBackend::i2cKey(addr, page, 0x02)] = 0u;
        hw.vrm192cSubs[D01MockHardwareBackend::i2cKey(addr, page, 0x05)] = 0x23u;
    }
}

void testLiveTr5Vrm0AndVrm1() {
    D01MockHardwareBackend hw;
    seedTr5Vrm(hw, 0x84u);
    seedTr5Vrm(hw, 0x90u);

    const std::string init0 = runCmd(hw, {"r9-tr5-vrm0", "init"}, 0);
    assert(init0.find("\"address\":\"0x84\"") != std::string::npos);
    assert(init0.find("\"calibrated\":true") != std::string::npos);
    assert(init0.find("\"vout_exponent\":-9") != std::string::npos);
    assert(init0.find("\"frequency_khz\":350") != std::string::npos);

    hw.vrm192cCdWrites.clear();
    const std::string ref0 = runCmd(hw, {"r9-tr5-vrm0", "refresh"}, 0);
    assert(ref0.find("\"address\":\"0x84\"") != std::string::npos);
    // BUG-10 ELF parity (vrm192c): every MFR sub-block read emits trailing {0,0,0,0} flush to 0xCD!
    assert(hw.vrm192cCdWrites.size() == 16u);
    for (std::size_t i = 0; i < 8u; ++i) {
        assert(hw.vrm192cCdWrites[i * 2][0] == 0x00u && hw.vrm192cCdWrites[i * 2][1] != 0x00u);
        assert(hw.vrm192cCdWrites[i * 2 + 1][0] == 0x00u &&
               hw.vrm192cCdWrites[i * 2 + 1][1] == 0x00u &&
               hw.vrm192cCdWrites[i * 2 + 1][2] == 0x00u &&
               hw.vrm192cCdWrites[i * 2 + 1][3] == 0x00u);
    }

    const std::string app0 = runCmd(
        hw,
        {"r9-tr5-vrm0", "apply-rail", "--rail", "vcore",
         "--vmin-mv", "800", "--vmax-mv", "1450", "--gamer-ll", "1.5",
         "--iout-scale", "1", "--temp-scale", "1", "--slew-up", "4",
         "--slew-down", "2", "--freq-khz", "500", "--apply"},
        0);
    assert(app0.find("\"readback_verified\":true") != std::string::npos);
    assert(app0.find("\"frequency_khz\":500") != std::string::npos);
    assert(app0.find("\"iout_scale\":\"75%\"") != std::string::npos);

    // VCore1 @ 0x90 remains independent
    const std::string init1 = runCmd(hw, {"r9-tr5-vrm1", "init"}, 0);
    assert(init1.find("\"address\":\"0x90\"") != std::string::npos);
    assert(init1.find("\"frequency_khz\":350") != std::string::npos);

    const std::string app1 = runCmd(
        hw,
        {"r9-tr5-vrm1", "apply-rail", "--rail", "vsoc", "--freq-khz", "600", "--apply"},
        0);
    assert(app1.find("\"address\":\"0x90\"") != std::string::npos);
    assert(app1.find("\"rail\":\"vsoc\"") != std::string::npos);
    assert(app1.find("\"frequency_khz\":600") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Test 5: Offline --capture Replay (ZERO Factory Calls)
// ---------------------------------------------------------------------------
void testOfflineCapturesZeroFactory() {
    D01MockHardwareBackend hw;

    const std::string gptCap = makeTempPath("gpt_cap.json");
    writeTextFile(
        gptCap,
        "{\"schema\":1,\"board\":\"gpt\",\"pci_vendor\":4130,\"action\":\"gpt-mb-refresh\",\"inputs\":{"
        "\"strix_halo\":true,\"policy\":\"safe\","
        "\"vrm2825\":{\"p0_5f\":512,\"p0_21\":240,\"p0_76\":25600,\"p0_2b\":160,\"p0_24\":80,"
        "\"p1_5f\":512,\"p1_21\":220,\"p1_76\":20480,\"p2_5f\":512,\"p2_21\":230,\"p2_76\":20480},"
        "\"vrm2901\":{\"p0_62\":20487,\"p0_21\":171,\"p1_62\":20487,\"p1_21\":171,\"p2_21\":211,\"p3_21\":211},"
        "\"ec_0x28\":{\"cmd_01\":133,\"cmd_02\":5,\"cmd_03\":131}}}\n");

    const std::string nvlCap = makeTempPath("nvl_cap.json");
    writeTextFile(
        nvlCap,
        "{\"schema\":1,\"board\":\"nvl\",\"pci_vendor\":32902,\"action\":\"nvl-mb3-refresh\",\"inputs\":{"
        "\"mode\":3,\"policy\":\"safe\","
        "\"vrm3701\":{\"p0_cf\":2048,\"p0_21\":191,\"p1_cf\":2048,\"p1_21\":151,"
        "\"p2_cf\":2048,\"p2_21\":171,\"p51_02\":120,\"p55_02\":217,\"p52_64\":50,\"p56_64\":25},"
        "\"aux\":{\"0x20_1\":131,\"0x20_2\":133,\"0x20_3\":5,\"0x22_1\":0,\"0x22_2\":0,"
        "\"0x22_3\":0,\"0x2a_1\":0,\"0x2a_2\":0,\"0x2a_3\":0}}}\n");

    const std::string mcCap = makeTempPath("mc_cap.json");
    writeTextFile(
        mcCap,
        "{\"schema\":1,\"board\":\"global\",\"pci_vendor\":32902,\"action\":\"nvl-pressure-chart\",\"inputs\":{"
        "\"ec_bank2_0x0b_0x12\":[10,20,30,40,50,60,70,80]}}\n");

    const std::string fsCap = makeTempPath("fs_cap.json");
    writeTextFile(
        fsCap,
        "{\"schema\":1,\"board\":\"global\",\"pci_vendor\":32902,\"action\":\"force-sensor-legacy-poll\",\"inputs\":{"
        "\"raw_adc16\":[800,820,840,860]}}\n");

    const std::string rgbCap = makeTempPath("rgb_cap.json");
    writeTextFile(
        rgbCap,
        "{\"schema\":1,\"board\":\"global\",\"pci_vendor\":32902,\"action\":\"dram-rgb-probe\",\"inputs\":{"
        "\"spd_hits\":[160,164]}}\n");

    const std::string tunersCap = makeTempPath("tuners_cap.json");
    writeTextFile(
        tunersCap,
        "{\"schema\":1,\"board\":\"trx50\",\"pci_vendor\":4130,\"dmi_product\":\"Pro WS TRX50-SAGE WIFI\","
        "\"action\":\"am5-tuners-refresh\",\"inputs\":{"
        "\"raw_fields\":[138,0,0,0,0,0,0,0,5,0,0],\"ec2_5c\":2,\"ec2_5d\":16}}\n");

    const std::string vrmCap = makeTempPath("vrm_cap.json");
    writeTextFile(
        vrmCap,
        "{\"schema\":1,\"board\":\"trx50\",\"pci_vendor\":4130,\"dmi_product\":\"Pro WS TRX50-SAGE WIFI\","
        "\"action\":\"am5-vrm-refresh\",\"inputs\":{"
        "\"address\":132,\"vout_mode\":23,"
        "\"vcore\":{\"vmin_raw\":358,\"vmax_raw\":665,\"freq_raw\":2223,\"gamer_ll_raw\":51,\"iout_scale\":0,\"temp_scale\":0,\"slew_raw\":35},"
        "\"vsoc\":{\"vmin_raw\":358,\"vmax_raw\":665,\"freq_raw\":2223,\"gamer_ll_raw\":51,\"iout_scale\":0,\"temp_scale\":0,\"slew_raw\":35}}}\n");

    unsigned calls = 99;
    const std::string outGpt = runCmd(hw, {"r9-gpt-mb", "refresh", "--capture", gptCap}, 0, &calls);
    assert(calls == 0u);
    assert(outGpt.find("\"offline\":true") != std::string::npos);
    assert(outGpt.find("\"hardware_accessed\":false") != std::string::npos);
    assert(outGpt.find("\"action\":\"gpt-mb-refresh\"") != std::string::npos);

    calls = 99;
    const std::string outNvl = runCmd(hw, {"r9-nvl-mb3-i2c", "refresh", "--capture", nvlCap}, 0, &calls);
    assert(calls == 0u);
    assert(outNvl.find("\"action\":\"nvl-mb3-refresh\"") != std::string::npos);

    calls = 99;
    const std::string outMc = runCmd(hw, {"r9-mount-compass", "poll", "--capture", mcCap}, 0, &calls);
    assert(calls == 0u);
    assert(outMc.find("\"action\":\"nvl-pressure-chart\"") != std::string::npos);

    calls = 99;
    const std::string outFs = runCmd(hw, {"r9-force-sensor", "poll", "--capture", fsCap}, 0, &calls);
    assert(calls == 0u);
    assert(outFs.find("\"action\":\"force-sensor-legacy-poll\"") != std::string::npos);

    calls = 99;
    const std::string outRgb = runCmd(hw, {"r9-dram-rgb", "probe", "--capture", rgbCap}, 0, &calls);
    assert(calls == 0u);
    assert(outRgb.find("\"action\":\"dram-rgb-probe\"") != std::string::npos);

    calls = 99;
    const std::string outTuners = runCmd(hw, {"r9-am5-tuners", "refresh", "--capture", tunersCap}, 0, &calls);
    assert(calls == 0u);
    assert(outTuners.find("\"action\":\"am5-tuners-refresh\"") != std::string::npos);

    calls = 99;
    const std::string outVrm = runCmd(hw, {"r9-tr5-vrm0", "refresh", "--capture", vrmCap}, 0, &calls);
    assert(calls == 0u);
    assert(outVrm.find("\"action\":\"am5-vrm-refresh\"") != std::string::npos);

    // Mismatched capture action rejected with exit 2 and ZERO factory calls
    calls = 99;
    const std::string mismatch = runCmd(hw, {"r9-gpt-mb", "refresh", "--capture", rgbCap}, 2, &calls);
    assert(calls == 0u);
    assert(mismatch.find("does not match command") != std::string::npos);

    std::remove(gptCap.c_str());
    std::remove(nvlCap.c_str());
    std::remove(mcCap.c_str());
    std::remove(fsCap.c_str());
    std::remove(rgbCap.c_str());
    std::remove(tunersCap.c_str());
    std::remove(vrmCap.c_str());
}

// ---------------------------------------------------------------------------
// Test 5: Intel-Only Live -ENODEV Guards on AuthenticAMD (D01)
//   - r9-nvl-mb3-i2c (all 5 subcommands) -> -ENODEV, 0 PCI/MMIO/IO/EC-SMB ops
//   - r9-nvl-mb3-ecsmb (all 5 subcommands) -> -ENODEV, 0 PCI/MMIO/IO/EC-SMB ops
//   - r9-dram-rgb --bus nvl-i2c (probe/apply/dark) -> -ENODEV, 0 ops
//   - AMD-valid commands (dram-rgb auto/amd-fch-smb, mount-compass,
//     force-sensor, gpt-mb) continue working 100% on AuthenticAMD!
// ---------------------------------------------------------------------------
void testIntelOnlyAmdGuards() {
    const std::string vroPath = makeTempPath("amd_guard.vro");
    writeTextFile(
        vroPath,
        "1200,\n1100,\n770,\n770,\n3,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n850,\n1250,\n");

    // 1. AuthenticAMD host: Intel-only live commands cleanly fail -ENODEV (-19) with ZERO HW ops
    {
        D01MockHardwareBackend hw;
        hw.mockAmdCpu = true;
        hw.enablePciMock = true;
        hw.pciHostId = 0x14d81022u;
        hw.pciFchSmbId = 0x790b1022u;
        hw.enableAmdFchSmb = true;
        seedNvlMode3(hw);

        const std::vector<std::vector<std::string>> intelOnlyLiveCmds = {
            {"r9-nvl-mb3-i2c", "refresh"},
            {"r9-nvl-mb3-i2c", "apply-voltages", "--vcore", "1250", "--apply"},
            {"r9-nvl-mb3-i2c", "apply-tuning", "--vcore-ll", "4", "--apply"},
            {"r9-nvl-mb3-i2c", "save-vro"},
            {"r9-nvl-mb3-i2c", "load-vro", "--file", vroPath, "--apply"},
            {"r9-nvl-mb3-ecsmb", "refresh"},
            {"r9-nvl-mb3-ecsmb", "apply-voltages", "--vcore", "1250", "--apply"},
            {"r9-nvl-mb3-ecsmb", "apply-tuning", "--vcore-ll", "4", "--apply"},
            {"r9-nvl-mb3-ecsmb", "save-vro"},
            {"r9-nvl-mb3-ecsmb", "load-vro", "--file", vroPath, "--apply"},
            {"r9-dram-rgb", "probe", "--bus", "nvl-i2c"},
            {"r9-dram-rgb", "apply", "--bus", "nvl-i2c", "--r", "10", "--g", "20", "--b", "30", "--apply"},
            {"r9-dram-rgb", "dark", "--bus", "nvl-i2c", "--apply"}
        };

        for (std::size_t i = 0; i < intelOnlyLiveCmds.size(); ++i) {
            hw.ioOps = 0u;
            hw.memOps = 0u;
            hw.pciOps = 0u;
            hw.cpuidOps = 0u;
            unsigned calls = 0u;
            const std::string out = runCmd(hw, intelOnlyLiveCmds[i], 3, &calls);
            assert(calls == 1u);
            assert(out.find("\"ok\":false") != std::string::npos);
            assert(out.find("\"error\":-19") != std::string::npos);
            assert(out.find("\"hardware_accessed\":false") != std::string::npos);
            assert(out.find("AuthenticAMD") != std::string::npos);
            assert(hw.cpuidOps >= 1u);
            assert(hw.ioOps == 0u);
            assert(hw.memOps == 0u);
            assert(hw.pciOps == 0u);
        }

        // Offline --capture on Intel-only commands still works on AMD with ZERO factory calls
        const std::string nvlCap = makeTempPath("amd_guard_nvl_cap.json");
        writeTextFile(
            nvlCap,
            "{\"schema\":1,\"board\":\"nvl\",\"pci_vendor\":32902,\"action\":\"nvl-mb3-refresh\",\"inputs\":{"
            "\"mode\":3,\"policy\":\"safe\","
            "\"vrm3701\":{\"p0_cf\":2048,\"p0_21\":191,\"p1_cf\":2048,\"p1_21\":151,"
            "\"p2_cf\":2048,\"p2_21\":171,\"p51_02\":120,\"p55_02\":217,\"p52_64\":50,\"p56_64\":25},"
            "\"aux\":{\"0x20_1\":131,\"0x20_2\":133,\"0x20_3\":5,\"0x22_1\":0,\"0x22_2\":0,"
            "\"0x22_3\":0,\"0x2a_1\":0,\"0x2a_2\":0,\"0x2a_3\":0}}}\n");
        unsigned calls = 99u;
        const std::string capOut = runCmd(hw, {"r9-nvl-mb3-i2c", "refresh", "--capture", nvlCap}, 0, &calls);
        assert(calls == 0u);
        assert(capOut.find("\"offline\":true") != std::string::npos);
        std::remove(nvlCap.c_str());

        // AMD-safe D01 commands STILL work 100% with AuthenticAMD CPUID active!
        hw.amdFchPresent.insert(0xA2u);
        hw.amdFchPresent.insert(0xE2u);
        const std::string dramAuto = runCmd(hw, {"r9-dram-rgb", "probe"}, 0);
        assert(dramAuto.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);
        const std::string dramFch = runCmd(hw, {"r9-dram-rgb", "probe", "--bus", "amd-fch-smb"}, 0);
        assert(dramFch.find("\"bus\":\"amd-fch-smb\"") != std::string::npos);

        for (std::uint8_t off = 0x0bu; off <= 0x12u; ++off) {
            hw.ecRam[D01MockHardwareBackend::ecKey(2, off)] = 42u;
        }
        const std::string mcOut = runCmdWithDmi(hw, {"r9-mount-compass", "poll"}, 0, "");
        assert(mcOut.find("\"ok\":true") != std::string::npos);

        hw.ecRam[D01MockHardwareBackend::ecKey(3, 0x00u)] = 0x03u;
        hw.ecRam[D01MockHardwareBackend::ecKey(3, 0x01u)] = 0x40u;
        const std::string fsOut = runCmdWithDmi(hw, {"r9-force-sensor", "poll"}, 0, "");
        assert(fsOut.find("\"ok\":true") != std::string::npos);

        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x42, 0, 0x5f)] = 0x0200u;
        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x42, 0, 0x21)] = 240u;
        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x48, 0, 0x62)] = 0x5007u;
        hw.ecSmbWords[D01MockHardwareBackend::ecSmbKey(0, 0x48, 0, 0x21)] = 171u;
        const std::string gptOut = runCmd(hw, {"r9-gpt-mb", "refresh"}, 0);
        assert(gptOut.find("\"vcore_mv\":1200") != std::string::npos);
    }

    // 2. GenuineIntel host: Intel-only NVL MB3 I2C refresh succeeds normally
    {
        D01MockHardwareBackend hw;
        hw.mockIntelCpu = true;
        seedNvlMode3(hw);
        const std::string okOut = runCmd(hw, {"r9-nvl-mb3-i2c", "refresh"}, 0);
        assert(okOut.find("\"vcore_mv\":1200") != std::string::npos);
        assert(hw.memOps > 0u);
    }

    std::remove(vroPath.c_str());
}

// ---------------------------------------------------------------------------
// Test 6: Force Sensor & Mount Compass 0xFF Sentinel + DMI Baseboard Gate
// ---------------------------------------------------------------------------
void testMountCompassAndForceSensorSentinelsAndDmiGate() {
    D01MockHardwareBackend hw;
    for (std::uint8_t i = 0; i < 8u; ++i) {
        hw.ecRam[D01MockHardwareBackend::ecKey(2, static_cast<std::uint8_t>(0x0bu + i))] =
            static_cast<std::uint8_t>(15u + i * 15u); // last zone = 120!
    }
    const std::uint8_t msbOffsets[4] = {0x00u, 0x02u, 0x0cu, 0x26u};
    for (std::size_t i = 0; i < 4u; ++i) {
        const std::uint16_t raw = static_cast<std::uint16_t>(800u + i * 10u);
        hw.ecRam[D01MockHardwareBackend::ecKey(3, msbOffsets[i])] =
            static_cast<std::uint8_t>((raw >> 8) & 0xffu);
        hw.ecRam[D01MockHardwareBackend::ecKey(3, static_cast<std::uint8_t>(msbOffsets[i] + 1u))] =
            static_cast<std::uint8_t>(raw & 0xffu);
    }
    hw.ecRam[D01MockHardwareBackend::ecKey(1, 0xa0u)] = 1u;

    // 1. Unsupported board ("Pro WS W790-ACE"): fail closed -ENODEV with ZERO EC I/O!
    const std::vector<std::vector<std::string>> dmiGatedCmds = {
        {"r9-mount-compass", "poll"},
        {"r9-force-sensor", "poll"},
        {"r9-force-sensor", "poll", "--edition", "linux-r8"},
        {"r9-force-sensor", "led-get"},
        {"r9-force-sensor", "led-set", "--mode", "2", "--apply"}
    };
    for (std::size_t i = 0; i < dmiGatedCmds.size(); ++i) {
        hw.ioOps = 0u;
        const std::string out = runCmdWithDmi(hw, dmiGatedCmds[i], 3, "Pro WS W790-ACE");
        assert(out.find("\"ok\":false") != std::string::npos);
        assert(out.find("\"error\":-19") != std::string::npos);
        assert(out.find("\"hardware_accessed\":false") != std::string::npos);
        assert(out.find("\"baseboard_product\":\"Pro WS W790-ACE\"") != std::string::npos);
        assert(hw.ioOps == 0u); // ZERO EC I/O!
    }
    assert(hw.ecRam[D01MockHardwareBackend::ecKey(1, 0xa0u)] == 1u);

    // 2. Supported board for Mount Compass ("ROG MAXIMUS Z990 APEX"):
    //    mount-compass poll succeeds (value 120 accepted!), legacy force-sensor rejected!
    {
        hw.ioOps = 0u;
        const std::string okMc = runCmdWithDmi(hw, {"r9-mount-compass", "poll"}, 0, "ROG MAXIMUS Z990 APEX");
        assert(okMc.find("\"display_percent\":120") != std::string::npos);
        assert(hw.ioOps > 0u);

        hw.ioOps = 0u;
        const std::string okR8Fs = runCmdWithDmi(
            hw, {"r9-force-sensor", "poll", "--edition", "linux-r8"}, 0, "ROG MAXIMUS Z990 APEX");
        assert(okR8Fs.find("\"ok\":true") != std::string::npos);
        assert(hw.ioOps > 0u);

        hw.ioOps = 0u;
        const std::string denyLegacy = runCmdWithDmi(
            hw, {"r9-force-sensor", "poll"}, 3, "ROG MAXIMUS Z990 APEX");
        assert(denyLegacy.find("\"error\":-19") != std::string::npos);
        assert(hw.ioOps == 0u);
    }

    // 3. Supported board for legacy Force Sensor ("ROG EDITION 20"):
    //    force-sensor poll/led-get/led-set succeed; mount-compass rejected with 0 EC I/O!
    {
        hw.ioOps = 0u;
        const std::string okFs = runCmdWithDmi(hw, {"r9-force-sensor", "poll"}, 0, "ROG EDITION 20");
        assert(okFs.find("\"ok\":true") != std::string::npos);
        assert(hw.ioOps > 0u);

        const std::string okGet = runCmdWithDmi(hw, {"r9-force-sensor", "led-get"}, 0, "ROG EDITION 20");
        assert(okGet.find("\"led_mode\":1") != std::string::npos);

        const std::string okSet = runCmdWithDmi(
            hw, {"r9-force-sensor", "led-set", "--mode", "2", "--apply"}, 0, "ROG EDITION 20");
        assert(okSet.find("\"readback_mode\":2") != std::string::npos);

        hw.ioOps = 0u;
        const std::string denyMc = runCmdWithDmi(hw, {"r9-mount-compass", "poll"}, 3, "ROG EDITION 20");
        assert(denyMc.find("\"error\":-19") != std::string::npos);
        assert(hw.ioOps == 0u);
    }

    // 4. Mount Compass unpopulated Bank-2 all-0xFF sentinel -> -ENODEV even on Z990 APEX / empty DMI!
    for (std::uint8_t i = 0; i < 8u; ++i) {
        hw.ecRam[D01MockHardwareBackend::ecKey(2, static_cast<std::uint8_t>(0x0bu + i))] = 0xFFu;
    }
    const std::string sentEmpty = runCmdWithDmi(hw, {"r9-mount-compass", "poll"}, 3, "");
    assert(sentEmpty.find("\"error\":-19") != std::string::npos);
    assert(sentEmpty.find("\"stale\":true") != std::string::npos);
    const std::string sentZ990 = runCmdWithDmi(hw, {"r9-mount-compass", "poll"}, 3, "ROG MAXIMUS Z990 APEX");
    assert(sentZ990.find("\"error\":-19") != std::string::npos);

    // 5. Force Sensor unpopulated Bank-3 all-0xFFFF & Bank-2 all-0xFF sentinels -> -ENODEV!
    for (std::size_t i = 0; i < 4u; ++i) {
        hw.ecRam[D01MockHardwareBackend::ecKey(3, msbOffsets[i])] = 0xFFu;
        hw.ecRam[D01MockHardwareBackend::ecKey(3, static_cast<std::uint8_t>(msbOffsets[i] + 1u))] = 0xFFu;
    }
    const std::string fsSent4 = runCmdWithDmi(hw, {"r9-force-sensor", "poll"}, 3, "ROG EDITION 20");
    assert(fsSent4.find("\"error\":-19") != std::string::npos);
    const std::string fsSent8 = runCmdWithDmi(
        hw, {"r9-force-sensor", "poll", "--edition", "linux-r8"}, 3, "ROG MAXIMUS Z990 APEX");
    assert(fsSent8.find("\"error\":-19") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Test 7: Symmetric AMD-Only Live -ENODEV Guards on GenuineIntel (D01)
// ---------------------------------------------------------------------------
void testAmdOnlyIntelGuards() {
    // 1. GenuineIntel host: ALL AMD-only live commands fail -ENODEV (-19) with ZERO HW ops
    {
        D01MockHardwareBackend hw;
        hw.mockIntelCpu = true;
        hw.enablePciMock = true;
        hw.pciHostId = 0xa7008086u;
        hw.mbSmbPresent.insert(0xA0u);
        hw.mbSmbPresent.insert(0xE0u);
        seedTr5Vrm(hw, 0x84u);
        seedTr5Vrm(hw, 0x90u);

        const std::vector<std::vector<std::string>> amdOnlyLiveCmds = {
            {"r9-gpt-mb", "probe"},
            {"r9-gpt-mb", "refresh"},
            {"r9-gpt-mb", "apply-voltages", "--vcore", "1200", "--apply"},
            {"r9-gpt-mb", "apply-ocp", "--vcore-ocp", "200", "--apply"},
            {"r9-gpt-mb", "apply-vlimits", "--vmax", "1600", "--apply"},
            {"r9-am5-tuners", "refresh"},
            {"r9-am5-tuners", "apply", "--d5-a-test", "10", "--apply"},
            {"r9-tr5-vrm0", "init"},
            {"r9-tr5-vrm0", "refresh"},
            {"r9-tr5-vrm0", "apply-rail", "--rail", "vcore", "--freq-khz", "500", "--apply"},
            {"r9-tr5-vrm1", "init"},
            {"r9-tr5-vrm1", "refresh"},
            {"r9-tr5-vrm1", "apply-rail", "--rail", "vsoc", "--freq-khz", "500", "--apply"},
            {"r9-dram-rgb", "probe", "--bus", "amd"},
            {"r9-dram-rgb", "probe", "--bus", "amd-fch-smb"},
            {"r9-dram-rgb", "apply", "--bus", "amd", "--r", "10", "--g", "20", "--b", "30", "--apply"},
            {"r9-dram-rgb", "dark", "--bus", "amd-fch-smb", "--apply"}
        };

        for (std::size_t i = 0; i < amdOnlyLiveCmds.size(); ++i) {
            hw.ioOps = 0u;
            hw.memOps = 0u;
            hw.pciOps = 0u;
            hw.cpuidOps = 0u;
            unsigned calls = 0u;
            const std::string out = runCmd(hw, amdOnlyLiveCmds[i], 3, &calls);
            assert(calls == 1u);
            assert(out.find("\"ok\":false") != std::string::npos);
            assert(out.find("\"error\":-19") != std::string::npos);
            assert(out.find("\"hardware_accessed\":false") != std::string::npos);
            assert(out.find("\"cpu_vendor\":\"GenuineIntel\"") != std::string::npos);
            assert(hw.cpuidOps >= 1u);
            assert(hw.ioOps == 0u);
            assert(hw.memOps == 0u);
            assert(hw.pciOps == 0u);
        }

        // Offline meta & --capture stay 100% allowed on GenuineIntel (ZERO factory calls!)
        unsigned calls = 99u;
        const std::string metaOut = runCmd(hw, {"r9-am5-tuners", "meta"}, 0, &calls);
        assert(calls == 0u);
        assert(metaOut.find("\"field_count\":11") != std::string::npos);

        const std::string gptCap = makeTempPath("intel_guard_gpt_cap.json");
        writeTextFile(
            gptCap,
            "{\"schema\":1,\"board\":\"gpt\",\"pci_vendor\":4130,\"action\":\"gpt-mb-refresh\",\"inputs\":{"
            "\"strix_halo\":true,\"policy\":\"safe\","
            "\"vrm2825\":{\"p0_5f\":512,\"p0_21\":240},\"ec_0x28\":{\"cmd_01\":133}}}\n");
        calls = 99u;
        const std::string capOut = runCmd(hw, {"r9-gpt-mb", "refresh", "--capture", gptCap}, 0, &calls);
        assert(calls == 0u);
        assert(capOut.find("\"offline\":true") != std::string::npos);
        std::remove(gptCap.c_str());

        // Intel DRAM RGB (--bus auto & --bus mbsmb) STILL works 100% on GenuineIntel!
        const std::string intelAuto = runCmd(hw, {"r9-dram-rgb", "probe"}, 0);
        assert(intelAuto.find("\"bus\":\"mbsmb\"") != std::string::npos);
        assert(intelAuto.find("\"rgb_addr\":\"0xe0\"") != std::string::npos);
        const std::string intelMb = runCmd(hw, {"r9-dram-rgb", "probe", "--bus", "mbsmb"}, 0);
        assert(intelMb.find("\"bus\":\"mbsmb\"") != std::string::npos);
    }

    // 2. HygonGenuine host: AMD-only commands are allowed (symmetric with r8RequireAmdCpu)
    {
        D01MockHardwareBackend hw;
        hw.mockHygonCpu = true;
        hw.ecSmbStrictPresence = true;
        hw.ecSmbPresent.insert(0x42u);
        hw.ecSmbPresent.insert(0x84u);
        seedTr5Vrm(hw, 0x84u);
        const std::string gptProbe = runCmd(hw, {"r9-gpt-mb", "probe"}, 0);
        assert(gptProbe.find("\"present\":true") != std::string::npos);
        const std::string tr5Init = runCmd(hw, {"r9-tr5-vrm0", "init"}, 0);
        assert(tr5Init.find("\"calibrated\":true") != std::string::npos);
    }
}

// ---------------------------------------------------------------------------
// Test 8: DRAM RGB ensureMbSmb() Dynamic BAR4 Discovery + Explicit Override
// ---------------------------------------------------------------------------
void testDramRgbEnsureMbSmbDiscoveryAndExplicitOverride() {
    // 1. W790 PCH SMBus PCI 0:1f.4 = 8086:7aa3 class 0x0c05 BAR4 0x0781 ->
    //    auto & explicit --bus mbsmb discover 0x0780 via ensureMbSmb()!
    {
        D01MockHardwareBackend hw;
        hw.mockIntelCpu = true;
        hw.enablePciMock = true;
        hw.pciHostId = 0x09a28086u; // SPR-WS host bridge
        hw.enablePchSmbPciMock = true;
        hw.pciPchSmbId = 0x7aa38086u;
        hw.pciPchSmbCmd = 0x00000003u;
        hw.pciPchSmbClass = 0x0c050011u;
        hw.pciPchSmbBar4 = 0x00000781u;
        hw.smbusIoBase = 0x0780u;
        hw.mbSmbPresent.insert(0xA0u);
        hw.mbSmbPresent.insert(0xE0u);

        const std::string autoOut = runCmd(hw, {"r9-dram-rgb", "probe"}, 0);
        assert(autoOut.find("\"bus\":\"mbsmb\"") != std::string::npos);
        assert(autoOut.find("\"slot_count\":1") != std::string::npos);
        assert(autoOut.find("\"rgb_addr\":\"0xe0\"") != std::string::npos);
        assert(hw.pchSmbPciReads >= 1u);
        assert(hw.intelMbSmbIoOps > 0u);

        hw.pchSmbPciReads = 0u;
        hw.intelMbSmbIoOps = 0u;
        const std::string mbOut = runCmd(hw, {"r9-dram-rgb", "probe", "--bus", "mbsmb"}, 0);
        assert(mbOut.find("\"bus\":\"mbsmb\"") != std::string::npos);
        assert(mbOut.find("\"slot_count\":1") != std::string::npos);
        assert(hw.pchSmbPciReads >= 1u);
        assert(hw.intelMbSmbIoOps > 0u);
    }

    // 2. Explicit --smbus-io-base 0x0880 MUST override PCI BAR4 (0x0780) and skip ensureMbSmb()!
    {
        D01MockHardwareBackend hw;
        hw.mockIntelCpu = true;
        hw.enablePciMock = true;
        hw.pciHostId = 0x09a28086u;
        hw.enablePchSmbPciMock = true;
        hw.pciPchSmbBar4 = 0x00000781u;
        hw.smbusIoBase = 0x0880u;
        hw.mbSmbPresent.insert(0xA2u);
        hw.mbSmbPresent.insert(0xE2u);

        const std::string ovrOut = runCmd(
            hw, {"r9-dram-rgb", "probe", "--bus", "mbsmb", "--smbus-io-base", "0x0880"}, 0);
        assert(ovrOut.find("\"bus\":\"mbsmb\"") != std::string::npos);
        assert(ovrOut.find("\"rgb_addr\":\"0xe2\"") != std::string::npos);
        assert(hw.pchSmbPciReads == 0u); // ensureMbSmb skipped when explicit base given!
        assert(hw.intelMbSmbIoOps > 0u);
    }
}

} // namespace

int main() {
    testCatalogAndApiContract();
    testInvalidArgsZeroFactory();
    testMissingApplyBlockedZeroFactory();
    testLiveGptMb();
    testLiveNvlMb3I2cAndEcSmb();
    testLiveMountCompassAndForceSensor();
    testLiveDramRgb();
    testLiveDramRgbAm5Routing();
    testLiveAm5Tuners();
    testLiveTr5Vrm0AndVrm1();
    testOfflineCapturesZeroFactory();
    testIntelOnlyAmdGuards();
    testMountCompassAndForceSensorSentinelsAndDmiGate();
    testAmdOnlyIntelGuards();
    testDramRgbEnsureMbSmbDiscoveryAndExplicitOverride();
    // SA-09 regression: r9ErrnoMessage(INT_MIN) must not invoke signed negation UB.
    assert(!r9ErrnoMessage(std::numeric_limits<int>::min()).empty());
    assert(!r9ErrnoMessage(-EINVAL).empty());
    std::cout << "r9_d01_cli_test: PASS (all 9 D01 commands, safety gates, live buses, offline captures)\n";
    return 0;
}
