// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d04_cmd.h"

#include "core/r84_s02a_board_vrm.h"
#include "core/r9_parity_catalog.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace octool::cli;
using namespace octool::core;

namespace {

int gSuitesPassed = 0;

std::string tempDir() {
    const char *env = std::getenv("TEMP");
    if (!env || !*env) env = std::getenv("TMP");
    if (!env || !*env) env = std::getenv("TMPDIR");
    if (env && *env) return std::string(env);
    return std::string(".");
}

class ScopedTempFile {
public:
    ScopedTempFile(const std::string &name, const std::string &content)
        : path_(tempDir() + "/" + name) {
        std::ofstream out(path_.c_str(), std::ios::binary | std::ios::trunc);
        assert(static_cast<bool>(out));
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.close();
        assert(static_cast<bool>(out));
    }
    ~ScopedTempFile() {
        std::remove(path_.c_str());
    }
    const std::string &path() const { return path_; }

private:
    std::string path_;
};

// ---------------------------------------------------------------------------
// Comprehensive End-to-End Mock HardwareBackend emulating:
//   1. ACPI EC Port 0x66/0x62 banked EC RAM + Bank-0 EC-SMBus/EC-I2C mailbox
//   2. PCH SMBus Port I/O 0xefa0 (R8MbSmbTransport)
//   3. Nuvoton Super-I/O 0x2e/0x2f + HWM 0x0295/0x0296 banked registers
//   4. Intel package thermal MSRs (0x1a2, 0x19c) + PCI 0:14.3
// ---------------------------------------------------------------------------
class MockD04HardwareBackend final : public HardwareBackend {
public:
    MockD04HardwareBackend()
        : stopEcCount(0),
          startEcCount(0),
          efEnterCount(0),
          efExitCount(0),
          failAllErr(0),
          vclampMuxEnabled(false),
          intelSmbIoCount(0),
          fchSmbIoCount(0),
          fchSmbForceBusError(false),
          ecIoOpCount(0),
          ecSmbMailboxCount(0),
          ecSmbAddr40Count(0),
          ecSmbAddrC4Count(0),
          msrOpCount(0),
          mmioOpCount(0),
          altSmbIoBase_(0u),
          altSmbIoCount(0),
          cpuidLeaf1Eax_(0u),
          ecBank_(0u),
          ecCmd_(0u),
          ecState_(EcIdle),
          ecReg_(0u),
          ecOutByte_(0u),
          ecObf_(false),
          sioStage_(0),
          sioInEf_(false),
          sioCrIdx_(0u),
          sioLdn_(0u),
          hwmIdx_(0u),
          hwmBank_(0u),
          smbSts_(0u),
          smbCnt_(0u),
          smbCmd_(0u),
          smbAddr_(0u),
          smbD0_(0u),
          smbD1_(0u),
          fchSts_(0u),
          fchCnt_(0u),
          fchCmd_(0u),
          fchAddr_(0u),
          fchD0_(0u),
          fchD1_(0u) {
        // Default Nuvoton HWM base = 0x0290 -> hwmIndexPort = 0x0295.
        sioCr_[0x28u] = 0x10u;
        sioCr_[0x60u] = 0x02u;
        sioCr_[0x61u] = 0x90u;
        hwmRegs_[hwmKey(0u, 0x4fu)] = 0xa3u; // Nuvoton vendor low byte
        // Default Intel pkg temp MSRs: TjMax=100, digital readout=35 -> 65 C
        msrs_[0x1a2u] = static_cast<std::uint64_t>(100u) << 16;
        msrs_[0x19cu] = static_cast<std::uint64_t>(35u) << 16;
    }

    static std::uint16_t ecKey(std::uint8_t bank, std::uint8_t off) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8) | off);
    }
    static std::uint16_t hwmKey(std::uint8_t bank, std::uint8_t reg) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8) | reg);
    }
    static std::uint32_t devKey(std::uint8_t addr, std::uint8_t page, std::uint8_t reg) {
        return (static_cast<std::uint32_t>(addr) << 16) |
               (static_cast<std::uint32_t>(page) << 8) | reg;
    }
    static std::uint32_t mfrKey(std::uint8_t addr, std::uint16_t subcmd) {
        return (static_cast<std::uint32_t>(addr) << 16) | subcmd;
    }
    static std::uint32_t pciKey(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off) {
        return ((bus & 0xffu) << 24) | ((dev & 0x1fu) << 19) |
               ((fn & 0x07u) << 16) | static_cast<std::uint32_t>(off);
    }

    void setPciReg(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off, std::uint32_t val) {
        pciRegs_[pciKey(bus, dev, fn, off)] = val;
    }
    void clearPciRegs() { pciRegs_.clear(); }
    void setMmio32(std::uint64_t phys, std::uint32_t val) { mmioRegs_[phys] = val; }
    void clearMmioRegs() { mmioRegs_.clear(); }

    void addFchSmbDevice(std::uint8_t addr) { fchSmbPresent_.insert(addr); }
    void setFchSmbByte(std::uint8_t addr, std::uint8_t page, std::uint8_t reg, std::uint8_t val) {
        fchSmbPresent_.insert(addr);
        fchSmbBytes_[devKey(addr, page, reg)] = val;
    }
    void setFchSmbWord(std::uint8_t addr, std::uint8_t page, std::uint8_t reg, std::uint16_t val) {
        fchSmbPresent_.insert(addr);
        fchSmbWords_[devKey(addr, page, reg)] = val;
    }
    void setEcSmbBlock(std::uint8_t addr, std::uint8_t page, std::uint8_t reg,
                       const std::vector<std::uint8_t> &bytes) {
        ecSmbPresent_.insert(addr);
        ecSmbBlocks_[devKey(addr, page, reg)] = bytes;
    }
    void removeEcSmbDevice(std::uint8_t addr) {
        ecSmbPresent_.erase(addr);
    }
    void setEcBank4Rail(std::uint8_t rail, std::uint16_t tempC,
                        std::uint16_t ioutA, std::uint16_t voutMv, std::uint16_t poutW) {
        ecBank4Rails_[rail] = {{
            static_cast<std::uint8_t>((tempC >> 8) & 0xffu), static_cast<std::uint8_t>(tempC & 0xffu),
            static_cast<std::uint8_t>((ioutA >> 8) & 0xffu), static_cast<std::uint8_t>(ioutA & 0xffu),
            static_cast<std::uint8_t>((voutMv >> 8) & 0xffu), static_cast<std::uint8_t>(voutMv & 0xffu),
            static_cast<std::uint8_t>((poutW >> 8) & 0xffu), static_cast<std::uint8_t>(poutW & 0xffu)
        }};
    }
    void clearEcBank4Rails() { ecBank4Rails_.clear(); }
    void setCpuidVendor(const std::string &vendor) { cpuidVendor_ = vendor; }
    void setCpuidLeaf1Eax(std::uint32_t eax) { cpuidLeaf1Eax_ = eax; }
    void setAltSmbIoBase(std::uint16_t base) { altSmbIoBase_ = base; }
    void resetOpCounters() {
        intelSmbIoCount = 0;
        altSmbIoCount = 0;
        fchSmbIoCount = 0;
        ecIoOpCount = 0;
        ecSmbMailboxCount = 0;
        ecSmbAddr40Count = 0;
        ecSmbAddrC4Count = 0;
        msrOpCount = 0;
        mmioOpCount = 0;
    }

    void setEcByte(std::uint8_t bank, std::uint8_t off, std::uint8_t val) {
        ecRam_[ecKey(bank, off)] = val;
    }
    void setEcBe16(std::uint8_t bank, std::uint8_t off, std::uint16_t val) {
        setEcByte(bank, off, static_cast<std::uint8_t>((val >> 8) & 0xffu));
        setEcByte(bank, static_cast<std::uint8_t>(off + 1u), static_cast<std::uint8_t>(val & 0xffu));
    }
    std::uint8_t getEcByte(std::uint8_t bank, std::uint8_t off) const {
        const auto it = ecRam_.find(ecKey(bank, off));
        return (it != ecRam_.end()) ? it->second : 0u;
    }
    std::uint16_t getEcBe16(std::uint8_t bank, std::uint8_t off) const {
        return static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(getEcByte(bank, off)) << 8) |
            getEcByte(bank, static_cast<std::uint8_t>(off + 1u)));
    }

    void setHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t val) {
        hwmRegs_[hwmKey(bank, reg)] = val;
    }
    std::uint8_t getHwmReg(std::uint8_t bank, std::uint8_t reg) const {
        const auto it = hwmRegs_.find(hwmKey(bank, reg));
        return (it != hwmRegs_.end()) ? it->second : 0u;
    }

    void addEcSmbDevice(std::uint8_t addr) { ecSmbPresent_.insert(addr); }
    void setEcSmbByte(std::uint8_t addr, std::uint8_t page, std::uint8_t reg, std::uint8_t val) {
        ecSmbPresent_.insert(addr);
        ecSmbBytes_[devKey(addr, page, reg)] = val;
    }
    void setEcSmbWord(std::uint8_t addr, std::uint8_t page, std::uint8_t reg, std::uint16_t val) {
        ecSmbPresent_.insert(addr);
        ecSmbWords_[devKey(addr, page, reg)] = val;
    }
    std::uint8_t getEcSmbByte(std::uint8_t addr, std::uint8_t page, std::uint8_t reg) const {
        const auto it = ecSmbBytes_.find(devKey(addr, page, reg));
        return (it != ecSmbBytes_.end()) ? it->second : 0u;
    }
    std::uint16_t getEcSmbWord(std::uint8_t addr, std::uint8_t page, std::uint8_t reg) const {
        const auto it = ecSmbWords_.find(devKey(addr, page, reg));
        return (it != ecSmbWords_.end()) ? it->second : 0u;
    }
    void setMfrDword(std::uint8_t addr, std::uint16_t subcmd, std::uint32_t val) {
        ecSmbPresent_.insert(addr);
        mfrDwords_[mfrKey(addr, subcmd)] = val;
    }
    std::uint32_t getMfrDword(std::uint8_t addr, std::uint16_t subcmd) const {
        const auto it = mfrDwords_.find(mfrKey(addr, subcmd));
        return (it != mfrDwords_.end()) ? it->second : 0u;
    }

    void addMbSmbDevice(std::uint8_t addr) { mbSmbPresent_.insert(addr); }
    void setMbSmbByte(std::uint8_t addr, std::uint8_t page, std::uint8_t reg, std::uint8_t val) {
        mbSmbPresent_.insert(addr);
        mbSmbBytes_[devKey(addr, page, reg)] = val;
    }
    void setMbSmbWord(std::uint8_t addr, std::uint8_t page, std::uint8_t reg, std::uint16_t val) {
        mbSmbPresent_.insert(addr);
        mbSmbWords_[devKey(addr, page, reg)] = val;
    }
    std::uint8_t getMbSmbByte(std::uint8_t addr, std::uint8_t page, std::uint8_t reg) const {
        const auto it = mbSmbBytes_.find(devKey(addr, page, reg));
        return (it != mbSmbBytes_.end()) ? it->second : 0u;
    }

    Reply execute(const Request &req) override {
        Reply rep;
        if (failAllErr != 0) {
            rep.error = failAllErr;
            return rep;
        }
        if (req.space == Space::Io) {
            const std::uint16_t port = static_cast<std::uint16_t>(req.address);
            if (req.write) handleIoWrite(port, static_cast<std::uint8_t>(req.value & 0xffu));
            else rep.value = handleIoRead(port);
            return rep;
        }
        if (req.space == Space::Msr) {
            ++msrOpCount;
            if (!req.write) {
                const auto it = msrs_.find(static_cast<std::uint32_t>(req.address));
                rep.value = (it != msrs_.end()) ? it->second : 0u;
            } else {
                msrs_[static_cast<std::uint32_t>(req.address)] = req.value;
            }
            return rep;
        }
        if (req.space == Space::Memory) {
            ++mmioOpCount;
            if (!req.write) {
                const auto it = mmioRegs_.find(req.address);
                rep.value = (it != mmioRegs_.end()) ? it->second : 0u;
            } else {
                mmioRegs_[req.address] = req.value;
            }
            return rep;
        }
        if (req.space == Space::Pci) {
            const std::uint32_t k = pciKey(req.bus, req.device, req.function,
                                           static_cast<std::uint16_t>(req.address));
            const auto it = pciRegs_.find(k);
            rep.value = (it != pciRegs_.end()) ? it->second : fchPciId;
            return rep;
        }
        return rep;
    }

    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        CpuIdReply r;
        if (leaf == 0u && cpuidVendor_.size() == 12u) {
            auto pack4 = [&](std::size_t off) -> std::uint32_t {
                return static_cast<std::uint32_t>(static_cast<unsigned char>(cpuidVendor_[off + 0u])) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(cpuidVendor_[off + 1u])) << 8) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(cpuidVendor_[off + 2u])) << 16) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(cpuidVendor_[off + 3u])) << 24);
            };
            r.words[0] = 0x10u;
            r.words[1] = pack4(0u);
            r.words[3] = pack4(4u);
            r.words[2] = pack4(8u);
        } else if (leaf == 1u) {
            r.words[0] = cpuidLeaf1Eax_;
        }
        return r;
    }

    Backend backend(Space) const override {
        return Backend::Module;
    }

    int stopEcCount;
    int startEcCount;
    int efEnterCount;
    int efExitCount;
    int failAllErr;
    bool vclampMuxEnabled;
    int intelSmbIoCount;
    int fchSmbIoCount;
    bool fchSmbForceBusError;
    int ecIoOpCount;
    int ecSmbMailboxCount;
    int ecSmbAddr40Count;
    int ecSmbAddrC4Count;
    int msrOpCount;
    int mmioOpCount;
    std::uint16_t altSmbIoBase_;
    int altSmbIoCount;
    std::uint32_t cpuidLeaf1Eax_;
    std::uint32_t fchPciId = 0x80861234u;
    std::vector<std::uint32_t> svidBlocks;
    std::vector<std::pair<std::uint16_t, std::uint8_t> > ioWriteLog;
    std::vector<std::pair<std::uint8_t, std::uint8_t> > hwmReadLog;

private:
    enum EcState { EcIdle, EcWaitReadAddr, EcWaitWriteAddr, EcWaitWriteVal };

    std::uint8_t readEcMuxed(std::uint8_t bank, std::uint8_t off) const {
        if (!ecBank4Rails_.empty() && bank == 4u && off >= 0x17u && off <= 0x1eu) {
            const std::uint8_t rail = getEcByte(4u, 0x02u);
            const auto it = ecBank4Rails_.find(rail);
            if (it != ecBank4Rails_.end()) {
                return it->second[static_cast<std::size_t>(off - 0x17u)];
            }
        }
        if (vclampMuxEnabled && bank == 1u && off >= 0x81u && off <= 0x88u) {
            const std::uint8_t sel = getEcByte(1u, 0x80u);
            const auto it = vclampMux_.find(ecKey(sel, off));
            return (it != vclampMux_.end()) ? it->second : 0u;
        }
        return getEcByte(bank, off);
    }

    void handleEcRamWrite(std::uint8_t bank, std::uint8_t off, std::uint8_t val) {
        if (vclampMuxEnabled && bank == 1u && off >= 0x81u && off <= 0x88u) {
            const std::uint8_t sel = getEcByte(1u, 0x80u);
            vclampMux_[ecKey(sel, off)] = val;
        }
        ecRam_[ecKey(bank, off)] = val;
        if (bank == 4u && off == 0x00u) {
            if (val == 0x00u) ++stopEcCount;
            else if (val == 0x02u) ++startEcCount;
        }
        if (bank == 0u && off == 0x00u) {
            executeEcMailbox(val);
        }
    }

    void executeEcMailbox(std::uint8_t opcode) {
        const std::uint8_t addr = getEcByte(0u, 0x02u);
        const std::uint8_t reg  = getEcByte(0u, 0x03u);
        const std::uint8_t len  = getEcByte(0u, 0x24u);
        ++ecSmbMailboxCount;
        if (addr == 0x40u) ++ecSmbAddr40Count;
        if (addr == 0xc4u) ++ecSmbAddrC4Count;
        if (ecSmbPresent_.count(addr) == 0u) {
            ecRam_[ecKey(0u, 0x01u)] = 0x81u; // Complete + NACK/err bit
            return;
        }
        const std::uint8_t page = ecSmbPage_[addr];

        if (opcode == 0x06u) { // WrSmbByte
            const std::uint8_t v = getEcByte(0u, 0x04u);
            if (reg == 0x00u) ecSmbPage_[addr] = v;
            ecSmbBytes_[devKey(addr, page, reg)] = v;
            ecRam_[ecKey(0u, 0x01u)] = 0x80u;
        } else if (opcode == 0x07u) { // RdSmbByte
            const auto it = ecSmbBytes_.find(devKey(addr, page, reg));
            const std::uint8_t v = (it != ecSmbBytes_.end()) ? it->second : 0u;
            ecRam_[ecKey(0u, 0x04u)] = v;
            ecRam_[ecKey(0u, 0x01u)] = 0x80u;
        } else if (opcode == 0x08u) { // WrSmbWord
            const std::uint16_t w = static_cast<std::uint16_t>(
                getEcByte(0u, 0x04u) | (static_cast<std::uint16_t>(getEcByte(0u, 0x05u)) << 8));
            if (reg == 0xcdu) {
                ecSmbMfrSub_[addr] = w;
            }
            ecSmbWords_[devKey(addr, page, reg)] = w;
            ecRam_[ecKey(0u, 0x01u)] = 0x80u;
        } else if (opcode == 0x09u) { // RdSmbWord
            const auto it = ecSmbWords_.find(devKey(addr, page, reg));
            const std::uint16_t w = (it != ecSmbWords_.end()) ? it->second : 0u;
            ecRam_[ecKey(0u, 0x04u)] = static_cast<std::uint8_t>(w & 0xffu);
            ecRam_[ecKey(0u, 0x05u)] = static_cast<std::uint8_t>((w >> 8) & 0xffu);
            ecRam_[ecKey(0u, 0x01u)] = 0x80u;
        } else if (opcode == 0x0au || opcode == 0x30u) { // WrSmbBlock / WrI2c
            const std::uint32_t d = static_cast<std::uint32_t>(getEcByte(0u, 0x04u)) |
                                    (static_cast<std::uint32_t>(getEcByte(0u, 0x05u)) << 8) |
                                    (static_cast<std::uint32_t>(getEcByte(0u, 0x06u)) << 16) |
                                    (static_cast<std::uint32_t>(getEcByte(0u, 0x07u)) << 24);
            if (reg == 0xfdu && len == 4u) {
                svidBlocks.push_back(d);
            } else if (reg == 0xceu && len == 4u) {
                mfrDwords_[mfrKey(addr, ecSmbMfrSub_[addr])] = d;
            } else if (reg == 0xcdu && len == 4u) {
                const std::uint8_t b0 = getEcByte(0u, 0x04u);
                if (b0 == 0x01u) {
                    std::vector<std::uint8_t> reply(4u, 0u);
                    reply[2] = getEcByte(0u, 0x06u);
                    reply[3] = getEcByte(0u, 0x07u);
                    ecSmbBlocks_[devKey(addr, page, reg)] = reply;
                }
            } else if (len > 0u && len <= 32u) {
                std::vector<std::uint8_t> blk(len, 0u);
                for (std::size_t i = 0; i < static_cast<std::size_t>(len); ++i) {
                    blk[i] = getEcByte(0u, static_cast<std::uint8_t>(0x04u + i));
                }
                ecSmbBlocks_[devKey(addr, page, reg)] = blk;
            }
            ecRam_[ecKey(0u, 0x01u)] = 0x80u;
        } else if (opcode == 0x0bu || opcode == 0x31u) { // RdSmbBlock / RdI2c
            if (reg == 0xceu && len == 4u) {
                std::uint32_t d = 0u;
                const auto it = mfrDwords_.find(mfrKey(addr, ecSmbMfrSub_[addr]));
                if (it != mfrDwords_.end()) d = it->second;
                ecRam_[ecKey(0u, 0x04u)] = static_cast<std::uint8_t>(d & 0xffu);
                ecRam_[ecKey(0u, 0x05u)] = static_cast<std::uint8_t>((d >> 8) & 0xffu);
                ecRam_[ecKey(0u, 0x06u)] = static_cast<std::uint8_t>((d >> 16) & 0xffu);
                ecRam_[ecKey(0u, 0x07u)] = static_cast<std::uint8_t>((d >> 24) & 0xffu);
            } else {
                const auto bit = ecSmbBlocks_.find(devKey(addr, page, reg));
                for (std::size_t i = 0; i < static_cast<std::size_t>(len) && i < 32u; ++i) {
                    std::uint8_t b = 0u;
                    if (bit != ecSmbBlocks_.end() && i < bit->second.size()) {
                        b = bit->second[i];
                    } else if (i == 0u) {
                        const auto byt = ecSmbBytes_.find(devKey(addr, page, reg));
                        if (byt != ecSmbBytes_.end()) b = byt->second;
                    }
                    ecRam_[ecKey(0u, static_cast<std::uint8_t>(0x04u + i))] = b;
                }
            }
            ecRam_[ecKey(0u, 0x01u)] = 0x80u;
        } else {
            ecRam_[ecKey(0u, 0x01u)] = 0x81u;
        }
    }

    void handleMbSmbStart(std::uint8_t proto) {
        const std::uint8_t addr = static_cast<std::uint8_t>(smbAddr_ & 0xfeu);
        const bool isRead = (smbAddr_ & 0x01u) != 0u;
        if (mbSmbPresent_.count(addr) == 0u) {
            smbSts_ = 0x04u; // DEV_ERR (Miss)
            return;
        }
        const std::uint8_t page = mbSmbPage_[addr];
        if (proto == 0x08u) { // Byte data
            if (isRead) {
                const auto it = mbSmbBytes_.find(devKey(addr, page, smbCmd_));
                smbD0_ = (it != mbSmbBytes_.end()) ? it->second : 0u;
            } else {
                if (smbCmd_ == 0x00u) mbSmbPage_[addr] = smbD0_;
                mbSmbBytes_[devKey(addr, page, smbCmd_)] = smbD0_;
            }
            smbSts_ = 0x02u; // INTR
        } else if (proto == 0x0cu) { // Word data
            if (isRead) {
                const auto it = mbSmbWords_.find(devKey(addr, page, smbCmd_));
                const std::uint16_t w = (it != mbSmbWords_.end()) ? it->second : 0u;
                smbD0_ = static_cast<std::uint8_t>(w & 0xffu);
                smbD1_ = static_cast<std::uint8_t>((w >> 8) & 0xffu);
            } else {
                const std::uint16_t w = static_cast<std::uint16_t>(
                    smbD0_ | (static_cast<std::uint16_t>(smbD1_) << 8));
                mbSmbWords_[devKey(addr, page, smbCmd_)] = w;
            }
            smbSts_ = 0x02u;
        } else {
            smbSts_ = 0x04u;
        }
    }

    void handleFchSmbStart(std::uint8_t proto) {
        const std::uint8_t addr = static_cast<std::uint8_t>(fchAddr_ & 0xfeu);
        const bool isRead = (fchAddr_ & 0x01u) != 0u;
        if (fchSmbPresent_.count(addr) == 0u) {
            fchSts_ = 0x04u; // DEV_ERR (NACK / Miss)
            return;
        }
        const std::uint8_t page = fchSmbPage_[addr];
        if (proto == 0x08u) { // Byte data
            if (isRead) {
                const auto it = fchSmbBytes_.find(devKey(addr, page, fchCmd_));
                fchD0_ = (it != fchSmbBytes_.end()) ? it->second : 0u;
            } else {
                if (fchCmd_ == 0x00u) fchSmbPage_[addr] = fchD0_;
                fchSmbBytes_[devKey(addr, page, fchCmd_)] = fchD0_;
            }
            fchSts_ = 0x02u; // INTR
        } else if (proto == 0x0cu) { // Word data
            if (isRead) {
                const auto it = fchSmbWords_.find(devKey(addr, page, fchCmd_));
                const std::uint16_t w = (it != fchSmbWords_.end()) ? it->second : 0u;
                fchD0_ = static_cast<std::uint8_t>(w & 0xffu);
                fchD1_ = static_cast<std::uint8_t>((w >> 8) & 0xffu);
            } else {
                const std::uint16_t w = static_cast<std::uint16_t>(
                    fchD0_ | (static_cast<std::uint16_t>(fchD1_) << 8));
                fchSmbWords_[devKey(addr, page, fchCmd_)] = w;
            }
            fchSts_ = 0x02u;
        } else {
            fchSts_ = 0x04u;
        }
    }

    void handleIoWrite(std::uint16_t port, std::uint8_t val) {
        ioWriteLog.push_back(std::make_pair(port, val));
        if (port == 0x66u) {
            ++ecIoOpCount;
            ecCmd_ = val;
            ecObf_ = false;
            if (val == 0x80u) ecState_ = EcWaitReadAddr;
            else if (val == 0x81u) ecState_ = EcWaitWriteAddr;
            else ecState_ = EcIdle;
        } else if (port == 0x62u) {
            if (ecState_ == EcWaitReadAddr) {
                ecReg_ = val;
                ecOutByte_ = readEcMuxed(ecBank_, ecReg_);
                ecObf_ = true;
                ecState_ = EcIdle;
            } else if (ecState_ == EcWaitWriteAddr) {
                ecReg_ = val;
                ecState_ = EcWaitWriteVal;
            } else if (ecState_ == EcWaitWriteVal) {
                if (ecReg_ == 0xffu) ecBank_ = val;
                else handleEcRamWrite(ecBank_, ecReg_, val);
                ecState_ = EcIdle;
            }
        } else if (port == 0x2eu) {
            if (val == 0x87u) {
                ++sioStage_;
                if (sioStage_ >= 2) {
                    sioInEf_ = true;
                    sioStage_ = 0;
                    ++efEnterCount;
                }
            } else if (val == 0xaau) {
                if (sioInEf_) {
                    sioInEf_ = false;
                    ++efExitCount;
                }
                sioStage_ = 0;
            } else {
                sioStage_ = 0;
                sioCrIdx_ = val;
            }
        } else if (port == 0x2fu) {
            if (sioCrIdx_ == 0x07u) sioLdn_ = val;
            else sioCr_[sioCrIdx_] = val;
        } else if (port == 0x0295u) {
            hwmIdx_ = val;
        } else if (port == 0x0296u) {
            if (hwmIdx_ == 0x4eu) hwmBank_ = val;
            else hwmRegs_[hwmKey(hwmBank_, hwmIdx_)] = val;
        } else if (altSmbIoBase_ != 0u && port >= altSmbIoBase_ &&
                   port <= static_cast<std::uint16_t>(altSmbIoBase_ + 0x0du)) {
            ++altSmbIoCount;
            const std::uint8_t off = static_cast<std::uint8_t>(port - altSmbIoBase_);
            if (off == 0x00u) smbSts_ = static_cast<std::uint8_t>(smbSts_ & ~val);
            else if (off == 0x02u) {
                smbCnt_ = val;
                if ((val & 0x40u) != 0u) handleMbSmbStart(static_cast<std::uint8_t>(val & 0x1cu));
            } else if (off == 0x03u) smbCmd_ = val;
            else if (off == 0x04u) smbAddr_ = val;
            else if (off == 0x05u) smbD0_ = val;
            else if (off == 0x06u) smbD1_ = val;
        } else if (port >= 0xefa0u && port <= 0xefadu) {
            ++intelSmbIoCount;
            const std::uint8_t off = static_cast<std::uint8_t>(port - 0xefa0u);
            if (off == 0x00u) smbSts_ = static_cast<std::uint8_t>(smbSts_ & ~val);
            else if (off == 0x02u) {
                smbCnt_ = val;
                if ((val & 0x40u) != 0u) handleMbSmbStart(static_cast<std::uint8_t>(val & 0x1cu));
            } else if (off == 0x03u) smbCmd_ = val;
            else if (off == 0x04u) smbAddr_ = val;
            else if (off == 0x05u) smbD0_ = val;
            else if (off == 0x06u) smbD1_ = val;
        } else if (port >= 0x0b00u && port <= 0x0b0du) {
            ++fchSmbIoCount;
            const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0b00u);
            if (off == 0x00u) fchSts_ = static_cast<std::uint8_t>(fchSts_ & ~val);
            else if (off == 0x02u) {
                fchCnt_ = val;
                if ((val & 0x40u) != 0u) handleFchSmbStart(static_cast<std::uint8_t>(val & 0x1cu));
            } else if (off == 0x03u) fchCmd_ = val;
            else if (off == 0x04u) fchAddr_ = val;
            else if (off == 0x05u) fchD0_ = val;
            else if (off == 0x06u) fchD1_ = val;
        }
    }

    std::uint8_t handleIoRead(std::uint16_t port) {
        if (port == 0x66u) {
            return ecObf_ ? 0x01u : 0x00u; // IBF always clear; OBF when ready
        }
        if (port == 0x62u) {
            ecObf_ = false;
            return ecOutByte_;
        }
        if (port == 0x2fu) {
            const auto it = sioCr_.find(sioCrIdx_);
            return (it != sioCr_.end()) ? it->second : 0u;
        }
        if (port == 0x0296u) {
            if (hwmIdx_ == 0x4eu) return hwmBank_;
            hwmReadLog.push_back(std::make_pair(hwmBank_, hwmIdx_));
            return getHwmReg(hwmBank_, hwmIdx_);
        }
        if (altSmbIoBase_ != 0u && port >= altSmbIoBase_ &&
            port <= static_cast<std::uint16_t>(altSmbIoBase_ + 0x0du)) {
            ++altSmbIoCount;
            const std::uint8_t off = static_cast<std::uint8_t>(port - altSmbIoBase_);
            if (off == 0x00u) return smbSts_;
            if (off == 0x02u) return smbCnt_;
            if (off == 0x03u) return smbCmd_;
            if (off == 0x04u) return smbAddr_;
            if (off == 0x05u) return smbD0_;
            if (off == 0x06u) return smbD1_;
        }
        if (port >= 0xefa0u && port <= 0xefadu) {
            ++intelSmbIoCount;
            const std::uint8_t off = static_cast<std::uint8_t>(port - 0xefa0u);
            if (off == 0x00u) return smbSts_;
            if (off == 0x02u) return smbCnt_;
            if (off == 0x03u) return smbCmd_;
            if (off == 0x04u) return smbAddr_;
            if (off == 0x05u) return smbD0_;
            if (off == 0x06u) return smbD1_;
        }
        if (port >= 0x0b00u && port <= 0x0b0du) {
            ++fchSmbIoCount;
            if (fchSmbForceBusError) return 0xffu;
            const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0b00u);
            if (off == 0x00u) return fchSts_;
            if (off == 0x02u) return fchCnt_;
            if (off == 0x03u) return fchCmd_;
            if (off == 0x04u) return fchAddr_;
            if (off == 0x05u) return fchD0_;
            if (off == 0x06u) return fchD1_;
        }
        return 0u;
    }

    std::uint8_t ecBank_;
    std::uint8_t ecCmd_;
    EcState ecState_;
    std::uint8_t ecReg_;
    std::uint8_t ecOutByte_;
    bool ecObf_;
    std::map<std::uint16_t, std::uint8_t> ecRam_;
    std::map<std::uint16_t, std::uint8_t> vclampMux_;
    std::map<std::uint8_t, std::array<std::uint8_t, 8> > ecBank4Rails_;
    std::string cpuidVendor_;

    std::set<std::uint8_t> ecSmbPresent_;
    std::map<std::uint8_t, std::uint8_t> ecSmbPage_;
    std::map<std::uint8_t, std::uint16_t> ecSmbMfrSub_;
    std::map<std::uint32_t, std::uint8_t> ecSmbBytes_;
    std::map<std::uint32_t, std::uint16_t> ecSmbWords_;
    std::map<std::uint32_t, std::vector<std::uint8_t> > ecSmbBlocks_;
    std::map<std::uint32_t, std::uint32_t> mfrDwords_;

    std::set<std::uint8_t> mbSmbPresent_;
    std::map<std::uint8_t, std::uint8_t> mbSmbPage_;
    std::map<std::uint32_t, std::uint8_t> mbSmbBytes_;
    std::map<std::uint32_t, std::uint16_t> mbSmbWords_;

    std::set<std::uint8_t> fchSmbPresent_;
    std::map<std::uint8_t, std::uint8_t> fchSmbPage_;
    std::map<std::uint32_t, std::uint8_t> fchSmbBytes_;
    std::map<std::uint32_t, std::uint16_t> fchSmbWords_;

    int sioStage_;
    bool sioInEf_;
    std::uint8_t sioCrIdx_;
    std::uint8_t sioLdn_;
    std::map<std::uint8_t, std::uint8_t> sioCr_;
    std::uint8_t hwmIdx_;
    std::uint8_t hwmBank_;
    std::map<std::uint16_t, std::uint8_t> hwmRegs_;

    std::uint8_t smbSts_;
    std::uint8_t smbCnt_;
    std::uint8_t smbCmd_;
    std::uint8_t smbAddr_;
    std::uint8_t smbD0_;
    std::uint8_t smbD1_;

    std::uint8_t fchSts_;
    std::uint8_t fchCnt_;
    std::uint8_t fchCmd_;
    std::uint8_t fchAddr_;
    std::uint8_t fchD0_;
    std::uint8_t fchD1_;

    std::map<std::uint32_t, std::uint64_t> msrs_;
    std::map<std::uint32_t, std::uint32_t> pciRegs_;
    std::map<std::uint64_t, std::uint64_t> mmioRegs_;
};

class BorrowedBackend final : public HardwareBackend {
public:
    explicit BorrowedBackend(HardwareBackend &inner) : inner_(inner) {}
    Reply execute(const Request &r) override { return inner_.execute(r); }
    CpuIdReply cpuid(unsigned c, std::uint32_t l, std::uint32_t s) override { return inner_.cpuid(c, l, s); }
    Backend backend(Space s) const override { return inner_.backend(s); }
private:
    HardwareBackend &inner_;
};

std::string runCmd(MockD04HardwareBackend &hw,
                   const std::vector<std::string> &args,
                   int expectedCode,
                   unsigned &factoryCalls) {
    std::ostringstream out;
    const int rc = runR9D04Command(args, out, [&hw, &factoryCalls]() -> std::unique_ptr<HardwareBackend> {
        ++factoryCalls;
        return std::unique_ptr<HardwareBackend>(new BorrowedBackend(hw));
    });
    if (rc != expectedCode) {
        std::cerr << "UNEXPECTED EXIT CODE " << rc << " (expected " << expectedCode << ") for:";
        for (std::size_t i = 0; i < args.size(); ++i) std::cerr << ' ' << args[i];
        std::cerr << "\nOUTPUT: " << out.str() << std::endl;
    }
    assert(rc == expectedCode);
    return out.str();
}

void assertHas(const std::string &haystack, const std::string &needle) {
    if (haystack.find(needle) == std::string::npos) {
        std::cerr << "MISSING SUBSTRING: " << needle << "\nIN: " << haystack << std::endl;
        assert(false);
    }
}

// Helper to populate Vrm3701 telemetry registers on page `loop` of `addr`.
void seedVrm3701Telemetry(MockD04HardwareBackend &hw, std::uint8_t addr, std::uint8_t loop,
                          std::uint16_t rawVoutVid, std::uint16_t rawIoutLin11,
                          std::uint16_t rawPoutHalfW, std::uint16_t rawTempC,
                          std::uint16_t rawVin32mV, std::uint16_t rawIinA,
                          std::uint16_t rawPinHalfW) {
    hw.setEcSmbWord(addr, loop, 0x8bu, rawVoutVid);
    hw.setEcSmbWord(addr, loop, 0x8cu, rawIoutLin11);
    hw.setEcSmbWord(addr, loop, 0x96u, rawPoutHalfW);
    hw.setEcSmbWord(addr, loop, 0x8du, rawTempC);
    hw.setEcSmbWord(addr, loop, 0x88u, rawVin32mV);
    hw.setEcSmbWord(addr, loop, 0x89u, rawIinA);
    hw.setEcSmbWord(addr, loop, 0x97u, rawPinHalfW);
}

// ---------------------------------------------------------------------------
// Suite 1: Catalog Parity, Dispatch & Strict Arg Validation (ZERO factory!)
// ---------------------------------------------------------------------------
void testCatalogAndDispatchGuards() {
    assert(isR9D04Command("r9-vrm-monitor"));
    assert(isR9D04Command("r9-board-vrm"));
    assert(!isR9D04Command("r9-rw-debug"));
    assert(!isR9D04Command(""));

    const char *help = r9D04HelpAppendix();
    assert(help != nullptr);
    assertHas(help, "r9-vrm-monitor");
    assertHas(help, "r9-board-vrm");

    const std::vector<const R9ParityEntry *> d04 = listR9ParityByDomain("D04");
    assert(d04.size() == 2u);
    assert(d04[0]->cliCommand == "r9-vrm-monitor");
    assert(d04[0]->cliSubcommands.size() == 5u);
    assert(d04[1]->cliCommand == "r9-board-vrm");
    assert(d04[1]->cliSubcommands.size() == 12u);

    MockD04HardwareBackend hw;
    unsigned calls = 0u;

    // Invalid invocations -> exit 2, ZERO factory() calls!
    const std::vector<std::vector<std::string> > badCases = {
        {},
        {"unknown-cmd"},
        {"r9-vrm-monitor"},
        {"r9-vrm-monitor", "bogus"},
        {"r9-vrm-monitor", "vrmread", "--unknown-flag"},
        {"r9-vrm-monitor", "vrmread", "extra-pos"},
        {"r9-vrm-monitor", "vrmread", "--vrm-type", "invalid"},
        {"r9-vrm-monitor", "vrmread", "--mode", "bogus"},
        {"r9-vrm-monitor", "vrmread-am5", "--mode", "bogus"},
        {"r9-vrm-monitor", "vrmread-free", "--mode", "bogus"},
        {"r9-vrm-monitor", "vrmread-ecram", "--mode", "bogus"},
        {"r9-vrm-monitor", "vrmread-free", "--loops", "0,5"},
        {"r9-vrm-monitor", "vrmread-free", "--loops", "0,1", "--names", "OnlyOne"},
        {"r9-vrm-monitor", "vrmread-ecram", "--rails", "0,1", "--names", "OnlyOne"},
        {"r9-board-vrm"},
        {"r9-board-vrm", "bogus"},
        {"r9-board-vrm", "asusvrm", "--apply"},
        {"r9-board-vrm", "asusvrm", "--amd", "--intel"},
        {"r9-board-vrm", "vclamp", "--amd", "--intel"},
        {"r9-board-vrm", "vclamp", "--amd", "--arl"},
        {"r9-board-vrm", "vclamp", "--co-mitigator-mv", "100"},
        {"r9-board-vrm", "vclamp", "--intel", "--co-mitigator-mv", "100", "--apply"},
        {"r9-board-vrm", "vclamp", "--arl", "--co-mitigator-mv", "100", "--apply"},
        {"r9-board-vrm", "vclamp", "--vmin-mv", "900", "--ceil-low-mv", "1200", "--apply"},
        {"r9-board-vrm", "vlatch", "--start", "--stop", "--apply"},
        {"r9-board-vrm", "vlatch", "--apply"},
        {"r9-board-vrm", "dos", "--current-a", "300", "--apply"},
        {"r9-board-vrm", "dos", "--apply"},
        {"r9-board-vrm", "heavy-dos", "--apply"},
        {"r9-board-vrm", "ring-dos", "--low-ratio", "notanint", "--apply"},
        {"r9-board-vrm", "dyn-edc", "--slot", "3"},
        {"r9-board-vrm", "dyn-edc", "--action", "1", "--v1", "-10", "--apply"},
        {"r9-board-vrm", "fan-read", "--all", "--channel", "0"},
        {"r9-board-vrm", "fan-read", "--channel", "7"},
        {"r9-board-vrm", "fan-read", "--apply"},
        {"r9-board-vrm", "fan-apply", "--apply"},
        {"r9-board-vrm", "fan-apply", "--pwm", "1,2,3", "--apply"},
        {"r9-board-vrm", "adl-mb", "--apply"},
        {"r9-board-vrm", "arl-mb", "--apply"},
        {"r9-board-vrm", "nvl-mb", "--vzedc", "--tuners"},
        {"r9-board-vrm", "nvl-mb", "--apply"}
    };
    for (std::size_t i = 0; i < badCases.size(); ++i) {
        (void)runCmd(hw, badCases[i], 2, calls);
        assert(calls == 0u);
    }

    // Read-only --apply rejection across ALL 5 r9-vrm-monitor subcommands!
    const char *const kMonSubs[5] = {
        "vrmread", "vrmread-am5", "vrmread-free", "vrmread-ecram", "vrmzenith"
    };
    for (std::size_t i = 0; i < 5u; ++i) {
        const std::string out = runCmd(hw, {"r9-vrm-monitor", kMonSubs[i], "--apply"}, 2, calls);
        assert(calls == 0u);
        assertHas(out, "\"read_only\":true");
        assertHas(out, "\"hardware_accessed\":false");
    }

    // Missing --apply gate on EVERY mutable r9-board-vrm subcommand -> exit 2, ZERO factory()!
    const std::vector<std::vector<std::string> > missingApply = {
        {"r9-board-vrm", "asusvrm", "--vcore-mv", "1250"},
        {"r9-board-vrm", "asusvrm", "--disable-ocp"},
        {"r9-board-vrm", "vclamp", "--vmin-mv", "900"},
        {"r9-board-vrm", "vclamp", "--dynamic", "--ceil-low-mv", "1200"},
        {"r9-board-vrm", "vlatch", "--start"},
        {"r9-board-vrm", "vlatch", "--stop"},
        {"r9-board-vrm", "vlatch", "--close"},
        {"r9-board-vrm", "dos", "--current-a", "80"},
        {"r9-board-vrm", "heavy-dos", "--current-a", "300"},
        {"r9-board-vrm", "ring-dos", "--low-ratio", "42"},
        {"r9-board-vrm", "dyn-edc", "--slot", "0", "--enable", "true"},
        {"r9-board-vrm", "fan-apply", "--channel", "0", "--duty", "128"},
        {"r9-board-vrm", "adl-mb", "--vcore-mv", "1250"},
        {"r9-board-vrm", "arl-mb", "--1v8-soc-mv", "1850"},
        {"r9-board-vrm", "nvl-mb", "--vcore-mv", "1300"},
        {"r9-board-vrm", "nvl-mb", "--tuners", "--cu-die0-vboost", "10"},
        {"r9-board-vrm", "nvl-mb", "--vrm-module", "--vmin-mv", "700"}
    };
    for (std::size_t i = 0; i < missingApply.size(); ++i) {
        const std::string out = runCmd(hw, missingApply[i], 2, calls);
        assert(calls == 0u);
        assertHas(out, "--apply");
    }

    // Null BackendFactory -> exit 3 cleanly!
    {
        std::ostringstream out;
        const int rc = runR9D04Command({"r9-board-vrm", "dos"}, out, BackendFactory());
        assert(rc == 3);
        assertHas(out.str(), "\"ok\":false");
    }

    ++gSuitesPassed;
}

// ---------------------------------------------------------------------------
// Suite 2: r9-vrm-monitor (All 5 Subcommands — Live + Offline Captures)
// ---------------------------------------------------------------------------
void testVrmMonitorAllSubcommands() {
    MockD04HardwareBackend hw;
    unsigned calls = 0u;

    // 1. vrmread (live Vrm3701 auto-probed via checkVrm: MFR_ID 0x5254 -> 0x17)
    hw.setEcSmbWord(0x40u, 0u, 0x99u, 0x5254u);
    // Vout = 200*5 + 245 = 1245 mV; Iout = LINEAR11(exp=0, mant=80 -> 0x0050) = 80 A;
    // Pout = 200*0.5 = 100 W; Temp = 52 C; Vin = 375*32 = 12000 mV; Iin = 9 A; Pin = 220*0.5 = 110 W
    seedVrm3701Telemetry(hw, 0x40u, 0u, 200u, 0x0050u, 200u, 52u, 375u, 9u, 220u);
    {
        const std::string out = runCmd(hw, {"r9-vrm-monitor", "vrmread"}, 0, calls);
        assert(calls == 1u);
        assertHas(out, "\"vrm_code\":\"0x17\"");
        assertHas(out, "\"vout_mv\":1245");
        assertHas(out, "\"iout_a\":80");
        assertHas(out, "\"pout_w\":100");
        assertHas(out, "\"temp_c\":52");
        assertHas(out, "\"vin_mv\":12000");
        assert(hw.stopEcCount == hw.startEcCount);
    }

    // vrmread --ecram (ADL_VRM_ECRAM path)
    hw.setEcBe16(4u, 0x1bu, 1310u);
    hw.setEcBe16(4u, 0x19u, 60u);
    hw.setEcBe16(4u, 0x1du, 90u);
    hw.setEcByte(4u, 0x18u, 48u);
    {
        const std::string out = runCmd(hw, {"r9-vrm-monitor", "vrmread", "--ecram"}, 0, calls);
        assertHas(out, "\"uses_adl_ecram\":true");
        assertHas(out, "\"vout_mv\":1310");
        assertHas(out, "\"synthetic_input\":true");
        assertHas(out, "\"vin_mv\":12000");
    }

    // vrmread --vrm-code 0 -> -ENODEV (exit 3), NEVER calls exit(0)!
    {
        const std::string out = runCmd(hw, {"r9-vrm-monitor", "vrmread", "--vrm-code", "0"}, 3, calls);
        assertHas(out, "\"ok\":false");
        assertHas(out, "refused exit(0)");
    }

    // 2. vrmread-am5 (4 columns: VCore/VSOC on 0x40 + VMisc@0xc2 + VDDIO@0x60 on AMD FCH-SMB 0x0b00)
    seedVrm3701Telemetry(hw, 0x40u, 1u, 171u, 0x0028u, 80u, 44u, 375u, 4u, 90u); // VSOC: 171*5+245=1100mV
    hw.setEcSmbWord(0xc2u, 0u, 0x8bu, 950u); // VMisc
    hw.setPciReg(0u, 0x14u, 0u, 0x00u, 0x790b1022u);
    hw.setMmio32(0xfed80300u, 0x00000b00u);
    hw.setFchSmbWord(0x60u, 0u, 0x8bu, 1200u); // VDDIO on AMD FCH-SMB (never Intel 0xefa0!)
    hw.intelSmbIoCount = 0;
    {
        const std::string out = runCmd(hw, {"r9-vrm-monitor", "vrmread-am5", "--vrm-type", "vrm3701"}, 0, calls);
        assert(hw.intelSmbIoCount == 0);
        assertHas(out, "\"vmisc_model\":\"0x08f8\"");
        assertHas(out, "\"vddio_model\":\"0x0788\"");
        assertHas(out, "\"name\":\"VCore\"");
        assertHas(out, "\"name\":\"VSOC\"");
        assertHas(out, "\"name\":\"VMisc\"");
        assertHas(out, "\"name\":\"VDDIO\"");
        assertHas(out, "\"vout_mv\":1100");
        assertHas(out, "\"vout_mv\":950");
        assertHas(out, "\"vout_mv\":1200");
    }
    hw.clearPciRegs();
    hw.clearMmioRegs();

    // 3. vrmread-free (2-loop + 4-loop)
    seedVrm3701Telemetry(hw, 0x40u, 2u, 151u, 0x0014u, 40u, 41u, 375u, 2u, 44u); // Loop2: 151*5+245=1000mV
    hw.setEcSmbWord(0x46u, 3u, 0x8bu, 880u); // 4th loop on Vrm2308@0x46
    {
        const std::string out = runCmd(hw, {
            "r9-vrm-monitor", "vrmread-free",
            "--loops", "0,1,2", "--names", "VCore,GT,VCCSA", "--vrm-type", "vrm3701"
        }, 0, calls);
        assertHas(out, "\"uses_4loop\":true");
        assertHas(out, "\"channel_count\":3");
        assertHas(out, "\"name\":\"VCCSA\"");
        assertHas(out, "\"vout_mv\":1000");
    }
    {
        const std::string out = runCmd(hw, {
            "r9-vrm-monitor", "vrmread-free",
            "--loops", "0,1", "--names", "RailA,RailB", "--vrm-type", "vrm3701"
        }, 0, calls);
        assertHas(out, "\"uses_4loop\":false");
        assertHas(out, "\"channel_count\":2");
    }

    // 4. vrmread-ecram (VRM_ECRAM 16-bit BE temp at 0x17..0x18, no input metrics)
    hw.setEcBe16(4u, 0x1bu, 1275u);
    hw.setEcBe16(4u, 0x19u, 95u);
    hw.setEcBe16(4u, 0x1du, 121u);
    hw.setEcBe16(4u, 0x17u, 57u);
    {
        const std::string out = runCmd(hw, {
            "r9-vrm-monitor", "vrmread-ecram", "--rails", "0,1", "--names", "Core0,Core1"
        }, 0, calls);
        assertHas(out, "\"rail_count\":2");
        assertHas(out, "\"name\":\"Core0\"");
        assertHas(out, "\"vout_mv\":1275");
        assertHas(out, "\"temp_c\":57");
        assertHas(out, "\"has_input_metrics\":false");
    }

    // 5. vrmzenith (Core@0x80 + SOC@0x44)
    hw.setEcSmbWord(0x80u, 0u, 0x8bu, 1340u);
    hw.setEcSmbWord(0x44u, 0u, 0x8bu, 1080u);
    {
        const std::string out = runCmd(hw, {"r9-vrm-monitor", "vrmzenith"}, 0, calls);
        assertHas(out, "\"soc_address\":\"0x44\"");
        assertHas(out, "\"poll_interval_ms\":3000");
        assertHas(out, "\"name\":\"Core\"");
        assertHas(out, "\"vout_mv\":1340");
        assertHas(out, "\"name\":\"SOC\"");
        assertHas(out, "\"vout_mv\":1080");
    }

    // Offline --capture for ALL 5 r9-vrm-monitor subcommands (ZERO factory calls!)
    const char *const kCapSubs[5] = {
        "vrmread", "vrmread-am5", "vrmread-free", "vrmread-ecram", "vrmzenith"
    };
    const char *const kCapActs[5] = {
        "vrmread", "vrmread-am5", "vrmread-free", "vrmread-free-ecram", "vrmzenith"
    };
    for (std::size_t i = 0; i < 5u; ++i) {
        const std::string json =
            std::string("{\"schema\":1,\"board\":\"global\",\"pci_vendor\":32902,\"action\":\"") +
            kCapActs[i] +
            "\",\"inputs\":{\"vout_mv\":1320,\"iout_a\":55,\"pout_w\":90,\"temp_c\":46}}";
        ScopedTempFile f(std::string("d04_mon_cap_") + std::to_string(i) + ".json", json);
        unsigned capCalls = 0u;
        const std::string out = runCmd(hw, {"r9-vrm-monitor", kCapSubs[i], "--capture", f.path()}, 0, capCalls);
        assert(capCalls == 0u);
        assertHas(out, "\"offline\":true");
        assertHas(out, "\"hardware_accessed\":false");
        assertHas(out, "1320mv");
    }

    // Mismatched capture action -> exit 3, ZERO factory calls!
    {
        ScopedTempFile badCap("d04_mismatch_cap.json",
            "{\"schema\":1,\"board\":\"global\",\"pci_vendor\":32902,\"action\":\"dos\",\"inputs\":{}}");
        unsigned capCalls = 0u;
        const std::string out = runCmd(hw, {"r9-vrm-monitor", "vrmread", "--capture", badCap.path()}, 3, capCalls);
        assert(capCalls == 0u);
        assertHas(out, "does not match");
    }

    ++gSuitesPassed;
}

// ---------------------------------------------------------------------------
// Suite 3: r9-board-vrm Clusters 2 & 3 (asusvrm, vclamp, vlatch, dos, heavy-dos, ring-dos, dyn-edc)
// ---------------------------------------------------------------------------
void testBoardVrmClusters2And3() {
    MockD04HardwareBackend hw;
    unsigned calls = 0u;

    // --- 1. asusvrm ---
    hw.setEcSmbWord(0x80u, 0u, 0x21u, 1285u); // Vrm2308 target vcore
    hw.setEcSmbByte(0x74u, 0u, 0x15u, 221u);  // vrm1103 DRAM AB: 221*5+245 = 1350 mV
    hw.setEcSmbByte(0x74u, 0u, 0x07u, 0u);
    hw.setEcSmbByte(0x76u, 0u, 0x15u, 231u);  // vrm1103 DRAM CD: 231*5+245 = 1400 mV
    hw.setEcSmbByte(0x76u, 0u, 0x07u, 0u);
    {
        const std::string out = runCmd(hw, {
            "r9-board-vrm", "asusvrm", "--vrm-type", "vrm2308", "--mobo", "ROG ZENITH II"
        }, 0, calls);
        assertHas(out, "\"zenith_controls_visible\":true");
        assertHas(out, "\"vcore_mv\":1285");
        assertHas(out, "\"dram_ab_mv\":1350");
        assertHas(out, "\"dram_cd_mv\":1400");
    }
    {
        const std::string out = runCmd(hw, {
            "r9-board-vrm", "asusvrm", "--vrm-type", "vrm2308", "--mobo", "ROG ZENITH II",
            "--vcore-mv", "1315", "--loadline", "5", "--disable-ocp",
            "--dram-ab-mv", "1450", "--dram-cd-mv", "1500", "--max-zenith-ocp", "--apply"
        }, 0, calls);
        assertHas(out, "\"applied\":true");
        assert(hw.getEcSmbWord(0x80u, 0u, 0x21u) == 1315u);
        assert(hw.getEcSmbWord(0x80u, 0u, 0xe0u) == 5u);
        assert(hw.getEcSmbByte(0x74u, 0u, 0x15u) == 241u); // (1450-245)/5
        assert((hw.getEcSmbByte(0x74u, 0u, 0x25u) & 0x3cu) == 0x3cu);
        assert((hw.getEcSmbByte(0x76u, 0u, 0x25u) & 0x3cu) == 0x3cu);
    }

    // --- 2. vclamp (static v_clamp2 Intel + v_clamp3 ARL + dynamic) ---
    {
        const std::string out = runCmd(hw, {
            "r9-board-vrm", "vclamp", "--vmin-mv", "900", "--vmax-mv", "1350",
            "--enable", "true", "--apply"
        }, 0, calls);
        assertHas(out, "\"applied\":true");
        const std::string rd = runCmd(hw, {"r9-board-vrm", "vclamp", "--cpu", "0"}, 0, calls);
        assertHas(rd, "\"vmin_mv\":900");
        assertHas(rd, "\"vmax_mv\":1350");
        assertHas(rd, "\"enable_static\":true");
        assertHas(rd, "\"intel_pkg_temp_c\":65");
    }
    {
        hw.vclampMuxEnabled = true;
        // BUG-05: v_clamp3 static apply MUST call disable_dynamic() first (clear EC[1,0x89] b0)!
        hw.setEcByte(1u, 0x89u, 0x03u);
        const std::string out = runCmd(hw, {
            "r9-board-vrm", "vclamp", "--arl", "--vmin-mv", "850.25", "--vmax-mv", "1375.5", "--apply"
        }, 0, calls);
        assertHas(out, "\"is_arl_vclamp3\":true");
        assertHas(out, "\"applied\":true");
        assert(hw.getEcByte(1u, 0x89u) == 0x02u);
        assert(hw.getEcBe16(1u, 0x87u) == static_cast<std::uint16_t>(850.25 * 4.0));
        const std::string rdArl = runCmd(hw, {"r9-board-vrm", "vclamp", "--arl"}, 0, calls);
        assertHas(rdArl, "\"vmin_mv\":850.25");
        assertHas(rdArl, "\"vmax_mv\":1375.5");
    }
    {
        const std::string out = runCmd(hw, {
            "r9-board-vrm", "vclamp", "--dynamic", "--bank1-base", "0x00",
            "--ceil-low-mv", "1300", "--ceil-high-mv", "1200", "--ceil-cold-c", "40", "--ceil-hot-c", "85",
            "--floor-low-mv", "950", "--floor-high-mv", "850", "--floor-cold-c", "40", "--floor-hot-c", "85",
            "--enable", "true", "--apply"
        }, 0, calls);
        assertHas(out, "\"mode\":\"dynamic\"");
        assertHas(out, "\"enable_dynamic\":true");
        const std::string rd = runCmd(hw, {
            "r9-board-vrm", "vclamp", "--dynamic", "--bank1-base", "0x00"
        }, 0, calls);
        assertHas(rd, "\"ceil_low_mv\":1300");
        assertHas(rd, "\"ceil_high_mv\":1200");
        assertHas(rd, "\"floor_low_mv\":950");
        assertHas(rd, "\"floor_high_mv\":850");
        hw.vclampMuxEnabled = false;
    }
    // BUG-05: AMD v_clamp2 (--bank1-base 0x12) MUST NEVER corrupt EC[1,0x9B] (ringdos::sleepThreads)!
    {
        hw.setEcByte(1u, 0x9bu, 0xaau);
        const std::string enOut = runCmd(hw, {
            "r9-board-vrm", "vclamp", "--dynamic", "--bank1-base", "0x12",
            "--ceil-low-mv", "1250", "--ceil-high-mv", "1350", "--ceil-cold-c", "40", "--ceil-hot-c", "80",
            "--enable", "true", "--apply"
        }, 0, calls);
        assertHas(enOut, "\"enable_dynamic\":true");
        assert(hw.getEcByte(1u, 0x9bu) == 0xaau);
        const std::string disOut = runCmd(hw, {
            "r9-board-vrm", "vclamp", "--dynamic", "--bank1-base", "0x12",
            "--enable", "false", "--apply"
        }, 0, calls);
        assertHas(disOut, "\"enable_dynamic\":false");
        assert(hw.getEcByte(1u, 0x9bu) == 0xaau);
        const std::string rdDis = runCmd(hw, {
            "r9-board-vrm", "vclamp", "--dynamic", "--bank1-base", "0x12"
        }, 0, calls);
        assertHas(rdDis, "\"enable_dynamic\":false");
    }
    // D04-03: AMD dynamic VClamp accepts --co-mitigator-mv and writes EC[3, 0x3A..0x3B]
    {
        hw.setEcBe16(3u, 0x3au, 0u);
        const std::string coDyn = runCmd(hw, {
            "r9-board-vrm", "vclamp", "--amd", "--dynamic", "--bank1-base", "0x12",
            "--ceil-low-mv", "1250", "--ceil-high-mv", "1350", "--ceil-cold-c", "40", "--ceil-hot-c", "80",
            "--co-mitigator-mv", "125", "--enable", "true", "--apply"
        }, 0, calls);
        assertHas(coDyn, "\"applied\":true");
        assertHas(coDyn, "\"co_mitigator_mv\":125");
        assert(hw.getEcBe16(3u, 0x3au) == 20u); // 125 / 6.25
    }

    // --- 3. vlatch ---
    hw.setEcBe16(1u, 0x65u, 224u); // VMax = 1400 mV
    hw.setEcBe16(1u, 0x67u, 176u); // VMin = 1100 mV
    {
        const std::string rd = runCmd(hw, {"r9-board-vrm", "vlatch"}, 0, calls);
        assertHas(rd, "\"vmax_mv\":1400");
        assertHas(rd, "\"vmin_mv\":1100");
        assertHas(rd, "\"pk_to_pk_mv\":300");

        const std::string st = runCmd(hw, {"r9-board-vrm", "vlatch", "--start", "--apply"}, 0, calls);
        assertHas(st, "\"state\":\"started\"");
        assert(hw.getEcByte(1u, 0x64u) == 1u);

        const std::string cl = runCmd(hw, {"r9-board-vrm", "vlatch", "--close", "--apply"}, 0, calls);
        assertHas(cl, "\"state\":\"closed\"");
        assert(hw.getEcByte(1u, 0x64u) == 0u);
    }

    // --- 4. dos ---
    {
        const std::string wr = runCmd(hw, {
            "r9-board-vrm", "dos", "--current-a", "75", "--temp-c", "80", "--hyst", "4", "--apply"
        }, 0, calls);
        assertHas(wr, "\"applied\":true");
        assert(hw.getEcByte(1u, 0x82u) == 1u); // commit strobe
        const std::string rd = runCmd(hw, {"r9-board-vrm", "dos"}, 0, calls);
        assertHas(rd, "\"current_a\":75");
        assertHas(rd, "\"temp_c\":80");
        assertHas(rd, "\"hyst\":4");
    }

    // --- 5. heavy-dos ---
    {
        const std::string wr = runCmd(hw, {
            "r9-board-vrm", "heavy-dos", "--current-a", "360", "--temp-c", "88",
            "--hyst", "3", "--dyn-co", "true", "--peak-a", "450", "--vrm-type", "vrm2308", "--apply"
        }, 0, calls);
        assertHas(wr, "\"applied\":true");
        assert(hw.getEcSmbWord(0x80u, 0u, 0xe2u) == 450u);
        const std::string rd = runCmd(hw, {
            "r9-board-vrm", "heavy-dos", "--vrm-type", "vrm2308"
        }, 0, calls);
        assertHas(rd, "\"current_a\":360");
        assertHas(rd, "\"temp_c\":88");
        assertHas(rd, "\"dyn_co\":true");
        assertHas(rd, "\"peak_a\":450");
    }

    // --- 6. ring-dos ---
    hw.setEcByte(1u, 0x98u, 99u); // Sentinel test: --current-a default must NOT overwrite EC[1,0x98]
    {
        const std::string wr = runCmd(hw, {
            "r9-board-vrm", "ring-dos", "--e-cores", "16", "--p-threads", "16", "--ht-enabled", "true",
            "--current-a", "default", "--low-ratio", "43", "--high-ratio", "49",
            "--sleep-threads", "0", "--low-mv", "1120", "--high-mv", "1260", "--apply"
        }, 0, calls);
        assertHas(wr, "\"applied\":true");
        assertHas(wr, "\"sleep_threads\":32");
        assert(hw.getEcByte(1u, 0x98u) == 99u); // preserved!
        const std::string rd = runCmd(hw, {
            "r9-board-vrm", "ring-dos", "--e-cores", "16", "--p-threads", "16"
        }, 0, calls);
        assertHas(rd, "\"low_ratio\":43");
        assertHas(rd, "\"high_ratio\":49");
        assertHas(rd, "\"low_mv\":1120");
        assertHas(rd, "\"high_mv\":1260");
    }

    // --- 7. dyn-edc (Action 0x0a CCD priority with -224 bias!) ---
    hw.setEcByte(1u, 0xc5u, 2u); // Live level 2
    {
        const std::string wr = runCmd(hw, {
            "r9-board-vrm", "dyn-edc", "--slot", "1", "--enable", "true",
            "--cond", "2", "--action", "10", "--t1", "75", "--t2", "90",
            "--v1", "-25", "--v2", "-10", "--v3", "0", "--apply"
        }, 0, calls);
        assertHas(wr, "\"applied\":true");
        assert(hw.getEcBe16(1u, 0xd0u) == 199u); // -25 + 224 = 199
        const std::string rd = runCmd(hw, {"r9-board-vrm", "dyn-edc", "--slot", "1"}, 0, calls);
        assertHas(rd, "\"enable\":true");
        assertHas(rd, "\"action\":10");
        assertHas(rd, "\"v1\":-25");
        assertHas(rd, "\"v2\":-10");
        assertHas(rd, "\"level_label\":\"Current Level: 2\"");
    }

    // Offline captures for ALL Clusters 2 & 3 subcommands (ZERO factory calls!)
    {
        ScopedTempFile fAsus("d04_asus_cap.json",
            "{\"schema\":1,\"board\":\"global\",\"pci_vendor\":32902,\"action\":\"asusvrm\",\"inputs\":{}}");
        ScopedTempFile fVc2("d04_vc2_cap.json",
            "{\"schema\":1,\"board\":\"global\",\"pci_vendor\":32902,\"action\":\"v-clamp2\",\"inputs\":{}}");
        ScopedTempFile fVc3("d04_vc3_cap.json",
            "{\"schema\":1,\"board\":\"arl\",\"pci_vendor\":32902,\"action\":\"v-clamp3\",\"inputs\":{}}");
        ScopedTempFile fVlatch("d04_vlatch_cap.json",
            "{\"schema\":1,\"board\":\"global\",\"pci_vendor\":32902,\"action\":\"vlatch-read\","
            "\"inputs\":{\"vmax_raw\":200,\"vmin_raw\":160}}");
        ScopedTempFile fDos("d04_dos_cap.json",
            "{\"schema\":1,\"board\":\"global\",\"pci_vendor\":32902,\"action\":\"dos\",\"inputs\":{}}");
        ScopedTempFile fHdos("d04_hdos_cap.json",
            "{\"schema\":1,\"board\":\"global\",\"pci_vendor\":32902,\"action\":\"heavy-dos\",\"inputs\":{}}");
        ScopedTempFile fRdos("d04_rdos_cap.json",
            "{\"schema\":1,\"board\":\"global\",\"pci_vendor\":32902,\"action\":\"ringdos\",\"inputs\":{}}");
        ScopedTempFile fEdc("d04_edc_cap.json",
            "{\"schema\":1,\"board\":\"global\",\"pci_vendor\":32902,\"action\":\"dyn-edc\",\"inputs\":{}}");

        unsigned capCalls = 0u;
        assertHas(runCmd(hw, {"r9-board-vrm", "asusvrm", "--capture", fAsus.path()}, 0, capCalls), "\"offline\":true");
        assertHas(runCmd(hw, {"r9-board-vrm", "vclamp", "--capture", fVc2.path()}, 0, capCalls), "\"action\":\"v-clamp2\"");
        assertHas(runCmd(hw, {"r9-board-vrm", "vclamp", "--capture", fVc3.path()}, 0, capCalls), "\"action\":\"v-clamp3\"");
        const std::string outVl = runCmd(hw, {"r9-board-vrm", "vlatch", "--capture", fVlatch.path()}, 0, capCalls);
        assertHas(outVl, "1250mv");
        assertHas(outVl, "1000mv");
        assertHas(runCmd(hw, {"r9-board-vrm", "dos", "--capture", fDos.path()}, 0, capCalls), "\"offline\":true");
        assertHas(runCmd(hw, {"r9-board-vrm", "heavy-dos", "--capture", fHdos.path()}, 0, capCalls), "\"offline\":true");
        assertHas(runCmd(hw, {"r9-board-vrm", "ring-dos", "--capture", fRdos.path()}, 0, capCalls), "\"offline\":true");
        assertHas(runCmd(hw, {"r9-board-vrm", "dyn-edc", "--capture", fEdc.path()}, 0, capCalls), "\"offline\":true");
        assert(capCalls == 0u);
    }

    ++gSuitesPassed;
}

// ---------------------------------------------------------------------------
// Suite 4: r9-board-vrm Cluster 4 (fan-read, fan-apply, SIO exit_ef, .fan CSV)
// ---------------------------------------------------------------------------
void testBoardVrmFanControl() {
    MockD04HardwareBackend hw;
    unsigned calls = 0u;

    // BUG-01 ELF parity: Seed Channel 0 (bank 0x01) + real Bank 0 live telemetry (0x01 duty, 0x73 temp)
    hw.setHwmReg(0x00u, 0x01u, 128u); // Ch0 live duty ~50.2% (Bank 0 reg 0x01)
    hw.setHwmReg(0x01u, 0x00u, 0xa0u); // upper [7:5] must survive tempSrc[0] RMW
    hw.setHwmReg(0x01u, 0x1du, 0xc0u); // upper [7:5] must survive tempSrc[1] RMW
    hw.setHwmReg(0x01u, 0x1eu, 0xe0u); // upper [7:5] must survive tempSrc[2] RMW
    hw.setHwmReg(0x01u, 0x02u, 0x03u); // mode 0, tempTol=3 in [2:0]
    hw.setHwmReg(0x01u, 0x1fu, 0x01u); // temp comparator currently enabled
    hw.setHwmReg(0x01u, 0x36u, 0xfeu); // upper [7:1] must survive critDutyEnable b0 RMW
    hw.setHwmReg(0x01u, 0x38u, 0xf8u); // upper [7:3] must survive critTol RMW
    hw.setHwmReg(0x04u, 0xc0u, 0x05u);
    hw.setHwmReg(0x04u, 0xc1u, 0xdcu); // 1500 RPM
    hw.setHwmReg(0x00u, 0x73u, 42u);   // Ch0 live sourceTempC = 42 C (Bank 0 reg 0x73)

    // 1. fan-read single channel + SIO probe (also verifies BUG-02 AMD FCH port 0x022D = 0x03!)
    {
        hw.fchPciId = 0x14b51022u;
        hw.ioWriteLog.clear();
        const std::string rd = runCmd(hw, {"r9-board-vrm", "fan-read", "--channel", "0", "--probe"}, 0, calls);
        assertHas(rd, "\"hwm_port\":\"0x0295\"");
        assertHas(rd, "\"sio_vendor_supported\":true");
        assertHas(rd, "\"internal_name\":\"SYSFANOUT\"");
        assertHas(rd, "\"rpm\":1500");
        assertHas(rd, "\"source_temp_c\":42");
        assert(hw.efEnterCount > 0 && hw.efEnterCount == hw.efExitCount); // LQ-C4-01 fixed!
        bool saw022d = false;
        for (std::size_t i = 0; i < hw.ioWriteLog.size(); ++i) {
            if (hw.ioWriteLog[i].first == 0x022du && hw.ioWriteLog[i].second == 0x03u) saw022d = true;
        }
        assert(saw022d);
        hw.fchPciId = 0x80861234u;
    }

    // 2. fan-apply per-channel (verifies LQ-C4-02/03 + D04-02 no 0x09 on mode!=0 & 0x37 before 0x36 + D04-04 speed%)
    {
        hw.setHwmReg(0x01u, 0x09u, 0x55u); // sentinel must stay untouched when mode == 4!
        const std::string wr = runCmd(hw, {
            "r9-board-vrm", "fan-apply", "--channel", "0", "--mode", "4", "--duty", "200",
            "--temp-src0", "7", "--temp-src1", "11", "--temp-src2", "13",
            "--temp-comp", "false", "--pwm", "64,128,192,255", "--temp", "35,50,65,80",
            "--temp-tol", "5", "--crit-tol", "2", "--crit-temp", "90",
            "--step-up-time", "18", "--step-up-val", "9", "--step-down-time", "52", "--step-down-val", "3",
            "--crit-duty", "204", "--crit-duty-enable", "true", "--smart-fan4", "true", "--apply"
        }, 0, calls);
        assertHas(wr, "\"applied\":true");
        assertHas(wr, "\"step_up_speed_percent\":92");
        assertHas(wr, "\"step_down_speed_percent\":79");
        assert(hw.getHwmReg(0x01u, 0x00u) == 0xa7u); // tempSrc[0] RMW [4:0]
        assert(hw.getHwmReg(0x01u, 0x1du) == 0xcbu); // tempSrc[1] RMW [4:0]
        assert(hw.getHwmReg(0x01u, 0x1eu) == 0xedu); // tempSrc[2] RMW [4:0]
        assert(hw.getHwmReg(0x01u, 0x02u) == 0x45u); // mode 4 [7:4] + tempTol 5 [2:0]
        assert(hw.getHwmReg(0x01u, 0x1fu) == 0x00u); // comparator cleanly cleared!
        assert(hw.getHwmReg(0x01u, 0x09u) == 0x55u); // D04-02: mode != 0 does NOT write reg 0x09!
        assert(hw.getHwmReg(0x01u, 0x35u) == 90u);   // critTemp
        assert(hw.getHwmReg(0x01u, 0x38u) == 0xfau); // critTol RMW [2:0]
        assert(hw.getHwmReg(0x01u, 0x03u) == 18u);   // stepUpTime
        assert(hw.getHwmReg(0x01u, 0x04u) == 52u);   // stepDownTime
        assert(hw.getHwmReg(0x01u, 0x66u) == 0x93u); // stepUpVal [7:4]=9 | stepDownVal [3:0]=3
        assert(hw.getHwmReg(0x01u, 0x36u) == 0xffu); // critDutyEnable b0 RMW
        assert(hw.getHwmReg(0x01u, 0x37u) == 204u);  // critDuty
        assert(hw.efEnterCount == hw.efExitCount);

        // Mode 0 writes manual duty reg 0x09 cleanly
        const std::string wrMan = runCmd(hw, {
            "r9-board-vrm", "fan-apply", "--channel", "0", "--mode", "0", "--duty", "200", "--apply"
        }, 0, calls);
        assertHas(wrMan, "\"applied\":true");
        assert(hw.getHwmReg(0x01u, 0x09u) == 200u);
        assert((hw.getHwmReg(0x01u, 0x02u) >> 4) == 0u);

        // D04-02 regression: fan-apply --mode 4 WITHOUT --smart-fan4 true (from mode 0) MUST leave mode == 4!
        const std::string wrMode4Only = runCmd(hw, {
            "r9-board-vrm", "fan-apply", "--channel", "0", "--mode", "4", "--apply"
        }, 0, calls);
        assertHas(wrMode4Only, "\"applied\":true");
        assertHas(wrMode4Only, "\"smart_fan4_enable\":true");
        assert((hw.getHwmReg(0x01u, 0x02u) >> 4) == 4u);
    }

    // 2b. Ch6 live telemetry (Bank 0 0x29 duty + Bank 4 0xA0 temp + dummy 0x9E)
    {
        hw.setHwmReg(0x00u, 0x29u, 0x64u);
        hw.setHwmReg(0x04u, 0xa0u, 57u);
        hw.hwmReadLog.clear();
        const std::string rd6 = runCmd(hw, {"r9-board-vrm", "fan-read", "--channel", "6"}, 0, calls);
        assertHas(rd6, "\"source_temp_c\":57");
        bool sawDummy9e = false;
        for (std::size_t i = 0; i < hw.hwmReadLog.size(); ++i) {
            if (hw.hwmReadLog[i].first == 0x04u && hw.hwmReadLog[i].second == 0x9eu) sawDummy9e = true;
        }
        assert(sawDummy9e);
    }

    // 3. fan-read --all + 7x24 .fan CSV round-trip via fan-apply --fan-csv
    s02a::FanChannelSettings prof[7];
    for (int i = 0; i < 7; ++i) {
        prof[i].mode = 0u;
        prof[i].manualDuty = static_cast<std::uint8_t>(100 + i * 10);
        prof[i].temp[0] = 30u; prof[i].temp[1] = 50u; prof[i].temp[2] = 70u; prof[i].temp[3] = 85u;
        prof[i].pwm[0] = 80u;  prof[i].pwm[1] = 120u; prof[i].pwm[2] = 180u; prof[i].pwm[3] = 240u;
        prof[i].critTemp = 95u;
    }
    const std::string fanCsv = s02a::serializeFanProfileCsv(prof);
    {
        ScopedTempFile fCsv("d04_test_profile.fan", fanCsv);
        const std::string wr = runCmd(hw, {"r9-board-vrm", "fan-apply", "--fan-csv", fCsv.path(), "--apply"}, 0, calls);
        assertHas(wr, "\"channels_applied\":7");
        assert(hw.getHwmReg(0x0bu, 0x09u) == 160u); // Channel 6 (bank 0x0b) manualDuty

        const std::string rdAll = runCmd(hw, {"r9-board-vrm", "fan-read", "--all"}, 0, calls);
        assertHas(rdAll, "\"W_PUMP+2\"");
        assertHas(rdAll, "\"profile_csv\"");
    }

    // Invalid .fan CSV -> exit 2, ZERO factory calls!
    {
        ScopedTempFile badCsv("d04_bad_profile.fan", "1,2,3\n");
        unsigned badCalls = 0u;
        (void)runCmd(hw, {"r9-board-vrm", "fan-apply", "--fan-csv", badCsv.path(), "--apply"}, 2, badCalls);
        assert(badCalls == 0u);
    }

    // Offline --capture for fan-read and fan-apply (ZERO factory calls!)
    {
        std::string escapedCsv;
        for (std::size_t i = 0; i < fanCsv.size(); ++i) {
            if (fanCsv[i] == '\n') escapedCsv += "\\n";
            else escapedCsv += fanCsv[i];
        }
        ScopedTempFile fCap("d04_fan_cap.json",
            "{\"schema\":1,\"board\":\"global\",\"pci_vendor\":32902,\"action\":\"fan-control\","
            "\"inputs\":{\"csv\":\"" + escapedCsv + "\"}}");
        unsigned capCalls = 0u;
        const std::string out1 = runCmd(hw, {"r9-board-vrm", "fan-read", "--capture", fCap.path()}, 0, capCalls);
        const std::string out2 = runCmd(hw, {"r9-board-vrm", "fan-apply", "--capture", fCap.path()}, 0, capCalls);
        assert(capCalls == 0u);
        assertHas(out1, "\"offline\":true");
        assertHas(out1, "CHA_FAN1P");
        assertHas(out2, "\"offline\":true");
    }

    ++gSuitesPassed;
}

// ---------------------------------------------------------------------------
// Suite 5: r9-board-vrm Cluster 5 (adl-mb, arl-mb, nvl-mb + tuners/vrm-module/vzedc/.vro)
// ---------------------------------------------------------------------------
void testBoardVrmIntelMb() {
    MockD04HardwareBackend hw;
    unsigned calls = 0u;

    // Seed common EC-SMBus devices
    const std::uint8_t addrs[9] = {0x20u, 0x22u, 0x24u, 0x26u, 0x28u, 0x2au, 0x40u, 0x44u, 0x48u};
    for (std::size_t i = 0; i < 9u; ++i) hw.addEcSmbDevice(addrs[i]);
    hw.addEcSmbDevice(0x74u);
    hw.addEcSmbDevice(0x80u);
    const std::uint8_t mbAddrs[4] = {0x20u, 0x22u, 0x24u, 0x40u};
    for (std::size_t i = 0; i < 4u; ++i) hw.addMbSmbDevice(mbAddrs[i]);

    // --- 1. adl-mb ---
    hw.setEcSmbWord(0x44u, 0u, 0xe4u, 0x0020u); // Vrm2940 5 mV step
    hw.setEcSmbWord(0x44u, 0u, 0x21u, 311u - 49u); // 1555 -> let's use vid=211 -> 245+1055=1300
    hw.setEcSmbWord(0x44u, 0u, 0x21u, 211u);
    {
        const std::string wr = runCmd(hw, {
            "r9-board-vrm", "adl-mb", "--mobo", "ROG MAXIMUS Z690",
            "--vcore-mv", "1300", "--vccin-mv", "1400", "--mc-vddq-mv", "1350",
            "--tx-vddq-mv", "1250", "--v1p8-mv", "1850", "--vcore-ll", "5", "--vccin-ll", "4", "--apply"
        }, 0, calls);
        assertHas(wr, "\"applied\":true");
        assertHas(wr, "\"board_kind\":\"maximus\"");
        // BUG-07: Vrm2940 manual-enable bit 0 is on reg 0xE4 (NOT 0xE2!).
        assert((hw.getEcSmbWord(0x44u, 0u, 0xe4u) & 0x0021u) == 0x0021u);
        assert(hw.getEcSmbWord(0x44u, 0u, 0xe2u) == 0u);
        const std::string rd = runCmd(hw, {
            "r9-board-vrm", "adl-mb", "--mobo", "ROG MAXIMUS Z690"
        }, 0, calls);
        assertHas(rd, "\"tx_vddq_visible\":true");
        assertHas(rd, "\"vcore_mv\":1300");
        assertHas(rd, "\"vccin_mv\":1400");
        assertHas(rd, "\"mc_vddq_mv\":1350");
        assertHas(rd, "\"tx_vddq_mv\":1250");
        assertHas(rd, "\"vcore_ll\":5");
        assertHas(rd, "\"vccin_ll\":4");
    }

    // --- 2. arl-mb (verifies LQ-C5-06 fix: 1.8V_SOC writes (0x20,3), MC Volt writes (0x20,1)) ---
    {
        const std::string wr = runCmd(hw, {
            "r9-board-vrm", "arl-mb", "--vcore-mv", "1260", "--vccsa-mv", "1140",
            "--1v8-soc-mv", "1920", "--mc-volt-mv", "1180", "--vnnaon-mv", "780",
            "--vcore-ll", "4", "--vccsa-ll", "3", "--apply"
        }, 0, calls);
        assertHas(wr, "\"applied\":true");
        assert(hw.getEcSmbByte(0x20u, 0u, 3u) == 12u); // +120 mV -> 1920 mV (1.8V_SOC)
        assert(hw.getEcSmbByte(0x20u, 0u, 1u) == 8u);  // +80 mV  -> 1180 mV (MC Volt, NOT clobbered!)
        const std::string rd = runCmd(hw, {"r9-board-vrm", "arl-mb"}, 0, calls);
        assertHas(rd, "\"vcore_mv\":1260");
        assertHas(rd, "\"vccsa_mv\":1140");
        assertHas(rd, "\"rail_1v8_soc_mv\":1920");
        assertHas(rd, "\"mc_volt_mv\":1180");
        assertHas(rd, "\"vnnaon_mv\":780");
    }

    // --- 3. nvl-mb (0x8469 hide-6 + balanced EC arbitration + wr_svid_cmd + cascaded 1.8V_SOC) ---
    hw.setEcSmbWord(0x40u, 0u, 0x99u, 0x2502u); // checkvrm -> 0x16 (vrm0xb56)
    hw.setEcSmbWord(0x40u, 1u, 0x39u, 0x8469u); // New ELF hide-6 trigger!
    {
        const int stopBefore = hw.stopEcCount;
        const std::string rd = runCmd(hw, {"r9-board-vrm", "nvl-mb", "--maximus"}, 0, calls);
        assertHas(rd, "\"is_vrm_0xb56\":true");
        assertHas(rd, "\"hide_quiet_rails\":true");
        assertHas(rd, "\"probe_word_0x39\":\"0x8469\"");
        assertHas(rd, "lineEdit_18");
        assert(hw.stopEcCount > stopBefore);
        assert(hw.stopEcCount == hw.startEcCount); // LQ-C5-01 balanced EC arbitration!
    }
    // nvl-mb write on vrm1356 -> triggers wr_svid_cmd(0, 0x33, 0) + cascaded 1.8V_SOC!
    {
        hw.svidBlocks.clear();
        const std::string wr = runCmd(hw, {
            "r9-board-vrm", "nvl-mb", "--vrm-type", "vrm1356", "--vrm-code", "0x15",
            "--vcore-mv", "1320", "--1v8-soc-mv", "3100", "--vcore-ll", "5", "--vmax-mv", "1500", "--apply"
        }, 0, calls);
        assertHas(wr, "\"applied\":true");
        assert(hw.svidBlocks.size() == 1u);
        assert(hw.svidBlocks[0] == 0x00003300u); // {data=0, cmd=0x33, page=0, 0}
        assert(hw.getEcSmbByte(0x20u, 0u, 3u) == 0x6eu); // +1100 mV
        assert(hw.getEcSmbByte(0x22u, 0u, 2u) == 20u);   // +200 mV -> 3100 mV

        // D04-01 regression: targetMv=0 on vrm1356 writes kVOffset=0 ONLY (NO SVID 0x33!)
        hw.svidBlocks.clear();
        const std::string wrZero = runCmd(hw, {
            "r9-board-vrm", "nvl-mb", "--vrm-type", "vrm1356", "--vrm-code", "0x15",
            "--vcore-mv", "0", "--apply"
        }, 0, calls);
        assertHas(wrZero, "\"applied\":true");
        assert(hw.svidBlocks.empty());

        // D04-01 regression: non-zero targetMv on 0xb56 writes kTargetVcore (NO SVID 0x33!)
        hw.svidBlocks.clear();
        const std::string wrB56 = runCmd(hw, {
            "r9-board-vrm", "nvl-mb", "--vrm-type", "vrm1356", "--vrm-code", "0x16",
            "--vcore-mv", "1350", "--apply"
        }, 0, calls);
        assertHas(wrB56, "\"applied\":true");
        assert(hw.svidBlocks.empty());
    }
    // nvl-mb --tuners
    {
        const std::string wr = runCmd(hw, {
            "r9-board-vrm", "nvl-mb", "--tuners",
            "--cu-die0-enable", "true", "--hub-die-enable", "true",
            "--cu-die0-vboost", "15", "--hub-die-vboost", "-10", "--cu-die1-vboost", "5", "--apply"
        }, 0, calls);
        assertHas(wr, "\"mode\":\"nvl_tuners\"");
        assertHas(wr, "\"applied\":true");
        const std::string rd = runCmd(hw, {"r9-board-vrm", "nvl-mb", "--tuners"}, 0, calls);
        assertHas(rd, "\"cu_die0_enable\":true");
        assertHas(rd, "\"hub_die_enable\":true");
        assertHas(rd, "\"cu_die0_vboost\":15");
        assertHas(rd, "\"hub_die_vboost\":-10");
        assertHas(rd, "\"cu_die1_vboost\":5");
    }
    // nvl-mb --vrm-module (MFR 0xcd/0xce dword round-trip)
    {
        const std::string wr = runCmd(hw, {
            "r9-board-vrm", "nvl-mb", "--vrm-module",
            "--vmin-mv", "750", "--vmax-mv", "1450", "--gamer-ll-mohm", "1.25",
            "--iout-scale", "2", "--temp-scale", "1", "--slew-up", "6", "--slew-down", "3", "--apply"
        }, 0, calls);
        assertHas(wr, "\"mode\":\"nvl_vrm_module\"");
        assertHas(wr, "\"applied\":true");
        const std::string rd = runCmd(hw, {"r9-board-vrm", "nvl-mb", "--vrm-module"}, 0, calls);
        assertHas(rd, "\"vmin_mv\":750");
        assertHas(rd, "\"vmax_mv\":1450");
        assertHas(rd, "\"iout_scale_idx\":2");
        assertHas(rd, "\"temp_scale_idx\":1");
        assertHas(rd, "\"slew_up_idx\":6");
        assertHas(rd, "\"slew_down_idx\":3");
    }
    // nvl-mb --vzedc (MB_SMB + 11-row .vro) + 14-row .vro
    {
        s02a::NvlMbVroProfile p14;
        p14.vcoreMv = 1310.0;
        p14.vccsaMv = 1150.0;
        p14.rail1v8SocMv = 2950.0;
        ScopedTempFile fVro14("d04_nvl_mb.vro", s02a::serializeNvlMbVroCsv(p14));
        const std::string wr14 = runCmd(hw, {
            "r9-board-vrm", "nvl-mb", "--vrm-type", "vrm1356", "--vrm-code", "0x15",
            "--vro-file", fVro14.path(), "--apply"
        }, 0, calls);
        assertHas(wr14, "\"vro_applied\":true");
        assert(hw.getEcSmbByte(0x22u, 0u, 2u) == 5u); // LQ-C5-02 fixed: writes (0x22,2), NOT (0x24,3)!

        s02a::NvlMb2VroProfile p11;
        p11.vcoreMv = 1290.0;
        p11.rail1v8SocMv = 3400.0; // Safe clamps to 3070 mV (0x7f, never polarity flip 0xa0!)
        ScopedTempFile fVro11("d04_nvl_mb2.vro", s02a::serializeNvlMb2VroCsv(p11));
        const std::string wr11 = runCmd(hw, {
            "r9-board-vrm", "nvl-mb", "--vzedc", "--vro-file", fVro11.path(), "--apply"
        }, 0, calls);
        assertHas(wr11, "\"mode\":\"nvl_mb2\"");
        assertHas(wr11, "\"vro_applied\":true");
        assert(hw.getMbSmbByte(0x20u, 0u, 3u) == 0x7fu); // LQ-C5-05 clamped safely!
    }

    // Offline captures for adl-mb, arl-mb, nvl-mb (ZERO factory calls!)
    {
        ScopedTempFile fNvl("d04_nvl_cap.json",
            "{\"schema\":1,\"board\":\"nvl\",\"pci_vendor\":32902,\"action\":\"nvl-mb\","
            "\"inputs\":{\"checkvrm\":22,\"word_0x39\":33897}}");
        ScopedTempFile fAdl("d04_adl_cap.json",
            "{\"schema\":1,\"board\":\"z790\",\"pci_vendor\":32902,\"action\":\"adl-mb\",\"inputs\":{}}");
        ScopedTempFile fArl("d04_arl_cap.json",
            "{\"schema\":1,\"board\":\"arl\",\"pci_vendor\":32902,\"action\":\"arl-mb\",\"inputs\":{}}");
        unsigned capCalls = 0u;
        const std::string outNvl = runCmd(hw, {"r9-board-vrm", "nvl-mb", "--capture", fNvl.path()}, 0, capCalls);
        const std::string outAdl = runCmd(hw, {"r9-board-vrm", "adl-mb", "--capture", fAdl.path()}, 0, capCalls);
        const std::string outArl = runCmd(hw, {"r9-board-vrm", "arl-mb", "--capture", fArl.path()}, 0, capCalls);
        assert(capCalls == 0u);
        assertHas(outNvl, "\"offline\":true");
        assertHas(outNvl, "hidden");
        assertHas(outNvl, "balanced");
        assertHas(outAdl, "\"offline\":true");
        assertHas(outArl, "\"offline\":true");
    }

    // Hardware fault injection -> exit 3 cleanly!
    {
        hw.failAllErr = -EIO;
        const std::string failOut = runCmd(hw, {"r9-board-vrm", "dos"}, 3, calls);
        assertHas(failOut, "\"ok\":false");
        hw.failAllErr = 0;
    }

    ++gSuitesPassed;
}

// ---------------------------------------------------------------------------
// Suite 6: AMD AM5 ASP2206 (R8Vrm2206 @ 0x86, code 0x0e) & FCH-SMB (0x0B00)
//          Zero Intel 0xefa0 I/O, isNvl auto-detection, dual-loop telemetry
// ---------------------------------------------------------------------------
void testAmdAm5Asp2206AndFchSmb() {
    MockD04HardwareBackend hw;
    unsigned calls = 0u;

    // Seed AMD AM5 platform: PCI 0:0:0 = 0x14d81022, PCI 0:20:0 = 0x790b1022,
    // MMIO 0xFED80300 -> 0x0B00; FCH-SMB 0x0B00 has NO device at 0x60 (DEV_ERR NACK).
    hw.setPciReg(0u, 0u, 0u, 0x00u, 0x14d81022u);
    hw.setPciReg(0u, 0x14u, 0u, 0x00u, 0x790b1022u);
    hw.setMmio32(0xfed80300u, 0x00000b00u);

    // Seed ASP2206 (R8Vrm2206) on EC-SMBus 0x86:
    //   MFR_ID block byte 0x99 = 0x02 -> checkVrm() returns vrmCode = 0x0e / TypeVrm2206
    //   VOUT_MODE (0x20, page 0) = 0x17 -> exponent = -9 (1/512 V = 1.953125 mV/LSB)
    hw.setEcSmbBlock(0x86u, 0u, 0x99u, std::vector<std::uint8_t>(1u, 0x02u));
    hw.setEcSmbByte(0x86u, 0u, 0x20u, 0x17u);

    // Page 0 (VCore):
    //   VOUT 0x8B = 0x0280 (640 -> 640 * 2^-9 * 1000 = 1250 mV)
    //   IOUT 0x8C = 0xF0C8 (LINEAR11 exp=-2, mant=200 -> 50 A)
    //   POUT 0x96 = 0x082D ((raw & 0x3ff) * 2 = 45 * 2 = 90 W; high bit tests mask!)
    //   TEMP 0x8D = 0x0030 (48 C)
    //   VIN  0x88 = 0xE0C0 (exp=-4, mant=192 -> 12000 mV)
    //   MFR_READ_IIN_EST 0x8E = 0xE8A3 (MP2857 live Linear11: 163 * 2^-3 = 20.375 A)
    //   MFR_READ_PIN_EST 0x93 = 0x181F (MP2857 live Linear11: 31 * 2^+3 = 248.0 W)
    //   Standard PMBus 0x89 = 0xE801 (0.125 A noise floor) & 0x97 = 0x0002 (2 W noise floor)
    //   VOUT_CMD 0x21 = 201 (201 * 5 + 245 = 1250 mV for asusvrm)
    hw.setEcSmbWord(0x86u, 0u, 0x8bu, 0x0280u);
    hw.setEcSmbWord(0x86u, 0u, 0x8cu, 0xf0c8u);
    hw.setEcSmbWord(0x86u, 0u, 0x96u, 0x082du);
    hw.setEcSmbWord(0x86u, 0u, 0x8du, 0x0030u);
    hw.setEcSmbWord(0x86u, 0u, 0x88u, 0xe0c0u);
    hw.setEcSmbWord(0x86u, 0u, 0x89u, 0xe801u);
    hw.setEcSmbWord(0x86u, 0u, 0x97u, 0x0002u);
    hw.setEcSmbWord(0x86u, 0u, 0x8eu, 0xe8a3u);
    hw.setEcSmbWord(0x86u, 0u, 0x93u, 0x181fu);
    hw.setEcSmbWord(0x86u, 0u, 0x21u, 201u);

    // Page 1 (VSOC):
    //   VOUT 0x8B = 0x0240 (576 -> 576 * 2^-9 * 1000 = 1125 mV)
    //   IOUT 0x8C = 0xF048 (LINEAR11 exp=-2, mant=72 -> 18 A)
    //   POUT 0x96 = 0xF050 (loop 1 LINEAR11 exp=-2, mant=80 -> 20 W)
    //   TEMP 0x8D = 0x002A (42 C)
    hw.setEcSmbWord(0x86u, 1u, 0x8bu, 0x0240u);
    hw.setEcSmbWord(0x86u, 1u, 0x8cu, 0xf048u);
    hw.setEcSmbWord(0x86u, 1u, 0x96u, 0xf050u);
    hw.setEcSmbWord(0x86u, 1u, 0x8du, 0x002au);

    // 1. vrmread --json: auto-detects AMD (isNvl=false), finds 0x0e (R8Vrm2206), MP2857 0x8e/0x93 Linear11, ZERO 0xefa0 I/O
    {
        hw.intelSmbIoCount = 0;
        const std::string out = runCmd(hw, {"r9-vrm-monitor", "vrmread", "--json"}, 0, calls);
        assert(hw.intelSmbIoCount == 0);
        assert(hw.stopEcCount > 0 && hw.stopEcCount == hw.startEcCount);
        assertHas(out, "\"ok\":true");
        assertHas(out, "\"execution_mode\":\"safe\"");
        assertHas(out, "\"vrm_code\":\"0x0e\"");
        assertHas(out, "\"name\":\"VCore\"");
        assertHas(out, "\"vout_mv\":1250");
        assertHas(out, "\"iout_a\":50");
        assertHas(out, "\"pout_w\":90");
        assertHas(out, "\"temp_c\":48");
        assertHas(out, "\"vin_mv\":12000");
        assertHas(out, "\"iin_a\":20.375");
        assertHas(out, "\"pin_w\":248");

        // --mode replay preserves ELF raw & 0x7ff (163 A, 31 W)
        const std::string outRep = runCmd(hw, {"r9-vrm-monitor", "vrmread", "--mode", "replay", "--json"}, 0, calls);
        assertHas(outRep, "\"execution_mode\":\"replay\"");
        assertHas(outRep, "\"iin_a\":163");
        assertHas(outRep, "\"pin_w\":31");
    }

    // 2. vrmread-am5 --json: dual-rail VCore (loop 0) + VSOC (loop 1), skips NACK'd VDDIO 0x60 cleanly, ZERO 0xefa0 I/O
    {
        hw.intelSmbIoCount = 0;
        hw.fchSmbIoCount = 0;
        const std::string out = runCmd(hw, {"r9-vrm-monitor", "vrmread-am5", "--json"}, 0, calls);
        assert(hw.intelSmbIoCount == 0);
        assert(hw.fchSmbIoCount > 0);
        assert(hw.stopEcCount == hw.startEcCount);
        assertHas(out, "\"ok\":true");
        assertHas(out, "\"execution_mode\":\"safe\"");
        assertHas(out, "\"vrm_code\":\"0x0e\"");
        assertHas(out, "\"vddio_model\":\"0x0000\"");
        assertHas(out, "\"name\":\"VCore\"");
        assertHas(out, "\"vout_mv\":1250");
        assertHas(out, "\"iout_a\":50");
        assertHas(out, "\"pout_w\":90");
        assertHas(out, "\"iin_a\":20.375");
        assertHas(out, "\"pin_w\":248");
        assertHas(out, "\"name\":\"VSOC\"");
        assertHas(out, "\"vout_mv\":1125");
        assertHas(out, "\"iout_a\":18");
        assertHas(out, "\"pout_w\":20");
        assertHas(out, "\"temp_c\":42");
    }

    // 2b. Live ASP2206 Page 1 (VSOC) READ_POUT 0x1821 -> 16.5 W (safe) vs 264 W (replay) & 0x181C -> 14.0 W
    {
        hw.setEcSmbWord(0x86u, 1u, 0x96u, 0x1821u);
        const std::string out1821 = runCmd(hw, {"r9-vrm-monitor", "vrmread-am5", "--json"}, 0, calls);
        assertHas(out1821, "\"ok\":true");
        assertHas(out1821, "\"name\":\"VSOC\"");
        assertHas(out1821, "\"pout_w\":16.5");
        assertHas(out1821, "\"16.5w\"");

        const std::string out1821Rep = runCmd(hw, {"r9-vrm-monitor", "vrmread-am5", "--mode", "replay", "--json"}, 0, calls);
        assertHas(out1821Rep, "\"execution_mode\":\"replay\"");
        assertHas(out1821Rep, "\"pout_w\":264");

        hw.setEcSmbWord(0x86u, 1u, 0x96u, 0x181cu);
        const std::string out181c = runCmd(hw, {"r9-vrm-monitor", "vrmread-am5", "--json"}, 0, calls);
        assertHas(out181c, "\"ok\":true");
        assertHas(out181c, "\"name\":\"VSOC\"");
        assertHas(out181c, "\"pout_w\":14");
        assertHas(out181c, "\"14w\"");

        // Restore 0xF050 (20 W) for subsequent sub-checks.
        hw.setEcSmbWord(0x86u, 1u, 0x96u, 0xf050u);
    }

    // 2c. R15: bare `vrmread-free --json` (NO --vrm-type!) auto-probes AMD AM5 ASP2206 -> 0x0e / 0x089e,
    //     returns 2 loops (VCore + VSOC) with exact 20.375 A / 248 W and ZERO touches to 0x40 or 0xefa0!
    {
        hw.resetOpCounters();
        const std::string outFreeAuto = runCmd(hw, {"r9-vrm-monitor", "vrmread-free", "--json"}, 0, calls);
        assert(hw.intelSmbIoCount == 0);
        assert(hw.ecSmbAddr40Count == 0);
        assert(hw.stopEcCount == hw.startEcCount);
        assertHas(outFreeAuto, "\"ok\":true");
        assertHas(outFreeAuto, "\"execution_mode\":\"safe\"");
        assertHas(outFreeAuto, "\"vrm_code\":\"0x0e\"");
        assertHas(outFreeAuto, "\"models\":[\"0x089e\",\"0x089e\"]");
        assertHas(outFreeAuto, "\"channel_count\":2");
        assertHas(outFreeAuto, "\"name\":\"Loop0\"");
        assertHas(outFreeAuto, "\"vout_mv\":1250");
        assertHas(outFreeAuto, "\"iin_a\":20.375");
        assertHas(outFreeAuto, "\"pin_w\":248");
        assertHas(outFreeAuto, "\"name\":\"Loop1\"");
        assertHas(outFreeAuto, "\"vout_mv\":1125");
        assertHas(outFreeAuto, "\"pout_w\":20");

        // Empty EC-SMB mock -> clean -ENODEV (exit 3) with ZERO blind 0x40 telemetry reads!
        MockD04HardwareBackend emptyHw;
        emptyHw.setPciReg(0u, 0u, 0u, 0x00u, 0x14d81022u);
        emptyHw.resetOpCounters();
        const std::string outMiss = runCmd(emptyHw, {"r9-vrm-monitor", "vrmread-free", "--json"}, 3, calls);
        assertHas(outMiss, "\"ok\":false");
        assertHas(outMiss, "\"error\":-19");
        assertHas(outMiss, "auto-probe missed");
        assert(emptyHw.intelSmbIoCount == 0);
        // On AMD empty bus, checkVrm probes 0x40 once (Miss), NEVER performs telemetry reads after Miss!
        assert(emptyHw.ecSmbAddr40Count <= 1);
    }

    // 3. vrmread-am5 --json when FCH-SMB returns 0xFF (BusError): MUST still return VCore + VSOC cleanly!
    {
        hw.intelSmbIoCount = 0;
        hw.fchSmbForceBusError = true;
        const std::string out = runCmd(hw, {"r9-vrm-monitor", "vrmread-am5", "--json"}, 0, calls);
        hw.fchSmbForceBusError = false;
        assert(hw.intelSmbIoCount == 0);
        assert(hw.stopEcCount == hw.startEcCount);
        assertHas(out, "\"ok\":true");
        assertHas(out, "\"vrm_code\":\"0x0e\"");
        assertHas(out, "\"vddio_model\":\"0x0000\"");
        assertHas(out, "\"vout_mv\":1250");
        assertHas(out, "\"vout_mv\":1125");
    }

    // 4. Explicit --vrm-type vrm2206 / asp2206 & --vrm-addr override (0x88) + 0x8e=0/0x93=0 fallback to 0x89/0x97
    {
        hw.setEcSmbByte(0x88u, 0u, 0x20u, 0x17u);
        hw.setEcSmbWord(0x88u, 0u, 0x8bu, 0x0260u); // 608 * 2^-9 * 1000 = 1187.5 mV
        hw.setEcSmbWord(0x88u, 0u, 0x8cu, 0xe000u); // LINEAR11 exp=-4, mant=0 -> 0.0 A (raw != 0!)
        hw.setEcSmbWord(0x88u, 0u, 0x96u, 0x0023u); // 35 * 2 = 70 W
        hw.setEcSmbWord(0x88u, 0u, 0x8du, 0x002bu); // 43 C
        hw.setEcSmbWord(0x88u, 0u, 0x88u, 0xe0c0u); // 12000 mV
        hw.setEcSmbWord(0x88u, 0u, 0x89u, 0x0006u); // 6 A (PMBus READ_IIN fallback)
        hw.setEcSmbWord(0x88u, 0u, 0x97u, 0x004bu); // 75 W (PMBus READ_PIN fallback)
        hw.setEcSmbWord(0x88u, 0u, 0x8eu, 0x0000u); // 0x8e==0 -> triggers fallback to 0x89
        hw.setEcSmbWord(0x88u, 0u, 0x93u, 0x0000u); // 0x93==0 -> triggers fallback to 0x97
        hw.setEcSmbWord(0x88u, 1u, 0x8bu, 0x025eu); // ~1183.6 mV
        hw.setEcSmbWord(0x88u, 1u, 0x8cu, 0xe0c2u); // ~12.125 A
        hw.setEcSmbWord(0x88u, 1u, 0x96u, 0x00e0u); // ASP2206 Page 1 1/16 W -> 224/16 = 14 W
        hw.setEcSmbWord(0x88u, 1u, 0x8du, 0x0023u); // 35 C

        hw.intelSmbIoCount = 0;
        const std::string outA = runCmd(hw, {
            "r9-vrm-monitor", "vrmread", "--vrm-type", "vrm2206", "--vrm-addr", "0x88", "--json"
        }, 0, calls);
        assert(hw.intelSmbIoCount == 0);
        assertHas(outA, "\"vrm_code\":\"0x0e\"");
        assertHas(outA, "\"vout_mv\":1187.5");
        assertHas(outA, "\"iout_a\":0");
        assertHas(outA, "\"pout_w\":70");
        assertHas(outA, "\"iin_a\":6");
        assertHas(outA, "\"pin_w\":75");

        const std::string outB = runCmd(hw, {
            "r9-vrm-monitor", "vrmread", "--vrm-type", "asp2206", "--vrm-addr", "0x88", "--json"
        }, 0, calls);
        assert(hw.intelSmbIoCount == 0);
        assertHas(outB, "\"vrm_code\":\"0x0e\"");
        assertHas(outB, "\"vout_mv\":1187.5");

        const std::string outFree = runCmd(hw, {
            "r9-vrm-monitor", "vrmread-free", "--vrm-type", "vrm2206", "--vrm-addr", "0x88", "--loops", "0,1", "--names", "VCore,VSOC", "--json"
        }, 0, calls);
        assert(hw.intelSmbIoCount == 0);
        assertHas(outFree, "\"vout_mv\":1187.5");
        assertHas(outFree, "\"pout_w\":14");
    }

    // 4b. R15: vrmread-ecram ASP2206 Bank 4 pout_w modular unwrap (AMD+0x86 MFR=0x02 vs replay vs Intel/missing 0x86)
    {
        hw.setEcBank4Rail(0u, 64u, 176u, 1199u, 80u);  // 212 W wrapped -> 80
        hw.setEcBank4Rail(1u, 34u, 12u, 1253u, 248u);  // 15.5 W -> 248
        const std::string outWrap1 = runCmd(hw, {
            "r9-vrm-monitor", "vrmread-ecram", "--rails", "0,1", "--names", "VCore,VSOC", "--json"
        }, 0, calls);
        assertHas(outWrap1, "\"asp2206_ecram_pout_unwrap\":true");
        assertHas(outWrap1, "\"ASP2206-ECRAM-POUT-WRAP\"");
        assertHas(outWrap1, "\"pout_w\":212");
        assertHas(outWrap1, "\"212w\"");
        assertHas(outWrap1, "\"pout_w\":15.5");
        assertHas(outWrap1, "\"15.5w\"");

        // Rail 1 raw=0 (16.0 W exact wrap!)
        hw.setEcBank4Rail(1u, 35u, 12u, 1253u, 0u);
        const std::string outWrap0 = runCmd(hw, {
            "r9-vrm-monitor", "vrmread-ecram", "--rails", "0,1", "--names", "VCore,VSOC", "--json"
        }, 0, calls);
        assertHas(outWrap0, "\"asp2206_ecram_pout_unwrap\":true");
        assertHas(outWrap0, "\"pout_w\":16");
        assertHas(outWrap0, "\"16w\"");

        // --mode replay preserves raw BE16 verbatim (80 / 0) with quirk tag and unwrap=false!
        const std::string outRep = runCmd(hw, {
            "r9-vrm-monitor", "vrmread-ecram", "--rails", "0,1", "--names", "VCore,VSOC", "--mode", "replay", "--json"
        }, 0, calls);
        assertHas(outRep, "\"execution_mode\":\"replay\"");
        assertHas(outRep, "\"asp2206_ecram_pout_unwrap\":false");
        assertHas(outRep, "\"ASP2206-ECRAM-POUT-WRAP\"");
        assertHas(outRep, "\"pout_w\":80");
        assertHas(outRep, "\"pout_w\":0");

        // Intel host or missing 0x86 -> raw BE16 untouched & asp2206_ecram_pout_unwrap: false!
        hw.setPciReg(0u, 0u, 0u, 0x00u, 0x12348086u);
        const std::string outIntel = runCmd(hw, {
            "r9-vrm-monitor", "vrmread-ecram", "--rails", "0,1", "--names", "VCore,VSOC", "--json"
        }, 0, calls);
        assertHas(outIntel, "\"asp2206_ecram_pout_unwrap\":false");
        assertHas(outIntel, "\"pout_w\":80");
        assertHas(outIntel, "\"pout_w\":0");
        hw.setPciReg(0u, 0u, 0u, 0x00u, 0x14d81022u);

        hw.removeEcSmbDevice(0x86u);
        const std::string outNo86 = runCmd(hw, {
            "r9-vrm-monitor", "vrmread-ecram", "--rails", "0,1", "--names", "VCore,VSOC", "--json"
        }, 0, calls);
        assertHas(outNo86, "\"asp2206_ecram_pout_unwrap\":false");
        assertHas(outNo86, "\"pout_w\":80");
        hw.setEcSmbBlock(0x86u, 0u, 0x99u, std::vector<std::uint8_t>(1u, 0x02u));
        hw.clearEcBank4Rails();
    }

    // 4c. R15: vclamp AMD PCI auto-detection (no --amd -> is_amd:true, Bank 3 0x36/37, --dynamic bank1_base=0x12,
    //     --intel override, CO mitigator on AMD vs Intel rejection)
    {
        hw.setEcBe16(3u, 0x36u, 480u); // AMD VMax = 480 * 6.25 = 3000 mV
        hw.setEcBe16(3u, 0x38u, 160u); // AMD VMin = 1000 mV (Intel VMax = 1000 mV)
        hw.setEcBe16(3u, 0x3au, 16u);  // AMD CO = 100 mV (Intel VMin = 100 mV)
        const std::string outAuto = runCmd(hw, {"r9-board-vrm", "vclamp", "--json"}, 0, calls);
        assertHas(outAuto, "\"is_amd\":true");
        assertHas(outAuto, "\"is_amd_auto_detected\":true");
        assertHas(outAuto, "\"vmax_mv\":3000");
        assertHas(outAuto, "\"vmin_mv\":1000");
        assertHas(outAuto, "\"co_mitigator_mv\":100");

        const std::string outDynAuto = runCmd(hw, {"r9-board-vrm", "vclamp", "--dynamic", "--json"}, 0, calls);
        assertHas(outDynAuto, "\"is_amd\":true");
        assertHas(outDynAuto, "\"is_amd_auto_detected\":true");
        assertHas(outDynAuto, "\"bank1_base\":\"0x12\"");

        const std::string outIntelOv = runCmd(hw, {"r9-board-vrm", "vclamp", "--intel", "--json"}, 0, calls);
        assertHas(outIntelOv, "\"is_amd\":false");
        assertHas(outIntelOv, "\"is_amd_auto_detected\":false");
        assertHas(outIntelOv, "\"vmax_mv\":1000");
        assertHas(outIntelOv, "\"vmin_mv\":100");

        // Auto-detected AMD allows --co-mitigator-mv --apply without explicit --amd!
        const std::string outCoAmd = runCmd(hw, {
            "r9-board-vrm", "vclamp", "--co-mitigator-mv", "125", "--apply", "--json"
        }, 0, calls);
        assertHas(outCoAmd, "\"applied\":true");
        assertHas(outCoAmd, "\"is_amd\":true");
        assert(hw.getEcBe16(3u, 0x3au) == 20u);

        // On Intel host (PCI 0:0:0 = 0x8086), bare vclamp reports is_amd:false & is_amd_auto_detected:false,
        // and --co-mitigator-mv --apply without --amd fails cleanly (0 EC ops!)
        hw.setPciReg(0u, 0u, 0u, 0x00u, 0x12348086u);
        const std::string outBareIntel = runCmd(hw, {"r9-board-vrm", "vclamp", "--json"}, 0, calls);
        assertHas(outBareIntel, "\"is_amd\":false");
        assertHas(outBareIntel, "\"is_amd_auto_detected\":false");
        hw.resetOpCounters();
        const std::string outCoIntel = runCmd(hw, {
            "r9-board-vrm", "vclamp", "--co-mitigator-mv", "125", "--apply", "--json"
        }, 2, calls);
        assertHas(outCoIntel, "\"ok\":false");
        assert(hw.ecIoOpCount == 0);
        hw.setPciReg(0u, 0u, 0u, 0x00u, 0x14d81022u);
        const std::string outExplicitAmd = runCmd(hw, {"r9-board-vrm", "vclamp", "--amd", "--json"}, 0, calls);
        assertHas(outExplicitAmd, "\"is_amd\":true");
        assertHas(outExplicitAmd, "\"is_amd_auto_detected\":false");
    }

    // 4d. R15: D04 Intel-only live guards on AuthenticAMD CPUID (adl-mb, arl-mb, nvl-mb, explicit vrm3701)
    {
        hw.setCpuidVendor("AuthenticAMD");
        const std::vector<std::vector<std::string> > amdRefused = {
            {"r9-board-vrm", "adl-mb", "--json"},
            {"r9-board-vrm", "adl-mb", "--vcore-mv", "1300", "--apply", "--json"},
            {"r9-board-vrm", "arl-mb", "--json"},
            {"r9-board-vrm", "arl-mb", "--1v8-soc-mv", "1900", "--apply", "--json"},
            {"r9-board-vrm", "nvl-mb", "--json"},
            {"r9-board-vrm", "nvl-mb", "--tuners", "--json"},
            {"r9-board-vrm", "nvl-mb", "--vrm-module", "--json"},
            {"r9-board-vrm", "nvl-mb", "--vzedc", "--json"},
            {"r9-board-vrm", "nvl-mb", "--vcore-mv", "1300", "--apply", "--json"},
            {"r9-vrm-monitor", "vrmread", "--vrm-type", "vrm3701", "--json"},
            {"r9-vrm-monitor", "vrmread", "--vrm-type", "vrm3701-nvl", "--json"},
            {"r9-vrm-monitor", "vrmread-free", "--vrm-type", "vrm3701", "--json"},
            {"r9-vrm-monitor", "vrmread-free", "--vrm-type", "vrm3701-nvl", "--json"},
            {"r9-vrm-monitor", "vrmread-free", "--models", "0x0e76,0x0e76", "--json"},
            {"r9-board-vrm", "asusvrm", "--vrm-type", "vrm3701", "--json"},
            {"r9-board-vrm", "heavy-dos", "--vrm-type", "vrm3701", "--json"}
        };
        for (std::size_t i = 0; i < amdRefused.size(); ++i) {
            hw.resetOpCounters();
            const std::string out = runCmd(hw, amdRefused[i], 3, calls);
            assertHas(out, "\"ok\":false");
            assertHas(out, "\"error\":-19");
            assertHas(out, "\"cpu_vendor\":\"AuthenticAMD\"");
            assert(hw.ecIoOpCount == 0);
            assert(hw.ecSmbMailboxCount == 0);
            assert(hw.intelSmbIoCount == 0);
            assert(hw.fchSmbIoCount == 0);
            assert(hw.msrOpCount == 0);
            assert(hw.mmioOpCount == 0);
        }
        // AMD-native commands MUST still work cleanly on AuthenticAMD!
        const std::string okAmdFree = runCmd(hw, {"r9-vrm-monitor", "vrmread-free", "--json"}, 0, calls);
        assertHas(okAmdFree, "\"vrm_code\":\"0x0e\"");
        hw.setCpuidVendor("");
    }

    // 5. asusvrm on AMD AM5 auto-detects 0x0e (isNvl=false), emits is_amd:true without --amd,
    //    honors explicit --intel override on AMD host, and honors explicit --amd on Intel host!
    {
        hw.intelSmbIoCount = 0;
        const std::string out = runCmd(hw, {"r9-board-vrm", "asusvrm", "--json"}, 0, calls);
        assert(hw.intelSmbIoCount == 0);
        assert(hw.stopEcCount == hw.startEcCount);
        assertHas(out, "\"ok\":true");
        assertHas(out, "\"vrm_code\":\"0x0e\"");
        assertHas(out, "\"is_amd\":true");
        assertHas(out, "\"vcore_mv\":1250");

        // Explicit --intel overrides AMD PCI 0:0.0 auto-detection cleanly.
        const std::string outIntelOverride = runCmd(hw, {
            "r9-board-vrm", "asusvrm", "--intel", "--vrm-type", "vrm2206", "--json"
        }, 0, calls);
        assertHas(outIntelOverride, "\"ok\":true");
        assertHas(outIntelOverride, "\"vrm_code\":\"0x0e\"");
        assertHas(outIntelOverride, "\"is_amd\":false");
        assertHas(outIntelOverride, "\"vcore_mv\":1250");

        // On an Intel host (PCI 0:0.0 = 0x8086), default emits is_amd:false and explicit --amd emits is_amd:true.
        hw.setPciReg(0u, 0u, 0u, 0x00u, 0x12348086u);
        const std::string outIntelDefault = runCmd(hw, {
            "r9-board-vrm", "asusvrm", "--vrm-type", "vrm2206", "--json"
        }, 0, calls);
        assertHas(outIntelDefault, "\"ok\":true");
        assertHas(outIntelDefault, "\"is_amd\":false");

        const std::string outAmdOverride = runCmd(hw, {
            "r9-board-vrm", "asusvrm", "--amd", "--vrm-type", "vrm2206", "--json"
        }, 0, calls);
        assertHas(outAmdOverride, "\"ok\":true");
        assertHas(outAmdOverride, "\"is_amd\":true");
        hw.setPciReg(0u, 0u, 0u, 0x00u, 0x14d81022u);
    }

    ++gSuitesPassed;
}

// ---------------------------------------------------------------------------
// Suite 7: R16 W790 XDPE152C4/XDPE15284 (0x0f/0x10), W790 EC-RAM 8-bit Wrap,
//          Dynamic PCH SMBus BAR4 (0x0780), Symmetric AMD Guards & Intel-Gen Guards
// ---------------------------------------------------------------------------
void testW790Vrm152cEcramWrapAndR16Guards() {
    MockD04HardwareBackend hw;
    unsigned calls = 0u;

    // Seed SPR-WS / Pro WS W790-ACE host: GenuineIntel 06_8F (0x000806F8),
    // PCI 00:00.0 = 8086:09a2, PCI 00:1f.4 = 8086:7aa3 class 0x0c05 BAR4 0x0781 (I/O 0x0780).
    hw.setCpuidVendor("GenuineIntel");
    hw.setCpuidLeaf1Eax(0x000806f8u); // SPR-WS 06_8F
    hw.setPciReg(0u, 0u, 0u, 0x00u, 0x09a28086u);
    hw.setPciReg(0u, 0x1fu, 4u, 0x00u, 0x7aa38086u);
    hw.setPciReg(0u, 0x1fu, 4u, 0x04u, 0x00000003u);
    hw.setPciReg(0u, 0x1fu, 4u, 0x08u, 0x0c050011u);
    hw.setPciReg(0u, 0x1fu, 4u, 0x20u, 0x00000781u);

    // Seed live Pro WS W790-ACE EC-SMBus VRMs:
    //   0xbe (XDPE152C4 / vrm152c): IC_DEVICE_ID 0xad = [0x03, 0x8c] (count-prefixed!)
    //   0xbc (XDPE15284 / vrm1528): IC_DEVICE_ID 0xad = [0x03, 0x8a]
    //   0xc4 (vrm1310) is PHYSICALLY ABSENT!
    hw.setEcSmbBlock(0xbeu, 0u, 0xadu, {0x03u, 0x8cu});
    hw.setEcSmbByte(0xbeu, 0u, 0x20u, 0x17u);
    hw.setEcSmbWord(0xbeu, 0u, 0x8bu, 0x0446u); // 2136.71875 mV
    hw.setEcSmbWord(0xbeu, 0u, 0x8cu, 0xfa05u); // 258.5 A
    hw.setEcSmbWord(0xbeu, 0u, 0x96u, 0x0229u); // 553 W
    hw.setEcSmbWord(0xbeu, 0u, 0x8du, 0x0033u); // 51 C
    hw.setEcSmbWord(0xbeu, 0u, 0x88u, 0xd306u); // 12.09375 V -> 12093.75 mV (Safe) vs 12.09375 (Replay)
    hw.setEcSmbWord(0xbeu, 0u, 0x89u, 0xe2fcu); // 47.75 A
    hw.setEcSmbWord(0xbeu, 0u, 0x97u, 0x023bu); // 571 W
    hw.setEcSmbBlock(0xbeu, 0u, 0xcdu, {0x00u, 0x00u, 131u, 0x20u}); // VCore target 1800 mV
    hw.setEcSmbBlock(0xbeu, 0u, 0xf2u, std::vector<std::uint8_t>(20u, 0x11u));
    // Page 1 FIVRA on 0xbe
    hw.setEcSmbWord(0xbeu, 1u, 0x8bu, 0x039au); // 1800.78125 mV
    hw.setEcSmbWord(0xbeu, 1u, 0x8cu, 0x000au); // 10 A
    hw.setEcSmbWord(0xbeu, 1u, 0x96u, 0x0012u); // 18 W
    hw.setEcSmbWord(0xbeu, 1u, 0x8du, 0x002bu); // 43 C
    hw.setEcSmbWord(0xbeu, 1u, 0x88u, 0xd306u);
    hw.setEcSmbWord(0xbeu, 1u, 0x89u, 0x0002u);
    hw.setEcSmbWord(0xbeu, 1u, 0x97u, 0x0014u);

    // 0xbc (vrm1528) Page 0 FAON & Page 1 EHV
    hw.setEcSmbBlock(0xbcu, 0u, 0xadu, {0x03u, 0x8au});
    hw.setEcSmbByte(0xbcu, 0u, 0x20u, 0x17u);
    hw.setEcSmbWord(0xbcu, 0u, 0x8bu, 0x0200u); // 1000 mV
    hw.setEcSmbWord(0xbcu, 0u, 0x8cu, 0x0005u); // 5 A
    hw.setEcSmbWord(0xbcu, 0u, 0x96u, 0x0005u); // 5 W
    hw.setEcSmbWord(0xbcu, 0u, 0x8du, 0x0023u); // 35 C
    hw.setEcSmbWord(0xbcu, 0u, 0x88u, 0xd30au);
    hw.setEcSmbWord(0xbcu, 0u, 0x89u, 0xa200u);
    hw.setEcSmbWord(0xbcu, 0u, 0x97u, 0xb380u);
    hw.setEcSmbBlock(0xbcu, 0u, 0xcdu, {0x00u, 0x00u, 151u, 0x20u}); // FAON 1000 mV
    hw.setEcSmbWord(0xbcu, 1u, 0x8bu, 0x039au); // 1800.78125 mV
    hw.setEcSmbWord(0xbcu, 1u, 0x8cu, 0xba00u); // 1.0 A
    hw.setEcSmbWord(0xbcu, 1u, 0x96u, 0xbb80u); // 1.75 W
    hw.setEcSmbWord(0xbcu, 1u, 0x8du, 0x0024u); // 36 C
    hw.setEcSmbWord(0xbcu, 1u, 0x88u, 0xd30au); // 12156.25 mV
    hw.setEcSmbWord(0xbcu, 1u, 0x89u, 0xa200u); // 0.125 A
    hw.setEcSmbWord(0xbcu, 1u, 0x97u, 0xb380u); // 0.875 W

    // 1. W790 vrmread auto-probe (0x0f / R8Vrm152c) Safe vs Replay
    {
        const std::string out = runCmd(hw, {"r9-vrm-monitor", "vrmread", "--json"}, 0, calls);
        assertHas(out, "\"ok\":true");
        assertHas(out, "\"vrm_code\":\"0x0f\"");
        assertHas(out, "\"vout_mv\":2136.71875");
        assertHas(out, "\"iout_a\":258.5");
        assertHas(out, "\"pout_w\":553");
        assertHas(out, "\"temp_c\":51");
        assertHas(out, "\"vin_mv\":12093.75");
        assertHas(out, "\"iin_a\":47.75");
        assertHas(out, "\"pin_w\":571");
        assert(hw.stopEcCount == hw.startEcCount);

        const std::string outRep = runCmd(hw, {"r9-vrm-monitor", "vrmread", "--mode", "replay", "--json"}, 0, calls);
        assertHas(outRep, "\"execution_mode\":\"replay\"");
        assertHas(outRep, "\"vin_mv\":12.09375");
    }

    // 2. W790 vrmread-free 4-rail auto-layout (0xbe + 0xbc -> 4 rails, ZERO 0xc4 touches!)
    //    AND 2-rail fallback when 0xbc is absent!
    {
        hw.resetOpCounters();
        const std::string out4 = runCmd(hw, {"r9-vrm-monitor", "vrmread-free", "--json"}, 0, calls);
        assert(hw.ecSmbAddrC4Count == 0); // NEVER touches absent 0xc4!
        assert(hw.stopEcCount == hw.startEcCount);
        assertHas(out4, "\"ok\":true");
        assertHas(out4, "\"vrm_code\":\"0x0f\"");
        assertHas(out4, "\"channel_count\":4");
        assertHas(out4, "\"models\":[\"0x05f0\",\"0x05f0\",\"0x05f8\",\"0x05f8\"]");
        assertHas(out4, "\"name\":\"VCore_1.8V\"");
        assertHas(out4, "\"name\":\"FIVRA_1.8V\"");
        assertHas(out4, "\"name\":\"FAON_1.0v\"");
        assertHas(out4, "\"name\":\"EHV_1.8v\"");
        assertHas(out4, "\"vout_mv\":2136.71875");
        assertHas(out4, "\"vout_mv\":1800.78125");
        assertHas(out4, "\"pout_w\":1.75");

        // Remove 0xbc -> cleanly falls back to 2-rail {0x05f0, 0x05f0}!
        hw.removeEcSmbDevice(0xbcu);
        hw.resetOpCounters();
        const std::string out2 = runCmd(hw, {"r9-vrm-monitor", "vrmread-free", "--json"}, 0, calls);
        assert(hw.ecSmbAddrC4Count == 0);
        assertHas(out2, "\"channel_count\":2");
        assertHas(out2, "\"models\":[\"0x05f0\",\"0x05f0\"]");
        assertHas(out2, "\"name\":\"VCore_1.8V\"");
        assertHas(out2, "\"name\":\"FIVRA_1.8V\"");
        hw.addEcSmbDevice(0xbcu);
    }

    // 3. W790 asusvrm (auto-detect 0x0f + explicit vrm152c/xdpe152c4/vrm1528/xdpe15284)
    {
        const std::string rdAuto = runCmd(hw, {"r9-board-vrm", "asusvrm", "--json"}, 0, calls);
        assertHas(rdAuto, "\"vrm_code\":\"0x0f\"");
        assertHas(rdAuto, "\"vcore_mv\":1800");

        const std::string rd1528 = runCmd(hw, {"r9-board-vrm", "asusvrm", "--vrm-type", "xdpe15284", "--json"}, 0, calls);
        assertHas(rd1528, "\"vrm_code\":\"0x10\"");
        assertHas(rd1528, "\"vcore_mv\":1000");

        const std::string wr = runCmd(hw, {
            "r9-board-vrm", "asusvrm", "--vrm-type", "vrm152c",
            "--vcore-mv", "1850", "--loadline", "4", "--disable-ocp", "--apply", "--json"
        }, 0, calls);
        assertHas(wr, "\"applied\":true");
        assert(hw.getEcSmbWord(0xbeu, 0u, 0x28u) == 0xc84du);
        assert(hw.getEcSmbWord(0xbeu, 0u, 0x46u) == 0x0bffu);
        assert(hw.getEcSmbByte(0xbeu, 0u, 0x47u) == 0x3fu);

        const std::string rdBack = runCmd(hw, {"r9-board-vrm", "asusvrm", "--vrm-type", "xdpe152c4", "--json"}, 0, calls);
        assertHas(rdBack, "\"vcore_mv\":1850");
    }

    // 4. W790 vrmread-ecram Bank 4 8-bit unwrap (Safe 260 A / 554 W vs Replay 4 A / 42 W)
    {
        hw.setEcBank4Rail(0u, 51u, 4u, 2136u, 42u);
        hw.setEcBank4Rail(1u, 36u, 1u, 1800u, 2u);
        const std::string outSafe = runCmd(hw, {
            "r9-vrm-monitor", "vrmread-ecram", "--rails", "0,1", "--names", "Rail0,Rail1", "--json"
        }, 0, calls);
        assertHas(outSafe, "\"ok\":true");
        assertHas(outSafe, "\"w790_ecram_pmbus_unwrap\":true");
        assertHas(outSafe, "\"W790-ECRAM-8BIT-WRAP\"");
        assertHas(outSafe, "\"iout_a\":260");
        assertHas(outSafe, "\"pout_w\":554");

        const std::string outRep = runCmd(hw, {
            "r9-vrm-monitor", "vrmread-ecram", "--rails", "0,1", "--names", "Rail0,Rail1",
            "--mode", "replay", "--json"
        }, 0, calls);
        assertHas(outRep, "\"execution_mode\":\"replay\"");
        assertHas(outRep, "\"w790_ecram_pmbus_unwrap\":false");
        assertHas(outRep, "\"W790-ECRAM-8BIT-WRAP\"");
        assertHas(outRep, "\"iout_a\":4");
        assertHas(outRep, "\"pout_w\":42");
        hw.clearEcBank4Rails();
    }

    // 5. D04 AMD-only guards on GenuineIntel SPR-WS (06_8F) -> exit 3, -ENODEV, ZERO HW ops!
    {
        const std::vector<std::vector<std::string> > intelRefusedAmd = {
            {"r9-vrm-monitor", "vrmread-am5", "--json"},
            {"r9-vrm-monitor", "vrmzenith", "--json"},
            {"r9-vrm-monitor", "vrmread", "--strix-halo", "--json"},
            {"r9-vrm-monitor", "vrmread-free", "--strix-halo", "--json"},
            {"r9-board-vrm", "dyn-edc", "--json"},
            {"r9-board-vrm", "dyn-edc", "--slot", "0", "--enable", "true", "--apply", "--json"}
        };
        for (std::size_t i = 0; i < intelRefusedAmd.size(); ++i) {
            hw.resetOpCounters();
            const std::string out = runCmd(hw, intelRefusedAmd[i], 3, calls);
            assertHas(out, "\"ok\":false");
            assertHas(out, "\"error\":-19");
            assertHas(out, "\"hardware_accessed\":false");
            assertHas(out, "\"cpu_vendor\":\"GenuineIntel\"");
            assert(hw.ecIoOpCount == 0);
            assert(hw.ecSmbMailboxCount == 0);
            assert(hw.intelSmbIoCount == 0);
            assert(hw.altSmbIoCount == 0);
            assert(hw.fchSmbIoCount == 0);
            assert(hw.msrOpCount == 0);
            assert(hw.mmioOpCount == 0);
        }

        // HygonGenuine is accepted by AMD-only commands!
        hw.setCpuidVendor("HygonGenuine");
        const std::string okHygon = runCmd(hw, {"r9-board-vrm", "dyn-edc", "--slot", "0", "--json"}, 0, calls);
        assertHas(okHygon, "\"ok\":true");
        hw.setCpuidVendor("GenuineIntel");
    }

    // 6. D04 Intel-gen guards on SPR-WS (GenuineIntel 06_8F): adl-mb, arl-mb, nvl-mb (all 4 modes)
    //    -> exit 3, -ENODEV, hardware_accessed:false, ZERO HW ops!
    {
        const std::vector<std::vector<std::string> > sprRefused = {
            {"r9-board-vrm", "adl-mb", "--json"},
            {"r9-board-vrm", "adl-mb", "--vcore-mv", "1300", "--apply", "--json"},
            {"r9-board-vrm", "arl-mb", "--json"},
            {"r9-board-vrm", "arl-mb", "--1v8-soc-mv", "1900", "--apply", "--json"},
            {"r9-board-vrm", "nvl-mb", "--json"},
            {"r9-board-vrm", "nvl-mb", "--tuners", "--json"},
            {"r9-board-vrm", "nvl-mb", "--vrm-module", "--json"},
            {"r9-board-vrm", "nvl-mb", "--vzedc", "--json"},
            {"r9-board-vrm", "nvl-mb", "--vcore-mv", "1300", "--apply", "--json"}
        };
        for (std::size_t i = 0; i < sprRefused.size(); ++i) {
            hw.resetOpCounters();
            const std::string out = runCmd(hw, sprRefused[i], 3, calls);
            assertHas(out, "\"ok\":false");
            assertHas(out, "\"error\":-19");
            assertHas(out, "\"hardware_accessed\":false");
            assertHas(out, "\"cpu_generation\":\"Intel 06_8Fh (SPR)\"");
            assert(hw.ecIoOpCount == 0);
            assert(hw.ecSmbMailboxCount == 0);
            assert(hw.intelSmbIoCount == 0);
            assert(hw.altSmbIoCount == 0);
            assert(hw.msrOpCount == 0);
            assert(hw.mmioOpCount == 0);
        }

        // Matching NVL/future generation (06_D0) + dynamic PCH SMBus BAR4 0x0780 via ensureMbSmb!
        hw.setCpuidLeaf1Eax(0x000d0601u); // NVL/future
        hw.setAltSmbIoBase(0x0780u);
        hw.setMbSmbByte(0x20u, 0u, 0x03u, 0x0au); // 1900 mV
        hw.setMbSmbByte(0x22u, 0u, 0x02u, 0x00u); // +0 mV
        hw.resetOpCounters();
        const std::string okVzedc = runCmd(hw, {"r9-board-vrm", "nvl-mb", "--vzedc", "--json"}, 0, calls);
        assertHas(okVzedc, "\"ok\":true");
        assertHas(okVzedc, "\"rail_1v8_soc_mv\":1900");
        assert(hw.altSmbIoCount > 0);    // Used discovered BAR4 0x0780!
        assert(hw.intelSmbIoCount == 0); // NEVER touched hardcoded 0xefa0!
    }

    ++gSuitesPassed;
}

} // namespace

int main() {
    testCatalogAndDispatchGuards();
    testVrmMonitorAllSubcommands();
    testBoardVrmClusters2And3();
    testBoardVrmFanControl();
    testBoardVrmIntelMb();
    testAmdAm5Asp2206AndFchSmb();
    testW790Vrm152cEcramWrapAndR16Guards();

    std::cout << "r9_d04_cli_test: ALL " << gSuitesPassed
              << " TEST SUITES PASSED (r9-vrm-monitor[5] + r9-board-vrm[12] + AM5/W790 VRM + R16 guards + offline + --apply gates)"
              << std::endl;
    return 0;
}
