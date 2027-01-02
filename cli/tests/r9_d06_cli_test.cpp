// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d06_cmd.h"
#include "r9_cli_common.h"

#include "core/bounded_json.h"
#include "core/hardware.h"
#include "core/r9_parity_catalog.h"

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
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace octool::cli;
using namespace octool::core;

std::uint32_t floatToBits(float f) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(float));
    return bits;
}

std::string tempBaseDir() {
    const char *vars[3] = {"TMPDIR", "TEMP", "TMP"};
    for (std::size_t i = 0; i < 3u; ++i) {
        const char *v = std::getenv(vars[i]);
        if (v && v[0] != '\0') return std::string(v);
    }
    return ".";
}

struct TempFileGuard {
    std::string path;
    explicit TempFileGuard(const std::string &name, const std::string &content) {
        const std::string dir = tempBaseDir();
        const char sep = (dir.find('\\') != std::string::npos) ? '\\' : '/';
        path = dir + sep + "octool_r9_d06_test_" + name;
        std::ofstream ofs(path.c_str(), std::ios::binary | std::ios::trunc);
        assert(ofs.good());
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.flush();
        assert(ofs.good());
    }
    ~TempFileGuard() {
        if (!path.empty()) std::remove(path.c_str());
    }
};

// ---------------------------------------------------------------------------
// Stateful Mock HardwareBackend exercising the full live transport stack:
//   PCI 0:0.0 (ID + SMN 0xF8/0xFC SMU & Scratch), MSR, MMIO, EC 0x66/0x62,
//   and PCH/FCH SMBus Port I/O 0xefa0..0xefaf.
// ---------------------------------------------------------------------------
class MockAmdHardware final : public HardwareBackend {
public:
    std::uint32_t hostPciId = 0x15071022u; // Strix Halo default
    std::uint8_t nextSmuStatus = 0x01u;
    std::uint32_t nextSmuData = 0x1234u;
    std::uint8_t ecSmbusStatus = 0x80u;

    std::map<std::uint64_t, std::uint64_t> msrs;
    std::map<std::uint64_t, std::uint64_t> mmio;
    std::map<std::uint64_t, std::uint32_t> pci;
    std::map<std::uint32_t, std::uint32_t> smn;
    std::map<std::uint32_t, CpuIdReply> cpuidLeaves;
    std::function<CpuIdReply(unsigned, std::uint32_t, std::uint32_t)> cpuidFn;
    std::map<std::uint16_t, std::uint8_t> ecRam;
    std::map<std::uint16_t, std::uint8_t> ecSmbRegs;
    std::map<std::uint8_t, std::vector<std::vector<std::uint8_t>>> ecI2cReadQueue;
    std::set<std::uint8_t> ecProbeHits;
    std::vector<std::pair<std::uint16_t, std::uint8_t>> ecRamWriteLog;
    std::map<std::uint16_t, std::uint8_t> smbRegs;
    std::map<std::uint16_t, std::uint8_t> fchSmbRegs;
    bool enableAmdFchSmb = true;
    std::uint64_t mperfStep = 0;
    std::uint64_t aperfStep = 0;

    unsigned totalOps = 0;
    unsigned totalWrites = 0;
    unsigned msrWrites = 0;
    unsigned mmioWrites = 0;
    unsigned smuMessages = 0;
    unsigned ecRamWrites = 0;
    unsigned smbWrites = 0;
    unsigned fchSmbWrites = 0;
    unsigned intelSmbIoOps = 0;
    unsigned bar4SmbIoOps = 0;
    std::uint16_t intelSmbIoBase = 0xefa0u;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> smuLog;

    MockAmdHardware() {
        // Initialize all SMU response registers to 0x01 (idle/ready).
        smn[0x03b10978u] = 0x01u;
        smn[0x03b1097cu] = 0x01u;
        smn[0x03b10570u] = 0x01u;
        smn[0x03b10564u] = 0x01u;
        smn[0x03b10578u] = 0x01u;
        smn[0x03b1057cu] = 0x01u;
        smn[0x03b10970u] = 0x01u;
        smn[0x03b10a80u] = 0x01u;
        // Expose AMD FCH SMBus controller (PCI 0:20.0 = 1022:790b, PMIO 0xFED80300 -> 0x0b00).
        pci[pciKey(0u, 0x14u, 0u, 0x00u)] = 0x790b1022u;
        mmio[UINT64_C(0xfed80300)] = UINT64_C(0x00000b00);
    }

    static std::uint64_t msrKey(unsigned cpu, std::uint32_t reg) {
        return (static_cast<std::uint64_t>(cpu) << 32) | reg;
    }
    static std::uint64_t pciKey(unsigned b, unsigned d, unsigned f, std::uint64_t off) {
        return (static_cast<std::uint64_t>(b) << 32) |
               (static_cast<std::uint64_t>(d) << 24) |
               (static_cast<std::uint64_t>(f) << 16) |
               (off & 0xffffu);
    }

    Reply execute(const Request &r) override {
        Reply rep;
        ++totalOps;
        if (r.write) ++totalWrites;

        if (r.space == Space::Msr) {
            const std::uint64_t k = msrKey(r.cpu, static_cast<std::uint32_t>(r.address));
            if (r.write) {
                msrs[k] = r.value;
                ++msrWrites;
            } else {
                const auto it = msrs.find(k);
                rep.value = (it != msrs.end()) ? it->second : 0u;
                if (r.address == 0x000000e7u && mperfStep != 0u) {
                    msrs[k] = rep.value + mperfStep;
                } else if (r.address == 0x000000e8u && aperfStep != 0u) {
                    msrs[k] = rep.value + aperfStep;
                }
            }
            return rep;
        }

        if (r.space == Space::Memory) {
            if (r.write) {
                mmio[r.address] = r.value;
                ++mmioWrites;
            } else {
                const auto it = mmio.find(r.address);
                rep.value = (it != mmio.end()) ? it->second : 0u;
            }
            return rep;
        }

        if (r.space == Space::Pci) {
            if (r.bus == 0u && r.device == 0u && r.function == 0u) {
                if (r.address == 0x00u && !r.write) {
                    rep.value = hostPciId;
                    return rep;
                }
                if (r.address == 0xf8u && r.write) {
                    smnIndex_ = static_cast<std::uint32_t>(r.value & 0xffffffffu);
                    return rep;
                }
                if (r.address == 0xfcu) {
                    if (r.write) {
                        const std::uint32_t val = static_cast<std::uint32_t>(r.value & 0xffffffffu);
                        smn[smnIndex_] = val;
                        handleSmnWrite(smnIndex_, val);
                    } else {
                        const auto it = smn.find(smnIndex_);
                        rep.value = (it != smn.end()) ? it->second : 0u;
                    }
                    return rep;
                }
            }
            if (r.bus == 0u && r.device == 0x14u && r.function == 0u && r.address == 0x00u && !r.write) {
                rep.value = enableAmdFchSmb ? 0x790b1022u : 0xffffffffu;
                return rep;
            }
            const std::uint64_t k = pciKey(r.bus, r.device, r.function, r.address);
            if (r.write) {
                pci[k] = static_cast<std::uint32_t>(r.value & 0xffffffffu);
            } else {
                const auto it = pci.find(k);
                rep.value = (it != pci.end()) ? it->second : 0u;
            }
            return rep;
        }

        if (r.space == Space::Io) {
            return handleIo(r);
        }

        rep.error = -ENOTSUP;
        return rep;
    }

    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) override {
        if (cpuidFn) return cpuidFn(cpu, leaf, subleaf);
        const auto it = cpuidLeaves.find(leaf);
        return (it != cpuidLeaves.end()) ? it->second : CpuIdReply();
    }

    Backend backend(Space) const override { return Backend::Module; }

private:
    void handleSmnWrite(std::uint32_t addr, std::uint32_t val) {
        std::uint32_t respReg = 0;
        std::uint32_t argReg = 0;
        if (addr == 0x03b10928u) { respReg = 0x03b10978u; argReg = 0x03b10998u; }
        else if (addr == 0x03b10930u) { respReg = 0x03b1097cu; argReg = 0x03b109c4u; }
        else if (addr == 0x03b10524u) { respReg = 0x03b10570u; argReg = 0x03b10a40u; }
        else if (addr == 0x03b10528u) {
            respReg = (hostPciId == 0x15071022u || hostPciId == 0x11221022u || hostPciId == 0x14b51022u)
                ? 0x03b10578u : 0x03b10564u;
            argReg = (respReg == 0x03b10578u) ? 0x03b10998u : 0x03b109c4u;
        }
        else if (addr == 0x03b10530u) { respReg = 0x03b1057cu; argReg = 0x03b109c4u; }
        else if (addr == 0x03b10924u) { respReg = 0x03b10970u; argReg = 0x03b10a40u; }
        else if (addr == 0x03b10a20u) { respReg = 0x03b10a80u; argReg = 0x03b10a88u; }

        if (respReg != 0u) {
            ++smuMessages;
            smuLog.push_back(std::make_pair(addr, val));
            smn[respReg] = static_cast<std::uint32_t>(nextSmuStatus);
            smn[argReg] = nextSmuData;
        }
    }

    Reply handleIo(const Request &r) {
        Reply rep;
        const std::uint16_t port = static_cast<std::uint16_t>(r.address);

        // EC ports 0x66 (cmd/status) and 0x62 (data)
        if (port == 0x66u) {
            if (!r.write) {
                rep.value = ecObfReady_ ? 0x01u : 0x00u;
            } else {
                const std::uint8_t cmd = static_cast<std::uint8_t>(r.value & 0xffu);
                if (cmd == 0x80u) {
                    ecState_ = EcState::ReadAddr;
                } else if (cmd == 0x81u) {
                    ecState_ = EcState::WriteAddr;
                }
            }
            return rep;
        }
        if (port == 0x62u) {
            if (!r.write) {
                rep.value = ecPendingRead_;
                ecObfReady_ = false;
            } else {
                const std::uint8_t val = static_cast<std::uint8_t>(r.value & 0xffu);
                if (ecState_ == EcState::ReadAddr) {
                    const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(ecBank_) << 8) | val);
                    const auto it = ecRam.find(k);
                    ecPendingRead_ = (it != ecRam.end()) ? it->second : 0u;
                    ecObfReady_ = true;
                    ecState_ = EcState::Idle;
                } else if (ecState_ == EcState::WriteAddr) {
                    ecPendingAddr_ = val;
                    ecState_ = EcState::WriteData;
                } else if (ecState_ == EcState::WriteData) {
                    if (ecPendingAddr_ == 0xffu) {
                        ecBank_ = val;
                    } else {
                        const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(ecBank_) << 8) | ecPendingAddr_);
                        ecRam[k] = val;
                        ecRamWriteLog.push_back(std::make_pair(k, val));
                        ++ecRamWrites;
                        // Trigger bank 0 EC-SMBus / EC-I2C completion immediately
                        if (ecBank_ == 0u && ecPendingAddr_ == 0x00u && val != 0u) {
                            const std::uint8_t addr = ecRam[0x0002u];
                            const std::uint8_t reg = ecRam[0x0003u];
                            const std::uint16_t sk = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8) | reg);
                            std::uint8_t sts = ecSmbusStatus;
                            if (val == 0x06u) { // Write Byte
                                ecSmbRegs[sk] = ecRam[0x0004u];
                            } else if (val == 0x07u) { // Read Byte
                                const auto sit = ecSmbRegs.find(sk);
                                ecRam[0x0004u] = (sit != ecSmbRegs.end()) ? sit->second : 0u;
                            } else if (val == 0x30u) { // Wr_EC_I2C_Cmd
                                const std::uint8_t len = ecRam[0x0024u];
                                for (std::uint8_t i = 0; i < len && i < 32u; ++i) {
                                    ecSmbRegs[static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8) | static_cast<std::uint8_t>(reg + i))] =
                                        ecRam[static_cast<std::uint16_t>(0x0004u + i)];
                                }
                            } else if (val == 0x31u) { // Rd_EC_I2C_Cmd
                                const std::uint8_t len = ecRam[0x0024u];
                                auto qit = ecI2cReadQueue.find(addr);
                                if (qit != ecI2cReadQueue.end() && !qit->second.empty()) {
                                    const std::vector<std::uint8_t> front = qit->second.front();
                                    qit->second.erase(qit->second.begin());
                                    for (std::uint8_t i = 0; i < len && i < front.size() && i < 32u; ++i) {
                                        ecRam[static_cast<std::uint16_t>(0x0004u + i)] = front[i];
                                    }
                                }
                            } else if (val == 0x02u || val == 0x03u || val == 0x04u || val == 0x05u) {
                                // Probe opcodes
                                if (!ecProbeHits.empty() && ecProbeHits.count(addr) == 0u) {
                                    sts = 0x10u; // NACK
                                }
                            }
                            ecRam[0x0001u] = sts;
                        }
                    }
                    ecState_ = EcState::Idle;
                }
            }
            return rep;
        }

        // AMD FCH SMBus Port I/O 0x0b00..0x0b0f
        if (port >= 0x0b00u && port <= 0x0b0fu) {
            const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0b00u);
            if (!r.write) {
                if (off == 0x00u) rep.value = fchSmbSts_;
                else if (off == 0x05u) rep.value = fchSmbDat0_;
                else if (off == 0x06u) rep.value = fchSmbDat1_;
                else rep.value = 0u;
            } else {
                const std::uint8_t v = static_cast<std::uint8_t>(r.value & 0xffu);
                if (off == 0x00u) {
                    fchSmbSts_ = static_cast<std::uint8_t>(fchSmbSts_ & ~v);
                } else if (off == 0x02u) {
                    if ((v & 0x40u) != 0u) {
                        const std::uint8_t addr = static_cast<std::uint8_t>(fchSmbAddr_ & 0xfeu);
                        const bool isRead = (fchSmbAddr_ & 0x01u) != 0u;
                        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8) | fchSmbCmd_);
                        if (isRead) {
                            const auto it = fchSmbRegs.find(key);
                            fchSmbDat0_ = (it != fchSmbRegs.end()) ? it->second : 0x55u;
                        } else {
                            fchSmbRegs[key] = fchSmbDat0_;
                            ++fchSmbWrites;
                        }
                        fchSmbSts_ = 0x02u; // INTR complete, not busy
                    }
                } else if (off == 0x03u) {
                    fchSmbCmd_ = v;
                } else if (off == 0x04u) {
                    fchSmbAddr_ = v;
                } else if (off == 0x05u) {
                    fchSmbDat0_ = v;
                } else if (off == 0x06u) {
                    fchSmbDat1_ = v;
                }
            }
            return rep;
        }

        // Unmapped legacy 0xefa0 floats high (0xff -> immediate -EBUSY) when BAR4 is relocated
        if (intelSmbIoBase != 0xefa0u && port >= 0xefa0u && port <= 0xefafu) {
            ++intelSmbIoOps;
            if (!r.write) rep.value = 0xffu;
            return rep;
        }

        // Intel PCH SMBus Port I/O (default 0xefa0..0xefaf or discovered BAR4 e.g. 0x0780..0x078f)
        if (port >= intelSmbIoBase && port <= static_cast<std::uint16_t>(intelSmbIoBase + 0x0fu)) {
            if (intelSmbIoBase == 0xefa0u) ++intelSmbIoOps;
            else ++bar4SmbIoOps;
            const std::uint8_t off = static_cast<std::uint8_t>(port - intelSmbIoBase);
            if (!r.write) {
                if (off == 0x00u) rep.value = smbSts_;
                else if (off == 0x05u) rep.value = smbDat0_;
                else if (off == 0x06u) rep.value = smbDat1_;
                else rep.value = 0u;
            } else {
                const std::uint8_t v = static_cast<std::uint8_t>(r.value & 0xffu);
                if (off == 0x00u) {
                    smbSts_ = static_cast<std::uint8_t>(smbSts_ & ~v);
                } else if (off == 0x02u) {
                    if ((v & 0x40u) != 0u) {
                        const std::uint8_t addr = static_cast<std::uint8_t>(smbAddr_ & 0xfeu);
                        const bool isRead = (smbAddr_ & 0x01u) != 0u;
                        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8) | smbCmd_);
                        if (isRead) {
                            const auto it = smbRegs.find(key);
                            smbDat0_ = (it != smbRegs.end()) ? it->second : 0x55u;
                        } else {
                            smbRegs[key] = smbDat0_;
                            ++smbWrites;
                        }
                        smbSts_ = 0x02u; // INTR complete, not busy
                    }
                } else if (off == 0x03u) {
                    smbCmd_ = v;
                } else if (off == 0x04u) {
                    smbAddr_ = v;
                } else if (off == 0x05u) {
                    smbDat0_ = v;
                } else if (off == 0x06u) {
                    smbDat1_ = v;
                }
            }
            return rep;
        }

        return rep;
    }

    enum class EcState { Idle, ReadAddr, WriteAddr, WriteData };
    std::uint32_t smnIndex_ = 0;
    EcState ecState_ = EcState::Idle;
    std::uint8_t ecBank_ = 0;
    std::uint8_t ecPendingAddr_ = 0;
    std::uint8_t ecPendingRead_ = 0;
    bool ecObfReady_ = false;
    std::uint8_t smbSts_ = 0;
    std::uint8_t smbCmd_ = 0;
    std::uint8_t smbAddr_ = 0;
    std::uint8_t smbDat0_ = 0;
    std::uint8_t smbDat1_ = 0;
    std::uint8_t fchSmbSts_ = 0;
    std::uint8_t fchSmbCmd_ = 0;
    std::uint8_t fchSmbAddr_ = 0;
    std::uint8_t fchSmbDat0_ = 0;
    std::uint8_t fchSmbDat1_ = 0;
};

struct BorrowedBackend final : public HardwareBackend {
    HardwareBackend &ref;
    explicit BorrowedBackend(HardwareBackend &r) : ref(r) {}
    Reply execute(const Request &req) override { return ref.execute(req); }
    CpuIdReply cpuid(unsigned c, std::uint32_t l, std::uint32_t s) override { return ref.cpuid(c, l, s); }
    Backend backend(Space sp) const override { return ref.backend(sp); }
};

std::string invokeD06(MockAmdHardware &hw,
                      const std::vector<std::string> &args,
                      int expectedCode,
                      unsigned *factoryCallsOut = nullptr) {
    unsigned calls = 0;
    BackendFactory factory = [&hw, &calls]() -> std::unique_ptr<HardwareBackend> {
        ++calls;
        return std::unique_ptr<HardwareBackend>(new BorrowedBackend(hw));
    };
    std::ostringstream oss;
    const int rc = runR9D06Command(args, oss, factory);
    if (factoryCallsOut) *factoryCallsOut = calls;
    if (rc != expectedCode) {
        std::cerr << "Expected exit " << expectedCode << " got " << rc << " for:";
        for (std::size_t i = 0; i < args.size(); ++i) std::cerr << ' ' << args[i];
        std::cerr << "\nOutput: " << oss.str() << std::endl;
    }
    assert(rc == expectedCode);
    // Verify emitted JSON is always valid bounded JSON!
    const std::string text = oss.str();
    assert(!text.empty());
    capture_json::Parser parser(text, 4u * 1024u * 1024u, 65536u);
    const capture_json::Json parsed = parser.parse();
    assert(parsed.kind == capture_json::Json::Object);
    assert(parsed.has("schema_version"));
    assert(parsed.has("ok"));
    return text;
}

void testApiAndCatalogParity() {
    assert(isR9D06Command("r9-amd-oc"));
    assert(!isR9D06Command("r9-intel-ctl"));
    assert(!isR9D06Command(""));

    const char *help = r9D06HelpAppendix();
    assert(help != nullptr);
    const std::string helpStr(help);

    const R9ParityEntry *entry = findR9ParityByCliCommand("r9-amd-oc");
    assert(entry != nullptr);
    assert(entry->domain == "D06");
    assert(entry->safety == R9WriteSafety::ExplicitApplyConfirm);
    assert(entry->cliSubcommands.size() == 11u);
    for (std::size_t i = 0; i < entry->cliSubcommands.size(); ++i) {
        assert(helpStr.find(entry->cliSubcommands[i]) != std::string::npos);
    }

    MockAmdHardware hw;
    unsigned calls = 0;
    // Usage errors MUST reject BEFORE factory() is called.
    invokeD06(hw, {"r9-amd-oc"}, 2, &calls);
    assert(calls == 0u);
    invokeD06(hw, {"r9-amd-oc", "no-such-sub"}, 2, &calls);
    assert(calls == 0u);
    invokeD06(hw, {"r9-amd-oc", "detect", "--bogus"}, 2, &calls);
    assert(calls == 0u);
    invokeD06(hw, {"r9-amd-oc", "detect", "--apply"}, 2, &calls);
    assert(calls == 0u);
}

void testDetectSubcommand() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // 1. Live Strix Halo detection (read-only, no --apply)
    hw.hostPciId = 0x15071022u;
    const std::string j1 = invokeD06(
        hw, {"r9-amd-oc", "detect", "--brand", "Ryzen 9 7950X3D", "--action", "AMDcpu", "--json"}, 0, &calls);
    assert(calls == 1u);
    assert(hw.totalWrites == 0u);
    assert(j1.find("\"is_strix_halo\":true") != std::string::npos);
    assert(j1.find("\"is_gpt\":true") != std::string::npos);
    assert(j1.find("\"known_raphael_sku\":true") != std::string::npos);
    assert(j1.find("\"target_panel\":\"cpufunctions\"") != std::string::npos);

    // 2. Non-AMD Replay hidden slot prealloc leak audit
    hw.hostPciId = 0x80861234u;
    const std::string j2 = invokeD06(
        hw, {"r9-amd-oc", "detect", "--action", "actionAMD_OC_Slipper", "--mode", "replay"}, 0, &calls);
    assert(j2.find("\"is_amd\":false") != std::string::npos);
    assert(j2.find("\"prealloc_leak_witnessed\":true") != std::string::npos);

    // 3. Offline --capture FILE (zero factory calls!)
    TempFileGuard cap("detect.json", "{\"pci_id\":\"0x14a41022\",\"physical_cores\":32}");
    const std::string j3 = invokeD06(
        hw, {"r9-amd-oc", "detect", "--capture", cap.path, "--action", "actionAMD_Monitor"}, 0, &calls);
    assert(calls == 0u);
    assert(j3.find("\"offline\":true") != std::string::npos);
    assert(j3.find("\"hardware_accessed\":false") != std::string::npos);
    assert(j3.find("\"is_tr5\":true") != std::string::npos);
    assert(j3.find("\"target_panel\":\"amd_am4\"") != std::string::npos);
}

void testStrixPmSubcommand() {
    MockAmdHardware hw;
    const std::uint64_t base = UINT64_C(0x100000);
    const unsigned numCores = 16u;

    auto seedRange = [&](std::uint64_t off, std::size_t count, float startVal) {
        for (std::size_t i = 0; i < count; ++i) {
            hw.mmio[base + off + i * 4u] = floatToBits(startVal + static_cast<float>(i));
        }
    };
    seedRange(0x000u, 69u, 100.0f);
    seedRange(0x114u, 10u, 200.0f);
    seedRange(0x13cu, 5u, 300.0f);
    seedRange(0x154u, 47u, 400.0f);
    seedRange(0x2a0u, 24u, 500.0f);
    seedRange(0x300u, 31u, 600.0f);
    seedRange(0x4e0u, 14u, 700.0f);
    seedRange(0x544u, 14u, 750.0f);
    seedRange(0x694u, 8u, 800.0f);
    seedRange(0x6d4u, 8u, 850.0f);
    seedRange(0x8f4u, 5u, 900.0f);
    seedRange(0xb6cu, 9u, 950.0f);
    seedRange(0xbb0u, 17u * numCores, 1000.0f);

    unsigned calls = 0;
    // Live read-only (works without --apply)
    const std::string jSafe = invokeD06(
        hw, {"r9-amd-oc", "strix-pm", "--base", "0x100000", "--cores", "16",
             "--layout-version", "0x640105", "--mode", "safe"}, 0, &calls);
    assert(calls == 1u);
    assert(hw.totalWrites == 0u);
    assert(jSafe.find("\"same_boot_verified\":false") != std::string::npos);
    assert(jSafe.find("\"physical_unit_verified\":false") != std::string::npos);
    assert(jSafe.find("\"version_stored_in_ctor\":true") != std::string::npos);
    assert(jSafe.find("\"table_version\":\"0x00640105\"") != std::string::npos);
    assert(jSafe.find("\"throttle_count\":32") != std::string::npos);
    assert(jSafe.find("\"VDD Voltage\"") != std::string::npos);

    // Replay mode witnesses skipped tableVersion store
    const std::string jRep = invokeD06(
        hw, {"r9-amd-oc", "strix-pm", "--base", "0x100000", "--cores", "16",
             "--layout-version", "0x640105", "--mode", "replay"}, 0, &calls);
    assert(jRep.find("\"version_stored_in_ctor\":false") != std::string::npos);
    assert(jRep.find("\"table_version\":\"0x00000000\"") != std::string::npos);
    assert(jRep.find("\"same_boot_verified\":false") != std::string::npos);

    // Offline --capture FILE (zero factory calls!)
    TempFileGuard cap("strix_pm.json",
                      "{\"board\":\"gpt\",\"action\":\"r84-s03-strix-halo-pm\","
                      "\"inputs\":{\"mode\":\"safe\",\"num_cores\":8,\"layout_version\":6553861,"
                      "\"pm_words\":{\"0x118\":1.15,\"0x154\":50.0}}}");
    const std::string jOff = invokeD06(hw, {"r9-amd-oc", "strix-pm", "--capture", cap.path}, 0, &calls);
    assert(calls == 0u);
    assert(jOff.find("\"offline\":true") != std::string::npos);
    assert(jOff.find("\"same_boot_verified\":false") != std::string::npos);
    assert(jOff.find("\"per_core_cols\":8") != std::string::npos);
}

void testCpuFunctionsSubcommand() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // 1. Offline read-only ops (no --apply, 0 factory calls)
    const std::string jList = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "smn-list",
             "--raw-list", "PPT,GfxVidMargin,TDC"}, 0, &calls);
    assert(calls == 0u);
    assert(jList.find("GfxVidMargin") == std::string::npos);
    assert(jList.find("Strix Halo TDC VDD 0x38") != std::string::npos);

    const std::string jDram = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "dram-encode", "--dram-mv", "1350"}, 0, &calls);
    assert(calls == 0u);
    assert(jDram.find("\"encoded_hex\":\"0x0f\"") != std::string::npos);

    const std::string jErr = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "smu-error-name", "--status", "0xfd"}, 0, &calls);
    assert(calls == 0u);
    assert(jErr.find("BIOSSMC_Result_CmdRejectedPrereq ") != std::string::npos);

    const std::string jPbList = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "perfbias-list", "--preset", "7zip-8dimm"}, 0, &calls);
    assert(calls == 0u);
    assert(jPbList.find("\"needs_x3d_flush\":true") != std::string::npos);
    assert(jPbList.find("\"msr_count\":13") != std::string::npos);

    const std::string jTabRep = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "tab-refresh", "--tab", "7", "--mode", "replay"}, 0, &calls);
    assert(calls == 0u);
    assert(jTabRep.find("\"legacy_quirk_witnessed\":true") != std::string::npos);

    // 2. Live read-only bclk-read, imax-warn & smbus-read (no --apply required)
    // D06-BUG-3: Backend 0 FCH MISC 0x10 [12:4]=0 (100 MHz) + [28:25]=4 (0.25 MHz) -> 100.25 MHz
    hw.mmio[UINT64_C(0xfed80e10)] = (4u << 25) | (0u << 4);
    const std::string jBclkR = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "bclk-read", "--backend", "0"}, 0, &calls);
    assert(calls == 1u);
    assert(jBclkR.find("\"bclk_mhz\":100.25") != std::string::npos);

    // D06-BUG-1: Backend 2 EC-SMBus 0xd2:0x10 with buf[1]=0xe4 (>= 0x40) masks & 0x3f -> 100.0 MHz
    hw.ecI2cReadQueue[0xd2u] = {{0x44u, 0xe4u}};
    const std::string jBclk2R = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "bclk-read", "--backend", "2"}, 0, &calls);
    assert(calls == 1u);
    assert(jBclk2R.find("\"bclk_mhz\":100") != std::string::npos);

    // Delta-46 #20: read-only imax-warn on Shimada (dual-rail "OC Mode IMax Rail0", 0x88/0xac/0x84 & 0xa0/0xb0/0x90)
    hw.ecProbeHits = {0x88u, 0xa0u};
    hw.ecI2cReadQueue[0x88u] = {{0x00u, 0, 0, 0}, {100u, 0, 0, 0}, {0x00u, 0, 0, 0}, {90u, 0, 0, 0}};
    hw.ecI2cReadQueue[0xa0u] = {{0x00u, 0, 0, 0}, {80u, 0, 0, 0}};
    const std::string jImax = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "imax-warn", "--shimada",
             "--vrm-type", "0x781", "--addr", "0x88"}, 0, &calls);
    assert(calls == 1u);
    assert(jImax.find("\"dual_rail\":true") != std::string::npos);
    assert(jImax.find("\"rail0_label\":\"OC Mode IMax Rail0\"") != std::string::npos);
    assert(jImax.find("\"rail0_warn_a\":360") != std::string::npos);
    assert(jImax.find("\"rail1_warn_a\":320") != std::string::npos);
    hw.ecProbeHits.clear();

    hw.fchSmbRegs[0x3001u] = 0xabu;
    hw.intelSmbIoOps = 0u;
    const std::string jSmbR = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "smbus-read", "--port", "0", "--addr", "0x30", "--reg", "0x01"}, 0, &calls);
    assert(calls == 1u);
    assert(jSmbR.find("\"value_hex\":\"0xab\"") != std::string::npos);
    assert(jSmbR.find("\"resolved_bus\":\"amd-fch-smb\"") != std::string::npos);
    assert(hw.intelSmbIoOps == 0u); // NEVER touch Intel 0xefa0 on AMD!

    // 3. --apply GATE: every write op MUST fail with exit 2 and 0 factory calls without --apply!
    const char *const kWriteArgs[][6] = {
        {"r9-amd-oc", "cpufunctions", "--op", "tdc-thm", "--value", "120"},
        {"r9-amd-oc", "cpufunctions", "--op", "limits", "--ppt", "200"},
        {"r9-amd-oc", "cpufunctions", "--op", "oc-enable3", "--gpt", nullptr},
        {"r9-amd-oc", "cpufunctions", "--op", "curve-opt", "--value", "-15"},
        {"r9-amd-oc", "cpufunctions", "--op", "fmax", "--offset-mhz", "200"},
        {"r9-amd-oc", "cpufunctions", "--op", "perfbias", "--preset", "AIDA"},
        {"r9-amd-oc", "cpufunctions", "--op", "hotkey", "--freq-mhz", "5200"},
        {"r9-amd-oc", "cpufunctions", "--op", "pstate", "--pstate", "0"},
        {"r9-amd-oc", "cpufunctions", "--op", "dram-mv", "--dram-mv", "1350"}
    };
    const unsigned writesBefore = hw.totalWrites;
    for (std::size_t i = 0; i < sizeof(kWriteArgs) / sizeof(kWriteArgs[0]); ++i) {
        std::vector<std::string> argv;
        for (std::size_t j = 0; j < 6u; ++j) {
            if (kWriteArgs[i][j] != nullptr) argv.push_back(kWriteArgs[i][j]);
        }
        invokeD06(hw, argv, 2, &calls);
        assert(calls == 0u);
    }
    assert(hw.totalWrites == writesBefore);

    // 4. Live write operations WITH --apply
    // D06-BUG-4 + Delta-46 #18: Strix Halo TDC scales *1000 and sends 0x38 + 0x39 + 0x3a!
    const std::string jTdc = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "tdc-thm", "--value", "120", "--apply"}, 0, &calls);
    assert(calls == 1u);
    assert(jTdc.find("mp1_c2pmsg(0x38,120000)") != std::string::npos);
    assert(jTdc.find("mp1_c2pmsg(0x39,120000)") != std::string::npos);
    assert(jTdc.find("mp1_c2pmsg(0x3a,120000)") != std::string::npos);

    // Strix Halo THM: sends 0x37 (unscaled) and skips 0x38!
    const std::string jThmSh = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "tdc-thm", "--thm", "--value", "95", "--apply"}, 0, &calls);
    assert(jThmSh.find("mp1_c2pmsg(0x37,95)") != std::string::npos);
    assert(jThmSh.find("mp1_c2pmsg(0x38") == std::string::npos);

    // Non-Strix GPT THM: sends BOTH 0x37 AND 0x38!
    hw.hostPciId = 0x11221022u;
    const std::string jThmGpt = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "tdc-thm", "--thm", "--value", "95", "--apply"}, 0, &calls);
    assert(jThmGpt.find("mp1_c2pmsg(0x37,95)") != std::string::npos);
    assert(jThmGpt.find("mp1_c2pmsg(0x38,95)") != std::string::npos);

    // Delta-46 #17: oc-enable3 across all 3 paths (GPT -> 0x58+0x18; Phoenix -> 0x18; legacy -> 0x25)
    const std::string jEn3Gpt = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "oc-enable3", "--apply"}, 0, &calls);
    assert(jEn3Gpt.find("smu_cmd2(0x58,1)") != std::string::npos);
    assert(jEn3Gpt.find("mp1_c2pmsg(0x18,1)") != std::string::npos);

    hw.hostPciId = 0x14b51022u; // Phoenix
    const std::string jEn3Phx = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "oc-enable3", "--apply"}, 0, &calls);
    assert(jEn3Phx.find("mp1_c2pmsg(0x18,1)") != std::string::npos);
    assert(jEn3Phx.find("smu_cmd2(0x58") == std::string::npos);

    hw.hostPciId = 0x14d81022u; // Raphael (non-GPT, non-Phoenix)
    const std::string jEn3Leg = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "oc-enable3", "--apply"}, 0, &calls);
    assert(jEn3Leg.find("smu_cmd2(0x25,1)") != std::string::npos);
    hw.hostPciId = 0x15071022u; // restore Strix Halo default

    // D06-BUG-2: bclk-write backend 2 writes EC Bank 2 0xc3 (RMW) + 0xc4 TWICE + 0xc0 strobe!
    hw.ecRam[0x02c3u] = 0xa5u;
    hw.ecRam[0x02c4u] = 0x3cu;
    hw.ecRamWriteLog.clear();
    const std::string jBclk2W = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "bclk-write", "--backend", "2",
             "--current-mhz", "100.0", "--target-mhz", "101.0", "--apply"}, 0, &calls);
    assert(jBclk2W.find("ec_clkgen_delta(5)") != std::string::npos);
    assert(hw.ecRam[0x02c3u] == 0xa5u);
    assert(hw.ecRam[0x02c4u] == 0x41u);
    assert(hw.ecRam[0x02c0u] == 0x01u);
    unsigned c4WriteCount = 0;
    for (std::size_t i = 0; i < hw.ecRamWriteLog.size(); ++i) {
        if (hw.ecRamWriteLog[i].first == 0x02c4u && hw.ecRamWriteLog[i].second == 0x41u) ++c4WriteCount;
    }
    assert(c4WriteCount == 2u);

    const std::string jCo = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "curve-opt", "--per-core", "--ccd", "1", "--core", "3",
             "--value", "-10", "--apply"}, 0, &calls);
    assert(jCo.find("smu_cmd2(0x4b)") != std::string::npos);

    const std::string jPb = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "perfbias", "--preset", "7zip-8dimm",
             "--logical-cpus", "2", "--flush-words", "1024", "--apply"}, 0, &calls);
    assert(jPb.find("\"x3d_flush_count\":2") != std::string::npos);
    assert(hw.msrWrites >= 24u);

    const std::string jHkRep = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "hotkey", "--hotkey", "alt-a",
             "--freq-mhz", "5100", "--mode", "replay", "--apply"}, 0, &calls);
    assert(jHkRep.find("cpufunctions_amdhk_linux_noop_timer") != std::string::npos);

    // Delta-46 #16: ccx-profile emits Wr_ocvid(1250 = 0x4e2) before per-CCX writes!
    const std::string jCcxRep = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "ccx-profile",
             "--ccx-mhz", "5000,4900,0,0,0,0,0,4800", "--mode", "replay", "--apply"}, 0, &calls);
    assert(jCcxRep.find("Wr_ocvid(1250)") != std::string::npos);
    assert(jCcxRep.find("cpufunctions_ccx0_double_write") != std::string::npos);

    // P-State default-enabled + D06-BUG-5 Zen 5 12-bit FID (hostPciId is Strix Halo -> isGpt=true!)
    hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)] = 0u;
    hw.msrs[MockAmdHardware::msrKey(1u, 0xc0010064u)] = 0u;
    const std::string jPstDef = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "pstate", "--pstate", "0", "--fid", "1040",
             "--did", "8", "--vid", "64", "--logical-cpus", "2", "--apply"}, 0, &calls);
    assert(jPstDef.find("pstate_zen5_msr(0xc0010064)") != std::string::npos);
    assert((hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)] & (UINT64_C(1) << 63)) != 0u);
    assert((hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)] & 0xfffu) == 0x410u);
    assert((hw.msrs[MockAmdHardware::msrKey(1u, 0xc0010064u)] & (UINT64_C(1) << 63)) != 0u);

    // P-State explicit --enable with --freq-mhz 5200 on Zen 5 encodes 5200/5 = 0x410 in [11:0]
    hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)] = 0u;
    const std::string jPst = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "pstate", "--pstate", "0", "--freq-mhz", "5200",
             "--vid", "64", "--logical-cpus", "2", "--enable", "--apply"}, 0, &calls);
    assert(jPst.find("pstate_zen5_msr(0xc0010064)") != std::string::npos);
    assert((hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)] & (UINT64_C(1) << 63)) != 0u);
    assert((hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)] & 0xfffu) == 0x410u);

    // P-State explicit --disable clears PstateEn bit 63
    const std::string jPstDis = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "pstate", "--pstate", "0", "--fid", "160",
             "--did", "8", "--vid", "64", "--logical-cpus", "2", "--disable", "--apply"}, 0, &calls);
    assert(jPstDis.find("pstate_zen5_msr(0xc0010064)") != std::string::npos);
    assert((hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)] & (UINT64_C(1) << 63)) == 0u);
    assert((hw.msrs[MockAmdHardware::msrKey(1u, 0xc0010064u)] & (UINT64_C(1) << 63)) == 0u);

    // P-State conflicting --enable and --disable rejected before factory()
    invokeD06(hw, {"r9-amd-oc", "cpufunctions", "--op", "pstate", "--pstate", "0",
                   "--enable", "--disable", "--apply"}, 2, &calls);
    assert(calls == 0u);

    hw.intelSmbIoOps = 0u;
    const std::string jDramW = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "dram-mv", "--rail-kind", "0",
             "--dram-mv", "1350", "--apply"}, 0, &calls);
    assert(jDramW.find("smb0(0x22:0x03=0x0f)") != std::string::npos);
    assert(jDramW.find("\"resolved_bus\":\"amd-fch-smb\"") != std::string::npos);
    assert(hw.fchSmbRegs[0x2203u] == 0x0fu);
    assert(hw.intelSmbIoOps == 0u); // NEVER touch Intel 0xefa0 on AMD!

    // 5. Offline --capture FILE (board capture)
    TempFileGuard cap("cpufunc_pb.json",
                      "{\"schema\":1,\"pci_vendor\":4130,\"board\":\"global\","
                      "\"action\":\"r84-s03-cpufunctions-perfbias\","
                      "\"inputs\":{\"mode\":\"safe\",\"preset\":\"AIDA\",\"logical_cpus\":2}}");
    const std::string jCap = invokeD06(hw, {"r9-amd-oc", "cpufunctions", "--capture", cap.path}, 0, &calls);
    assert(calls == 0u);
    assert(jCap.find("\"offline\":true") != std::string::npos);
    assert(jCap.find("\"msr_writes\"") != std::string::npos);
}

void testPercoreCppcSubcommand() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // 1. Offline decode-p0 (dfs=9 safe vs replay, dfs=0 rejected)
    // fid=180 (0xb4), dfs=9 -> 0x09b4
    const std::string jDfs9Safe = invokeD06(
        hw, {"r9-amd-oc", "percore-cppc", "--op", "decode-p0", "--msr-p0", "0x09b4", "--mode", "safe"}, 0, &calls);
    assert(calls == 0u);
    assert(jDfs9Safe.find("\"p0_freq_mhz\":4000") != std::string::npos);
    assert(jDfs9Safe.find("\"dfs_eq_9_bug_witnessed\":false") != std::string::npos);

    const std::string jDfs9Rep = invokeD06(
        hw, {"r9-amd-oc", "percore-cppc", "--op", "decode-p0", "--msr-p0", "0x09b4", "--mode", "replay"}, 0, &calls);
    assert(calls == 0u);
    assert(jDfs9Rep.find("\"p0_freq_mhz\":3600") != std::string::npos);
    assert(jDfs9Rep.find("\"dfs_eq_9_bug_witnessed\":true") != std::string::npos);

    invokeD06(hw, {"r9-amd-oc", "percore-cppc", "--op", "decode-p0", "--msr-p0", "0x00b4"}, 3, &calls);
    assert(calls == 0u);

    // 2. Live read (no --apply required)
    // PState0: fid=200 (0xc8), did=8 -> 5000 MHz; CPPC: nomPerf=100, maxPerf=80 -> 3975 MHz
    hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)] = 0x08c8u;
    hw.msrs[MockAmdHardware::msrKey(0u, 0xc00102b3u)] = (0x80u << 24) | (50u << 16) | (100u << 8) | 80u;

    const std::string jRead = invokeD06(hw, {"r9-amd-oc", "percore-cppc", "--cpu", "0"}, 0, &calls);
    assert(calls == 1u);
    assert(jRead.find("\"p0_freq_mhz\":5000") != std::string::npos);
    assert(jRead.find("\"freq_mhz\":3975") != std::string::npos);

    // 3. Live write WITHOUT --apply -> exit 2, 0 factory calls!
    const unsigned writesBefore = hw.msrWrites;
    invokeD06(hw, {"r9-amd-oc", "percore-cppc", "--cpu", "0", "--freq-mhz", "4500"}, 2, &calls);
    assert(calls == 0u);
    assert(hw.msrWrites == writesBefore);

    // 4. Live write WITH --apply -> updates MSR 0xC00102B3!
    const std::string jWrite = invokeD06(
        hw, {"r9-amd-oc", "percore-cppc", "--cpu", "0", "--freq-mhz", "4500", "--apply"}, 0, &calls);
    assert(calls == 1u);
    assert(hw.msrWrites == writesBefore + 1u);
    assert(jWrite.find("\"write_applied\":true") != std::string::npos);
    assert(jWrite.find("\"freq_mhz\":4475") != std::string::npos ||
           jWrite.find("\"freq_mhz\":4500") != std::string::npos);

    // 5. Offline --capture FILE (board capture)
    TempFileGuard cap("percore_cppc.json",
                      "{\"schema\":1,\"pci_vendor\":4130,\"board\":\"global\","
                      "\"action\":\"r84-s03-percore-cppc\","
                      "\"inputs\":{\"mode\":\"safe\",\"msr_c0010064_lo\":\"0x000008c8\","
                      "\"msr_c00102b3_lo\":\"0x80326450\"}}");
    const std::string jCap = invokeD06(hw, {"r9-amd-oc", "percore-cppc", "--capture", cap.path}, 0, &calls);
    assert(calls == 0u);
    assert(jCap.find("\"offline\":true") != std::string::npos);
    assert(jCap.find("\"p0_mhz\"") != std::string::npos);

    // 6. R14 explicit write mask & zero-restore regressions (9950X3D2-like Zen 5 MSRs)
    {
        hw.cpuidLeaves[0x00000001u].words[0] = 0x00b40f40u; // Family 0x1A
        const std::uint64_t hiBits = UINT64_C(0x1234567800000000);
        hw.msrs[MockAmdHardware::msrKey(15u, 0xc0010064u)] = UINT64_C(0x800000004ab3444c); // 5500 MHz
        hw.msrs[MockAmdHardware::msrKey(15u, 0xc00102b3u)] = hiBits | UINT64_C(0x0000abab); // max=171, nom=171, des=0, epp=0

        // (a) --op write --epp 1 --apply preserves existing max_perf=171 (does NOT clobber to 0!)
        const unsigned wBeforeA = hw.msrWrites;
        const std::string jEpp1 = invokeD06(
            hw, {"r9-amd-oc", "percore-cppc", "--cpu", "15", "--op", "write", "--epp", "1", "--apply"}, 0, &calls);
        assert(calls == 1u);
        assert(hw.msrWrites == wBeforeA + 1u);
        assert(hw.msrs[MockAmdHardware::msrKey(15u, 0xc00102b3u)] == (hiBits | UINT64_C(0x0100abab)));
        assert(jEpp1.find("\"write_applied\":true") != std::string::npos);
        assert(jEpp1.find("\"max_perf\":171") != std::string::npos);
        assert(jEpp1.find("\"nom_perf\":171") != std::string::npos);
        assert(jEpp1.find("\"des_perf\":0") != std::string::npos);
        assert(jEpp1.find("\"epp\":1") != std::string::npos);
        assert(jEpp1.find("\"freq_mhz\":5475") != std::string::npos);

        // (b) --op write --epp 0 --apply ACTUALLY clears epp from 1 back to 0 while preserving max_perf=171!
        const unsigned wBeforeB = hw.msrWrites;
        const std::string jEpp0 = invokeD06(
            hw, {"r9-amd-oc", "percore-cppc", "--cpu", "15", "--op", "write", "--epp", "0", "--apply"}, 0, &calls);
        assert(calls == 1u);
        assert(hw.msrWrites == wBeforeB + 1u);
        assert(hw.msrs[MockAmdHardware::msrKey(15u, 0xc00102b3u)] == (hiBits | UINT64_C(0x0000abab)));
        assert(jEpp0.find("\"max_perf\":171") != std::string::npos);
        assert(jEpp0.find("\"nom_perf\":171") != std::string::npos);
        assert(jEpp0.find("\"des_perf\":0") != std::string::npos);
        assert(jEpp0.find("\"epp\":0") != std::string::npos);
        assert(jEpp0.find("\"freq_mhz\":5475") != std::string::npos);

        // (c) --op write --des-perf 0 --nom-perf 0 --apply writes 0 cleanly while preserving max_perf & epp!
        hw.msrs[MockAmdHardware::msrKey(15u, 0xc00102b3u)] = hiBits | UINT64_C(0x0564abab); // epp=5, des=100, nom=171, max=171
        const unsigned wBeforeC = hw.msrWrites;
        const std::string jZeroNomDes = invokeD06(
            hw, {"r9-amd-oc", "percore-cppc", "--cpu", "15", "--op", "write",
                 "--des-perf", "0", "--nom-perf", "0", "--apply"}, 0, &calls);
        assert(calls == 1u);
        assert(hw.msrWrites == wBeforeC + 1u);
        assert(hw.msrs[MockAmdHardware::msrKey(15u, 0xc00102b3u)] == (hiBits | UINT64_C(0x050000ab)));
        assert(jZeroNomDes.find("\"write_applied\":true") != std::string::npos);
        assert(jZeroNomDes.find("\"max_perf\":171") != std::string::npos);
        assert(jZeroNomDes.find("\"nom_perf\":0") != std::string::npos);
        assert(jZeroNomDes.find("\"des_perf\":0") != std::string::npos);
        assert(jZeroNomDes.find("\"epp\":5") != std::string::npos);
        assert(jZeroNomDes.find("\"freq_mhz\":0") != std::string::npos);

        // Readback of nom_perf==0 via --op read still fails with rc=3 (-EINVAL div-by-zero guard)
        const std::string jReadZeroNom = invokeD06(
            hw, {"r9-amd-oc", "percore-cppc", "--cpu", "15", "--op", "read"}, 3, &calls);
        assert(calls == 1u);
        assert(jReadZeroNom.find("\"error\":-22") != std::string::npos);

        // (d) --op write --apply with zero field flags -> -EINVAL (rc=2, 0 HW calls!)
        const unsigned wBeforeD = hw.msrWrites;
        const std::string jEmpty = invokeD06(
            hw, {"r9-amd-oc", "percore-cppc", "--cpu", "15", "--op", "write", "--apply"}, 2, &calls);
        assert(calls == 0u);
        assert(hw.msrWrites == wBeforeD);
        assert(jEmpty.find("\"error\":-22") != std::string::npos);
        assert(jEmpty.find("\"hardware_accessed\":false") != std::string::npos);

        // --op write --freq-mhz 0 --apply without --max-perf -> -EINVAL (rc=2, 0 HW calls!)
        const std::string jFreqZero = invokeD06(
            hw, {"r9-amd-oc", "percore-cppc", "--cpu", "15", "--op", "write", "--freq-mhz", "0", "--apply"}, 2, &calls);
        assert(calls == 0u);
        assert(hw.msrWrites == wBeforeD);
        assert(jFreqZero.find("\"error\":-22") != std::string::npos);
    }
}

void testClkStretchSubcommand() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // 1. Offline 20-sample stream (no --apply, 0 factory calls)
    std::ostringstream sampleArg;
    for (int i = 0; i < 20; ++i) {
        if (i > 0) sampleArg << ';';
        sampleArg << "98.0,5.20,5.00";
    }
    const std::string jSafe = invokeD06(
        hw, {"r9-amd-oc", "clkstretch", "--samples", sampleArg.str(), "--restarts", "3", "--mode", "safe"}, 0, &calls);
    assert(calls == 0u);
    assert(jSafe.find("\"complete\":true") != std::string::npos);
    assert(jSafe.find("\"sample_count\":20") != std::string::npos);
    assert(jSafe.find("\"leaked_timer_count\":0") != std::string::npos);

    const std::string jRep = invokeD06(
        hw, {"r9-amd-oc", "clkstretch", "--samples", sampleArg.str(), "--restarts", "3", "--mode", "replay"}, 0, &calls);
    assert(calls == 0u);
    assert(jRep.find("\"leaked_timer_count\":2") != std::string::npos);

    // 2. Live read-only delta APERF/MPERF sampling (no --apply; 20 samples default, --interval-ms 0 fast mock)
    // fid=200, did=8 -> 5000 MHz (5.0 GHz); delta aperf/mperf = 90000/100000 = 0.90 -> eff 4.5 GHz -> stretch 500 MHz
    hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010293u)] = (80u << 14) | (8u << 8) | 200u;
    hw.msrs[MockAmdHardware::msrKey(0u, 0x000000e7u)] = 1000u;
    hw.msrs[MockAmdHardware::msrKey(0u, 0x000000e8u)] = 900u;
    hw.mperfStep = 100000u;
    hw.aperfStep = 90000u;
    const std::string jLive = invokeD06(
        hw, {"r9-amd-oc", "clkstretch", "--cpu", "0", "--interval-ms", "0"}, 0, &calls);
    assert(calls == 1u);
    assert(jLive.find("\"hardware_accessed\":true") != std::string::npos);
    assert(jLive.find("\"samples_ingested\":20") != std::string::npos);
    assert(jLive.find("\"sample_count\":20") != std::string::npos);
    assert(jLive.find("\"complete\":true") != std::string::npos);
    assert(jLive.find("\"stretch_detected\":true") != std::string::npos);
    hw.mperfStep = 0u;
    hw.aperfStep = 0u;

    // 3. Offline --capture FILE
    TempFileGuard cap("clkstretch.json",
                      "{\"board\":\"global\",\"action\":\"r84-s03-clkstretch\","
                      "\"inputs\":{\"mode\":\"safe\",\"samples\":[{\"c0\":95,\"set\":5.1,\"eff\":4.9}]}}");
    const std::string jCap = invokeD06(hw, {"r9-amd-oc", "clkstretch", "--capture", cap.path}, 0, &calls);
    assert(calls == 0u);
    assert(jCap.find("\"sample_count\":1") != std::string::npos);
}

void testSlipSubcommand() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // 1. Offline parse of 19-line vs 18-line profile file
    std::ostringstream sav19;
    for (int i = 0; i < 16; ++i) sav19 << (i == 0 ? "5200\n" : "0\n");
    sav19 << "1250\n40\n0\n";
    TempFileGuard f19("slip19.sav", sav19.str());
    const std::string jParse = invokeD06(
        hw, {"r9-amd-oc", "slip", "--op", "parse", "--profile-file", f19.path, "--mode", "safe"}, 0, &calls);
    assert(calls == 0u);
    assert(jParse.find("\"manual_voltage_mode\":false") != std::string::npos);
    assert(jParse.find("\"legacy_18_line_bug_witnessed\":false") != std::string::npos);

    const std::string jParseRep = invokeD06(
        hw, {"r9-amd-oc", "slip", "--op", "parse", "--profile-file", f19.path, "--mode", "replay"}, 0, &calls);
    assert(calls == 0u);
    assert(jParseRep.find("\"manual_voltage_mode\":true") != std::string::npos);
    assert(jParseRep.find("\"legacy_18_line_bug_witnessed\":true") != std::string::npos);

    // 2. Live step WITHOUT --apply -> exit 2, 0 factory calls!
    invokeD06(hw, {"r9-amd-oc", "slip", "--op", "step", "--ccx-mhz", "5200", "--voltage-mv", "1250",
                   "--load-threshold", "40", "--cpu-load", "80", "--temp-c", "60"}, 2, &calls);
    assert(calls == 0u);

    // 3. Live step WITH --apply (safe activates OC; replay hits Linux GetCPULoad()==0 stub!)
    const std::string jStepSafe = invokeD06(
        hw, {"r9-amd-oc", "slip", "--op", "step", "--ccx-mhz", "5200", "--voltage-mv", "1250",
             "--load-threshold", "40", "--cpu-load", "80", "--temp-c", "60", "--apply"}, 0, &calls);
    assert(calls == 1u);
    assert(jStepSafe.find("\"oc_active\":true") != std::string::npos);
    assert(jStepSafe.find("\"linux_stub_triggered\":false") != std::string::npos);

    const std::string jStepRep = invokeD06(
        hw, {"r9-amd-oc", "slip", "--op", "step", "--ccx-mhz", "5200", "--voltage-mv", "1250",
             "--load-threshold", "40", "--cpu-load", "80", "--temp-c", "60", "--mode", "replay", "--apply"}, 0, &calls);
    assert(jStepRep.find("\"oc_active\":false") != std::string::npos);
    assert(jStepRep.find("\"linux_stub_triggered\":true") != std::string::npos);

    // 4. Offline --capture FILE (board capture)
    TempFileGuard cap("slip.json",
                      "{\"schema\":1,\"pci_vendor\":4130,\"board\":\"global\","
                      "\"action\":\"r84-s03-slip\","
                      "\"inputs\":{\"mode\":\"safe\",\"cpu_load_pct\":75,\"temp_c\":60,"
                      "\"sav_lines\":[\"5200\",\"0\",\"0\",\"0\",\"0\",\"0\",\"0\",\"0\","
                      "\"0\",\"0\",\"0\",\"0\",\"0\",\"0\",\"0\",\"0\",\"1250\",\"40\",\"0\"]}}");
    const std::string jCap = invokeD06(hw, {"r9-amd-oc", "slip", "--capture", cap.path}, 0, &calls);
    assert(calls == 0u);
    assert(jCap.find("\"offline\":true") != std::string::npos);
    assert(jCap.find("\"oc_active\"") != std::string::npos);
}

void testByCoreSubcommand() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // 1. Offline parse & malformed CSV rejection
    const std::string jParse = invokeD06(
        hw, {"r9-amd-oc", "bycore", "--op", "parse", "--core-csv", "2,5400,5300,0,0,1280;4,5100,5000,0,0,1220"}, 0, &calls);
    assert(calls == 0u);
    assert(jParse.find("\"threshold\":4") != std::string::npos);

    invokeD06(hw, {"r9-amd-oc", "bycore", "--op", "parse", "--core-csv", "2,5400,5300"}, 2, &calls);
    assert(calls == 0u);

    // 2. Live step WITHOUT --apply -> exit 2, 0 factory calls!
    invokeD06(hw, {"r9-amd-oc", "bycore", "--op", "step", "--core-csv", "2,5200,5100,0,0,1250",
                   "--core-c0", "90,85,10,5", "--power-w", "140"}, 2, &calls);
    assert(calls == 0u);

    // 3. Live step WITH --apply -> issues SMU writes!
    const unsigned smuBefore = hw.smuMessages;
    const std::string jStep = invokeD06(
        hw, {"r9-amd-oc", "bycore", "--op", "step", "--core-csv", "2,5200,5100,0,0,1250",
             "--core-c0", "90,85,10,5", "--power-w", "140", "--apply"}, 0, &calls);
    assert(calls == 1u);
    assert(hw.smuMessages > smuBefore);
    assert(jStep.find("Loaded Cores: 2") != std::string::npos);

    // 4. Offline --capture FILE (board capture)
    TempFileGuard cap("bycore.json",
                      "{\"schema\":1,\"pci_vendor\":4130,\"board\":\"global\","
                      "\"action\":\"r84-s03-bycore\","
                      "\"inputs\":{\"core_rules_csv\":\"2,5200,5100,0,0,1250\","
                      "\"core_count\":8,\"power_w\":120,\"core_c0\":[90,85,10,5]}}");
    const std::string jCap = invokeD06(hw, {"r9-amd-oc", "bycore", "--capture", cap.path}, 0, &calls);
    assert(calls == 0u);
    assert(jCap.find("\"offline\":true") != std::string::npos);
    assert(jCap.find("Loaded Cores: 2") != std::string::npos);
}

void testXfrSimSubcommand() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // 1. Offline model evaluation (no --apply, empirical_model_unverified=true)
    const std::string jEval = invokeD06(
        hw, {"r9-amd-oc", "xfr-sim", "--op", "eval", "--model", "all", "--gt8-cores",
             "--features", "1,1,1,1,1,1,1,1,1,1,1,1,1,1,1"}, 0, &calls);
    assert(calls == 0u);
    assert(jEval.find("\"empirical_model_unverified\":true") != std::string::npos);

    // 2. Live temp-guard WITHOUT --apply -> exit 2, 0 factory calls!
    invokeD06(hw, {"r9-amd-oc", "xfr-sim", "--op", "temp-guard", "--temp-c", "95", "--oc-enabled"}, 2, &calls);
    assert(calls == 0u);

    // 3. Live temp-guard WITH --apply at 95C -> thermal trip!
    const std::string jTrip = invokeD06(
        hw, {"r9-amd-oc", "xfr-sim", "--op", "temp-guard", "--temp-c", "95", "--oc-enabled", "--apply"}, 0, &calls);
    assert(calls == 1u);
    assert(jTrip.find("\"thermal_tripped\":true") != std::string::npos);
    assert(jTrip.find("\"oc_enabled\":false") != std::string::npos);

    // 4. Live close safe vs replay xfrloop2 leak
    const std::string jCloseSafe = invokeD06(
        hw, {"r9-amd-oc", "xfr-sim", "--op", "close", "--loop-connected", "--loop2-connected", "--apply"}, 0, &calls);
    assert(jCloseSafe.find("\"xfr_loop2_connected\":false") != std::string::npos);
    assert(jCloseSafe.find("\"legacy_loop2_leak_witnessed\":false") != std::string::npos);

    const std::string jCloseRep = invokeD06(
        hw, {"r9-amd-oc", "xfr-sim", "--op", "close", "--loop-connected", "--loop2-connected",
             "--mode", "replay", "--apply"}, 0, &calls);
    assert(jCloseRep.find("\"xfr_loop2_connected\":true") != std::string::npos);
    assert(jCloseRep.find("\"legacy_loop2_leak_witnessed\":true") != std::string::npos);

    // 5. Offline --capture FILE (board capture)
    TempFileGuard cap("xfr_sim.json",
                      "{\"schema\":1,\"pci_vendor\":4130,\"board\":\"global\","
                      "\"action\":\"r84-s03-xfr-sim\","
                      "\"inputs\":{\"mode\":\"safe\",\"temp_c\":95,\"gt8_cores\":true,"
                      "\"vid_features\":[1,1,1,1,1,1,1,1,1,1,1,1,1,1,1]}}");
    const std::string jCap = invokeD06(hw, {"r9-amd-oc", "xfr-sim", "--capture", cap.path}, 0, &calls);
    assert(calls == 0u);
    assert(jCap.find("\"offline\":true") != std::string::npos);
    assert(jCap.find("empirical_model_unverified=true") != std::string::npos);
}

void testAmdVfSubcommand() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // 1. Offline decode-msr, dispatch, score, model, reader-step, worker-shutdown, export-csv
    // fid=200 (0xc8), did=8, vid=200 (0xc8) -> 5000 MHz, 1245 mV
    const std::uint64_t msrVal = (UINT64_C(200) << 14) | (UINT64_C(8) << 8) | UINT64_C(200);
    const std::string jDec = invokeD06(
        hw, {"r9-amd-oc", "amdvf", "--op", "decode-msr", "--msr", r9HexString(msrVal, 8u)}, 0, &calls);
    assert(calls == 0u);
    assert(jDec.find("\"freq_mhz\":5000") != std::string::npos);
    assert(jDec.find("\"vid_mv\":1245") != std::string::npos);
    assert(jDec.find("\"empirical_model_unverified\":true") != std::string::npos);

    // did == 0 rejected
    invokeD06(hw, {"r9-amd-oc", "amdvf", "--op", "decode-msr", "--msr", "0x000000c8"}, 3, &calls);
    assert(calls == 0u);

    const std::string jDisp = invokeD06(
        hw, {"r9-amd-oc", "amdvf", "--op", "dispatch", "--button", "get-max-freq",
             "--raphael", "--brand", "Ryzen 7 7800X3D"}, 0, &calls);
    assert(calls == 0u);
    assert(jDisp.find("\"uses_raphael_path\":true") != std::string::npos);
    assert(jDisp.find("\"known_raphael_sku\":true") != std::string::npos);

    const std::string jScore = invokeD06(
        hw, {"r9-amd-oc", "amdvf", "--op", "score", "--elapsed-sec", "10",
             "--scale-a", "2000000", "--scale-b", "500000", "--scale-x", "4"}, 0, &calls);
    assert(calls == 0u);
    assert(jScore.find("\"scaleit_result\":4") != std::string::npos);

    const std::string jMod = invokeD06(
        hw, {"r9-amd-oc", "amdvf", "--op", "model", "--model", "voltc", "--features", "0,0,0"}, 0, &calls);
    assert(calls == 0u);
    assert(jMod.find("\"value\":930") != std::string::npos);
    assert(jMod.find("\"empirical_model_unverified\":true") != std::string::npos);

    const std::string jReader = invokeD06(
        hw, {"r9-amd-oc", "amdvf", "--op", "reader-step", "--worker-kind", "trace",
             "--core-c0", "75,10", "--core-set", "5.2,3.0", "--core-eff", "5.1,2.9", "--bclk-mhz", "250"}, 0, &calls);
    assert(calls == 0u);
    assert(jReader.find("\"clamped_bclk_mhz\":100") != std::string::npos);

    const std::string jShutSafe = invokeD06(
        hw, {"r9-amd-oc", "amdvf", "--op", "worker-shutdown", "--worker-count", "4", "--mode", "safe"}, 0, &calls);
    assert(calls == 0u);
    assert(jShutSafe.find("\"leaked_worker_count\":0") != std::string::npos);

    const std::string jShutRep = invokeD06(
        hw, {"r9-amd-oc", "amdvf", "--op", "worker-shutdown", "--worker-count", "4", "--mode", "replay"}, 0, &calls);
    assert(calls == 0u);
    assert(jShutRep.find("\"leaked_worker_count\":4") != std::string::npos);

    // 2. Live read-only live-msr (no --apply required)
    hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010293u)] = msrVal;
    const std::string jLiveMsr = invokeD06(hw, {"r9-amd-oc", "amdvf", "--op", "live-msr", "--cpu", "0"}, 0, &calls);
    assert(calls == 1u);
    assert(jLiveMsr.find("\"freq_mhz\":5000") != std::string::npos);

    // 3. Live sweep WITHOUT --apply -> exit 2, 0 factory calls!
    invokeD06(hw, {"r9-amd-oc", "amdvf", "--op", "sweep", "--freq-mhz", "5200", "--vid-mv", "1250"}, 2, &calls);
    assert(calls == 0u);

    // 4. Live sweep WITH --apply -> exercises SMU + MSR readback!
    const std::string jSweep = invokeD06(
        hw, {"r9-amd-oc", "amdvf", "--op", "sweep", "--freq-mhz", "5200", "--vid-mv", "1250", "--apply"}, 0, &calls);
    assert(calls == 1u);
    assert(jSweep.find("\"readback_freq_mhz\":5000") != std::string::npos);
    assert(jSweep.find("\"empirical_model_unverified\":true") != std::string::npos);

    // 5. Offline --capture FILE (board capture)
    TempFileGuard cap("amdvf.json",
                      "{\"schema\":1,\"pci_vendor\":4130,\"board\":\"global\","
                      "\"action\":\"r84-s03-amdvf\","
                      "\"inputs\":{\"mode\":\"safe\",\"msr_c0010293_lo\":\"0x003208c8\","
                      "\"elapsed_sec\":10,\"worker_count\":4}}");
    const std::string jCap = invokeD06(hw, {"r9-amd-oc", "amdvf", "--capture", cap.path}, 0, &calls);
    assert(calls == 0u);
    assert(jCap.find("\"offline\":true") != std::string::npos);
    assert(jCap.find("\"msr_freq_mhz\"") != std::string::npos);
}

void assertGraniteHonestyInvariants(const std::string &json) {
    assert(json.find("\"same_boot_verified\":false") != std::string::npos);
    assert(json.find("\"mp5_commit_verified\":false") != std::string::npos);
    assert(json.find("\"physical_core_binding_verified\":false") != std::string::npos);
    assert(json.find("\"physical_unit_verified\":false") != std::string::npos);
    assert(json.find("\"runtime_write_enabled\":false") != std::string::npos);
    assert(json.find("\"hardware_accessed\":false") != std::string::npos);
    // Negative assertions: NEVER emit true for same_boot_verified or mp5_commit_verified!
    assert(json.find("\"same_boot_verified\":true") == std::string::npos);
    assert(json.find("\"mp5_commit_verified\":true") == std::string::npos);
}

void testGraniteAuditSubcommand() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // 1. Read-only boundaries-only (works without --apply, rejects --apply)
    const std::string jBounds = invokeD06(hw, {"r9-amd-oc", "granite-audit", "--boundaries-only"}, 0, &calls);
    assert(calls == 0u);
    assertGraniteHonestyInvariants(jBounds);
    assert(jBounds.find("\"boundary_count\":4") != std::string::npos);
    assert(jBounds.find("granite/mp5-commit") != std::string::npos);

    invokeD06(hw, {"r9-amd-oc", "granite-audit", "--apply"}, 2, &calls);
    assert(calls == 0u);

    // 2. Raw 1828-byte (0x620105) binary capture with one NaN (-EDOM preserved!) + --full-words
    std::string bin1828(1828u, '\0');
    // Put a valid float 1.25f at word 49 (byte offset 49*4 = 196) and qNaN at word 10 (byte offset 40)
    const std::uint32_t f125 = floatToBits(1.25f);
    const std::uint32_t qnan = 0x7fc00001u;
    std::memcpy(&bin1828[49u * 4u], &f125, 4u);
    std::memcpy(&bin1828[10u * 4u], &qnan, 4u);
    TempFileGuard fBin("granite_620105.bin", bin1828);

    const std::string jBin = invokeD06(
        hw, {"r9-amd-oc", "granite-audit", "--capture", fBin.path, "--full-words"}, 0, &calls);
    assert(calls == 0u);
    assertGraniteHonestyInvariants(jBin);
    assert(jBin.find("\"version\":\"0x00620105\"") != std::string::npos);
    assert(jBin.find("\"common_words\":301") != std::string::npos);
    assert(jBin.find("\"unit_anchored_common\":41") != std::string::npos);
    assert(jBin.find("\"traced_uncalibrated_common\":19") != std::string::npos);
    assert(jBin.find("\"unlabelled_common\":241") != std::string::npos);
    assert(jBin.find("\"array_rows\":30") != std::string::npos);
    assert(jBin.find("\"non_finite_words\":1") != std::string::npos);
    assert(jBin.find("\"format\":\"octool-r8-granite-pm-raw-audit\"") != std::string::npos);

    // 3. Raw 2452-byte (0x620205) binary capture
    std::string bin2452(2452u, '\0');
    TempFileGuard fBin2("granite_620205.bin", bin2452);
    const std::string jBin2 = invokeD06(
        hw, {"r9-amd-oc", "granite-audit", "--capture", fBin2.path}, 0, &calls);
    assert(calls == 0u);
    assertGraniteHonestyInvariants(jBin2);
    assert(jBin2.find("\"version\":\"0x00620205\"") != std::string::npos);
    assert(jBin2.find("\"target_slots\":2") != std::string::npos);
    assert(jBin2.find("\"core_slots\":16") != std::string::npos);

    // 4. MUTATION CHECK: capture spoofing same_boot_verified=true or mp5_commit_verified=true MUST fail!
    TempFileGuard fSpoof1("granite_spoof1.json",
                          "{\"inputs\":{\"same_boot_verified\":true,\"version\":\"0x00620105\",\"raw_hex\":\"00\"}}");
    const std::string jSpoof1 = invokeD06(
        hw, {"r9-amd-oc", "granite-audit", "--capture", fSpoof1.path}, 3, &calls);
    assert(calls == 0u);
    assertGraniteHonestyInvariants(jSpoof1);

    TempFileGuard fSpoof2("granite_spoof2.json",
                          "{\"inputs\":{\"mp5_commit_verified\":true,\"version\":\"0x00620105\",\"raw_hex\":\"00\"}}");
    const std::string jSpoof2 = invokeD06(
        hw, {"r9-amd-oc", "granite-audit", "--capture", fSpoof2.path}, 3, &calls);
    assert(calls == 0u);
    assertGraniteHonestyInvariants(jSpoof2);

    // 5. BCLK scaling rejected on Granite PM (-ENOTSUP) while still keeping honesty invariants!
    const std::string jBclk = invokeD06(
        hw, {"r9-amd-oc", "granite-audit", "--capture", fBin.path, "--bclk-mhz", "100"}, 3, &calls);
    assert(calls == 0u);
    assertGraniteHonestyInvariants(jBclk);
}

void testTr5FallbackSubcommand() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // 1. Offline read-only ops (no --apply, 0 factory calls)
    const std::string jMbec = invokeD06(
        hw, {"r9-amd-oc", "tr5-fallback", "--op", "mbec-boundaries"}, 0, &calls);
    assert(calls == 0u);
    assert(jMbec.find("\"boundary_count\":4") != std::string::npos);
    assert(jMbec.find("\"new_elf_mbec_evidence_added\":false") != std::string::npos);

    const std::string jLl = invokeD06(
        hw, {"r9-amd-oc", "tr5-fallback", "--op", "loadline-lookup", "--level", "4", "--offset-mv", "-25"}, 0, &calls);
    assert(calls == 0u);
    assert(jLl.find("\"cswtch283_word\":\"0xc88c\"") != std::string::npos);

    // 2. Live read-only probe-ecsmb (no --apply required)
    const std::string jProbe = invokeD06(
        hw, {"r9-amd-oc", "tr5-fallback", "--op", "probe-ecsmb", "--addr", "0x88"}, 0, &calls);
    assert(calls == 1u);
    assert(jProbe.find("\"present\":true") != std::string::npos);

    // 3. --apply GATE: all 6 write ops MUST fail with exit 2 and 0 factory calls without --apply!
    const char *const kTr5WriteOps[] = {"first", "second", "bclk", "mb2-first", "mb2-second", "rw-ecram"};
    const unsigned ecWritesBefore = hw.ecRamWrites;
    for (std::size_t i = 0; i < sizeof(kTr5WriteOps) / sizeof(kTr5WriteOps[0]); ++i) {
        invokeD06(hw, {"r9-amd-oc", "tr5-fallback", "--op", kTr5WriteOps[i]}, 2, &calls);
        assert(calls == 0u);
    }
    assert(hw.ecRamWrites == ecWritesBefore);

    // 4. Live write operations WITH --apply
    const std::string jFirst = invokeD06(
        hw, {"r9-amd-oc", "tr5-fallback", "--op", "first",
             "--edits", "lineEdit=1250,lineEdit_4=1820", "--enable-checked", "--apply"}, 0, &calls);
    assert(calls == 1u);
    assert(jFirst.find("\"applied_modal_shown\":true") != std::string::npos);
    assert(hw.ecRamWrites > ecWritesBefore);

    const std::string jSecond = invokeD06(
        hw, {"r9-amd-oc", "tr5-fallback", "--op", "second",
             "--edits", "lineEdit_8=4,lineEdit_13=5,lineEdit_15=6", "--mode", "replay", "--apply"}, 0, &calls);
    assert(jSecond.find("\"legacy_lineedit_15_bug_triggered\":true") != std::string::npos);

    // Internal FCH MMIO BCLK
    hw.mmio[UINT64_C(0xfed80e08)] = 0x1u;
    hw.mmio[UINT64_C(0xfed80e10)] = 0x0u;
    hw.mmio[UINT64_C(0xfed80e40)] = 0x0u;
    const std::string jBclk = invokeD06(
        hw, {"r9-amd-oc", "tr5-fallback", "--op", "bclk", "--d1-5", "102.5", "--apply"}, 0, &calls);
    assert(jBclk.find("\"fch_programmed\":true") != std::string::npos);
    assert(jBclk.find("\"applied_modal_shown\":false") != std::string::npos);

    const std::string jMb2First = invokeD06(
        hw, {"r9-amd-oc", "tr5-fallback", "--op", "mb2-first",
             "--edits", "lineEdit=1200", "--enable-checked", "--apply"}, 0, &calls);
    assert(jMb2First.find("\"push_button_7_bound_on_linux_r8\":false") != std::string::npos);

    const std::string jMb2Second = invokeD06(
        hw, {"r9-amd-oc", "tr5-fallback", "--op", "mb2-second",
             "--vcore0-ll", "4", "--vcore1-ll", "5", "--apply"}, 0, &calls);
    assert(jMb2Second.find("\"addr0\":\"0x88\"") != std::string::npos);

    const std::string jRwEc = invokeD06(
        hw, {"r9-amd-oc", "tr5-fallback", "--op", "rw-ecram",
             "--offset", "0x20", "--value", "0x5a", "--bank", "0x02", "--apply"}, 0, &calls);
    assert(jRwEc.find("\"ec_write_issued\":true") != std::string::npos);
    assert(jRwEc.find("\"first_value_armed\":false") != std::string::npos);
    assert(hw.ecRam[0x0220u] == 0x5au);

    // 5. Offline --capture FILE (board capture)
    TempFileGuard cap("tr5_mbec.json",
                      "{\"schema\":1,\"pci_vendor\":4130,\"dmi_product\":\"Pro WS WRX90E-SAGE SE\","
                      "\"board\":\"wrx90e\",\"action\":\"r8-mbec-1405-boundary\",\"inputs\":{}}");
    const std::string jCap = invokeD06(hw, {"r9-amd-oc", "tr5-fallback", "--capture", cap.path}, 0, &calls);
    assert(calls == 0u);
    assert(jCap.find("\"offline\":true") != std::string::npos);
    assert(jCap.find("mbec-1405/callers") != std::string::npos);

    // D06-R10-11: TR5 BCLK write set MSR_HWCR bit 21 (lock_tsc)
    assert((hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010015u)] & (UINT64_C(1) << 21)) != 0u);
}

void testR10Wave2CliRegressions() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // 1. D06-R10-01 + D06-R10-07 + BUG-LS-CPU-03 + R13 P0 BIOS-SMU mailbox fix:
    // amdvf sweep raises SVI3 VID (201 = 0xc9, NOT raw 1250) BEFORE enabling OC and BEFORE setting all-core frequency,
    // and writes BIOS-SMU opcodes (0x28/0x24/0x26) to SMU_DATAPORT 0x03b10530 (NOT RSMU 0x03b10524)!
    hw.hostPciId = 0x14d81022u; // Raphael AM5 (BIOS-SMU 0x03b10530 for 0x28 / 0x24 / 0x26)
    hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010293u)] = (UINT64_C(200) << 14) | (UINT64_C(8) << 8) | UINT64_C(200);
    hw.smuLog.clear();
    const std::string jSweep = invokeD06(
        hw, {"r9-amd-oc", "amdvf", "--op", "sweep", "--freq-mhz", "5200", "--vid-mv", "1250", "--apply"}, 0, &calls);
    assert(calls == 1u);
    const std::size_t posVid = jSweep.find("\"cmd\":\"0x28\"");
    const std::size_t posOc = jSweep.find("\"cmd\":\"0x24\"");
    const std::size_t posFreq = jSweep.find("\"cmd\":\"0x26\"");
    assert(posVid != std::string::npos && posOc != std::string::npos && posFreq != std::string::npos);
    assert(posVid < posOc && posOc < posFreq); // VID BEFORE OC enable BEFORE freq!
    assert(jSweep.find("\"arg\":\"0xc9\"") != std::string::npos); // SVI3 (1250-245)/5 = 201 = 0xc9, NEVER 0x4e2!
    assert(jSweep.find("\"cmd\":\"0x61\"") == std::string::npos); // fabricated 0x61 gone!
    assert(hw.smuLog.size() == 3u);
    assert(hw.smuLog[0].first == 0x03b10530u && hw.smuLog[0].second == 0x28u);
    assert(hw.smuLog[1].first == 0x03b10530u && hw.smuLog[1].second == 0x24u);
    assert(hw.smuLog[2].first == 0x03b10530u && hw.smuLog[2].second == 0x26u);

    // Safe mode rejects sweep --vid-mv > 1560 before factory()!
    invokeD06(hw, {"r9-amd-oc", "amdvf", "--op", "sweep", "--freq-mhz", "5200", "--vid-mv", "1700", "--apply"}, 2, &calls);
    assert(calls == 0u);

    // 2. D06-R10-05: slip rejects --voltage-mv > 1560 or 1..799 in Safe mode
    invokeD06(hw, {"r9-amd-oc", "slip", "--op", "step", "--ccx-mhz", "5200", "--voltage-mv", "1700",
                   "--load-threshold", "40", "--cpu-load", "80", "--apply"}, 2, &calls);
    assert(calls == 0u);
    invokeD06(hw, {"r9-amd-oc", "slip", "--op", "step", "--ccx-mhz", "5200", "--voltage-mv", "600",
                   "--load-threshold", "40", "--cpu-load", "80", "--apply"}, 2, &calls);
    assert(calls == 0u);

    // 3. R10-D0708-20: cpufunctions --op limits Fields 5 & 6 (--fmax & --scalar)
    const std::string jLimAm5 = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "limits", "--raphael", "--fmax", "200", "--scalar", "10", "--apply"}, 0, &calls);
    assert(jLimAm5.find("mp1_c2pmsg(0x70,200)") != std::string::npos);
    assert(jLimAm5.find("mp1_c2pmsg(0x5b,10)") != std::string::npos);

    hw.hostPciId = 0x14801022u; // Legacy AM4
    const std::string jLimLeg = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "limits", "--fmax", "150", "--scalar", "5", "--apply"}, 0, &calls);
    assert(jLimLeg.find("mp1_c2pmsg(0x6d,150)") != std::string::npos);
    assert(jLimLeg.find("smu_cmd2(0x2f,5)") != std::string::npos);

    // 4. D06-R10-04 + BUG-LS-CPU-02: pstate preserves [62:22] and supports --vid-mv & --idd
    hw.hostPciId = 0x14d81022u; // Raphael
    hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)] = UINT64_C(0x000000014ac00000);
    const std::string jPstRmw = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "pstate", "--granite", "--pstate", "0",
             "--freq-mhz", "5000", "--vid-mv", "1250", "--logical-cpus", "1", "--apply"}, 0, &calls);
    assert(jPstRmw.find("pstate_zen5_msr(0xc0010064)") != std::string::npos);
    const std::uint64_t p0 = hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)];
    assert((p0 & 0xfffu) == 1000u && ((p0 >> 14) & 0xffu) == 201u);
    assert((p0 & UINT64_C(0x00000000ffc00000)) == UINT64_C(0x000000004ac00000)); // Idd preserved!
    assert((hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010015u)] & (UINT64_C(1) << 21)) != 0u); // lock_tsc!

    // 5. D06-R10-08: null backend factory for smbus-read / smbus-write / dram-mv fails cleanly (no crash!)
    BackendFactory nullFactory = []() -> std::unique_ptr<HardwareBackend> { return nullptr; };
    std::ostringstream ossNull;
    assert(runR9D06Command({"r9-amd-oc", "cpufunctions", "--op", "smbus-read", "--port", "0",
                            "--addr", "0x30", "--reg", "0x01"}, ossNull, nullFactory) == 3);
    ossNull.str(""); ossNull.clear();
    assert(runR9D06Command({"r9-amd-oc", "cpufunctions", "--op", "dram-mv", "--dram-mv", "1350", "--apply"},
                           ossNull, nullFactory) == 3);
}

void seedCliMockBrand(MockAmdHardware &hw, const std::string &brand) {
    char buf[48];
    std::memset(buf, 0, sizeof(buf));
    const std::size_t n = std::min<std::size_t>(brand.size(), sizeof(buf));
    for (std::size_t i = 0; i < n; ++i) buf[i] = brand[i];
    for (unsigned leafIdx = 0; leafIdx < 3u; ++leafIdx) {
        CpuIdReply rep;
        for (unsigned w = 0; w < 4u; ++w) {
            const std::size_t off = static_cast<std::size_t>(leafIdx * 16u + w * 4u);
            rep.words[w] =
                static_cast<std::uint32_t>(static_cast<unsigned char>(buf[off + 0u])) |
                (static_cast<std::uint32_t>(static_cast<unsigned char>(buf[off + 1u])) << 8) |
                (static_cast<std::uint32_t>(static_cast<unsigned char>(buf[off + 2u])) << 16) |
                (static_cast<std::uint32_t>(static_cast<unsigned char>(buf[off + 3u])) << 24);
        }
        hw.cpuidLeaves[0x80000002u + leafIdx] = rep;
    }
}

void testR11Zen5CliRegressions() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // 1. Live detect: Granite Ridge 9950X (1Ah/44h + PCI 1022:14d8, SMT-off 16P/16L)
    hw.hostPciId = 0x14d81022u;
    hw.cpuidLeaves[0x00000000u].words[0] = 0x10u;
    hw.cpuidLeaves[0x00000000u].words[1] = 0x68747541u;
    hw.cpuidLeaves[0x00000000u].words[3] = 0x69746e65u;
    hw.cpuidLeaves[0x00000000u].words[2] = 0x444d4163u;
    hw.cpuidLeaves[0x00000001u].words[0] = 0x00b40f40u; // Family 0x1A, Model 0x44, Stepping 0
    hw.cpuidLeaves[0x80000000u].words[0] = 0x80000028u;
    seedCliMockBrand(hw, "AMD Ryzen 9 9950X 16-Core Processor             ");
    hw.cpuidLeaves[0x80000008u].words[0] = 0x00003030u;
    hw.cpuidLeaves[0x80000008u].words[2] = 15u;         // 16 logical threads
    hw.cpuidLeaves[0x8000001eu].words[1] = 0x00000000u; // 1 thread/core (SMT off)

    const std::string jGranite = invokeD06(hw, {"r9-amd-oc", "detect", "--json"}, 0, &calls);
    assert(calls == 1u);
    assert(jGranite.find("\"is_amd\":true") != std::string::npos);
    assert(jGranite.find("\"is_granite\":true") != std::string::npos);
    assert(jGranite.find("\"is_raphael\":false") != std::string::npos);
    assert(jGranite.find("\"cpu_family\":26") != std::string::npos);
    assert(jGranite.find("\"cpu_model\":68") != std::string::npos);
    assert(jGranite.find("\"cpu_brand\":\"AMD Ryzen 9 9950X 16-Core Processor\"") != std::string::npos);
#ifndef __linux__
    assert(jGranite.find("\"logical_cpus\":16") != std::string::npos);
    assert(jGranite.find("\"physical_cores\":16") != std::string::npos);
    assert(jGranite.find("\"ccx_count\":2") != std::string::npos);
#endif

    // Offline detect capture with Granite Ridge cpuid_1_eax (deterministic on all OSes!)
    TempFileGuard grCap("detect_granite.json",
                        "{\"pci_id\":\"0x14d81022\",\"cpuid_1_eax\":\"0x00b40f40\","
                        "\"cpu_brand\":\"AMD Ryzen 9 9950X 16-Core Processor\","
                        "\"logical_cpus\":16,\"physical_cores\":16}");
    const std::string jGrCap = invokeD06(hw, {"r9-amd-oc", "detect", "--capture", grCap.path}, 0, &calls);
    assert(calls == 0u);
    assert(jGrCap.find("\"is_granite\":true") != std::string::npos);
    assert(jGrCap.find("\"is_raphael\":false") != std::string::npos);
    assert(jGrCap.find("\"logical_cpus\":16") != std::string::npos);
    assert(jGrCap.find("\"physical_cores\":16") != std::string::npos);
    assert(jGrCap.find("\"ccx_count\":2") != std::string::npos);

    // Shimada Peak TR5 (1Ah + 1022:14a4)
    hw.hostPciId = 0x14a41022u;
    const std::string jShimada = invokeD06(hw, {"r9-amd-oc", "detect", "--json"}, 0, &calls);
    assert(jShimada.find("\"is_shimada\":true") != std::string::npos);
    assert(jShimada.find("\"is_tr5\":true") != std::string::npos);
    assert(jShimada.find("\"is_raphael\":false") != std::string::npos);
    assert(jShimada.find("\"is_granite\":false") != std::string::npos);

    // 2. Live percore-cppc & amdvf live-msr & clkstretch on Family 0x1A (physical 9950X MSRs)
    hw.hostPciId = 0x14d81022u;
    hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)] = UINT64_C(0x800000004ab44438);
    hw.msrs[MockAmdHardware::msrKey(0u, 0xc00102b3u)] = (0x80u << 24) | (166u << 8) | 166u;
    hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010293u)] = UINT64_C(0x00000040002e8438);
    hw.msrs[MockAmdHardware::msrKey(0u, 0x000000e7u)] = 1000u;
    hw.msrs[MockAmdHardware::msrKey(0u, 0x000000e8u)] = 900u;

    const std::string jCppcZ5 = invokeD06(hw, {"r9-amd-oc", "percore-cppc", "--cpu", "0"}, 0, &calls);
    assert(calls == 1u);
    assert(jCppcZ5.find("\"p0_freq_mhz\":5400") != std::string::npos);
    assert(jCppcZ5.find("\"freq_mhz\":5375") != std::string::npos);

    const std::string jVfZ5 = invokeD06(hw, {"r9-amd-oc", "amdvf", "--op", "live-msr", "--cpu", "0"}, 0, &calls);
    assert(calls == 1u);
    assert(jVfZ5.find("\"is_zen5\":true") != std::string::npos);
    assert(jVfZ5.find("\"freq_mhz\":5400") != std::string::npos);
    assert(jVfZ5.find("\"vid_mv\":1175") != std::string::npos);

    hw.mperfStep = 100000u;
    hw.aperfStep = 90000u;
    const std::string jClkZ5 = invokeD06(
        hw, {"r9-amd-oc", "clkstretch", "--cpu", "0", "--interval-ms", "0"}, 0, &calls);
    assert(calls == 1u);
    assert(jClkZ5.find("\"sample_count\":20") != std::string::npos);
    assert(jClkZ5.find("\"complete\":true") != std::string::npos);
    {
        capture_json::Parser clkParser(jClkZ5, 65536u, 4096u);
        const capture_json::Json clkRoot = clkParser.parse();
        double avgStretch = 0.0;
        assert(R9CliOptions::parseDouble(clkRoot.at("data").at("average_stretch_mhz").text, avgStretch));
        assert(std::fabs(avgStretch - 540.0) < 0.5);
    }
    hw.mperfStep = 0u;
    hw.aperfStep = 0u;

    // 3. Offline --zen5 flag on percore-cppc decode-p0 & amdvf decode-msr
    const std::string jDecP0Z5 = invokeD06(
        hw, {"r9-amd-oc", "percore-cppc", "--op", "decode-p0",
             "--msr-p0", "0x800000004ab44438", "--zen5"}, 0, &calls);
    assert(calls == 0u);
    assert(jDecP0Z5.find("\"is_zen5\":true") != std::string::npos);
    assert(jDecP0Z5.find("\"p0_freq_mhz\":5400") != std::string::npos);

    const std::string jDecP0Z4 = invokeD06(
        hw, {"r9-amd-oc", "percore-cppc", "--op", "decode-p0",
             "--msr-p0", "0x800000004ab44438"}, 0, &calls);
    assert(calls == 0u);
    assert(jDecP0Z4.find("\"is_zen5\":false") != std::string::npos);
    assert(jDecP0Z4.find("\"p0_freq_mhz\":2800") != std::string::npos);

    invokeD06(hw, {"r9-amd-oc", "percore-cppc", "--op", "decode-p0",
                   "--msr-p0", "0x800000004ab44000", "--zen5"}, 3, &calls);
    assert(calls == 0u);

    const std::string jDecMsrZ5 = invokeD06(
        hw, {"r9-amd-oc", "amdvf", "--op", "decode-msr",
             "--msr", "0x00000040002e8438", "--zen5"}, 0, &calls);
    assert(calls == 0u);
    assert(jDecMsrZ5.find("\"is_zen5\":true") != std::string::npos);
    assert(jDecMsrZ5.find("\"freq_mhz\":5400") != std::string::npos);
    assert(jDecMsrZ5.find("\"vid_mv\":1175") != std::string::npos);

    const std::string jDecMsrZ4 = invokeD06(
        hw, {"r9-amd-oc", "amdvf", "--op", "decode-msr",
             "--msr", "0x00000040002e8438"}, 0, &calls);
    assert(calls == 0u);
    assert(jDecMsrZ4.find("\"is_zen5\":false") != std::string::npos);
    assert(jDecMsrZ4.find("\"freq_mhz\":2800") != std::string::npos);
    assert(jDecMsrZ4.find("\"vid_mv\":1175") != std::string::npos);

    invokeD06(hw, {"r9-amd-oc", "amdvf", "--op", "decode-msr",
                   "--msr", "0x00000040002e8000", "--zen5"}, 3, &calls);
    assert(calls == 0u);

    // 4. Switch bus to Raphael (Family 0x19, Model 0x61 + PCI 1022:14d8) -> Zen 4 paths preserved!
    hw.cpuidLeaves[0x00000001u].words[0] = 0x00a60f12u;
    const std::string jRaph = invokeD06(hw, {"r9-amd-oc", "detect", "--json"}, 0, &calls);
    assert(jRaph.find("\"is_raphael\":true") != std::string::npos);
    assert(jRaph.find("\"is_granite\":false") != std::string::npos);
    assert(jRaph.find("\"cpu_family\":25") != std::string::npos);
    assert(jRaph.find("\"cpu_model\":97") != std::string::npos);

    const std::string jCppcZ4 = invokeD06(hw, {"r9-amd-oc", "percore-cppc", "--cpu", "0"}, 0, &calls);
    assert(jCppcZ4.find("\"p0_freq_mhz\":2800") != std::string::npos);

    const std::string jVfZ4 = invokeD06(hw, {"r9-amd-oc", "amdvf", "--op", "live-msr", "--cpu", "0"}, 0, &calls);
    assert(jVfZ4.find("\"is_zen5\":false") != std::string::npos);
    assert(jVfZ4.find("\"freq_mhz\":2800") != std::string::npos);
    assert(jVfZ4.find("\"vid_mv\":1175") != std::string::npos);
}

void testR13CliRegressions() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // 1. 9950X3D2 dual-V-Cache L3 detection in `detect --json` (96 MiB x 2 = 192 MiB)
    hw.hostPciId = 0x14d81022u;
    seedCliMockBrand(hw, "AMD Ryzen 9 9950X3D2 16-Core Processor          ");
    const std::map<std::uint32_t, CpuIdReply> brandLeaves = hw.cpuidLeaves;
    hw.cpuidFn = [brandLeaves](unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) -> CpuIdReply {
        if (leaf == 0x00000000u) {
            CpuIdReply r;
            r.words[0] = 0x10u; r.words[1] = 0x68747541u; r.words[3] = 0x69746e65u; r.words[2] = 0x444d4163u;
            return r;
        }
        if (leaf == 0x00000001u) {
            CpuIdReply r; r.words[0] = 0x00b40f40u; r.words[1] = (cpu << 24); return r;
        }
        if (leaf == 0x80000000u) {
            CpuIdReply r; r.words[0] = 0x80000028u; return r;
        }
        if (leaf >= 0x80000002u && leaf <= 0x80000004u) {
            const auto it = brandLeaves.find(leaf);
            return (it != brandLeaves.end()) ? it->second : CpuIdReply();
        }
        if (leaf == 0x80000008u) {
            CpuIdReply r; r.words[0] = 0x00003030u; r.words[2] = 15u; return r; // 16L
        }
        if (leaf == 0x8000001eu) {
            CpuIdReply r; r.words[0] = cpu; r.words[1] = 0u; return r; // SMT off -> 16P, 2 CCD
        }
        if (leaf == 0x8000001du) {
            if (subleaf == 0u) { CpuIdReply r; r.words[0] = 1u | (1u << 5); return r; }
            if (subleaf == 1u) { CpuIdReply r; r.words[0] = 2u | (1u << 5); return r; }
            if (subleaf == 2u) { CpuIdReply r; r.words[0] = 3u | (2u << 5); return r; }
            if (subleaf == 3u) {
                // Exact live 9950X3D2 L3 leaf: 98304 sets, 16 ways, 64 B line, 8 threads/domain -> 96 MiB
                CpuIdReply r;
                r.words[0] = 115043u; r.words[1] = 62914623u; r.words[2] = 98303u; r.words[3] = 1u;
                return r;
            }
            return CpuIdReply();
        }
        return CpuIdReply();
    };

    const std::string j9950x3d2 = invokeD06(hw, {"r9-amd-oc", "detect", "--json"}, 0, &calls);
    assert(calls == 1u);
    assert(j9950x3d2.find("\"is_granite\":true") != std::string::npos);
    assert(j9950x3d2.find("\"l3_per_ccd_bytes\":100663296") != std::string::npos);
    assert(j9950x3d2.find("\"l3_total_bytes\":201326592") != std::string::npos);
    assert(j9950x3d2.find("\"is_x3d\":true") != std::string::npos);
    assert(j9950x3d2.find("\"is_dual_x3d\":true") != std::string::npos);
    assert(j9950x3d2.find("\"known_granite_sku\":true") != std::string::npos);
    assert(j9950x3d2.find("\"known_raphael_sku\":true") != std::string::npos);

    // 2. P0 Shimada BIOS-SMU mailbox 0x03b10930 vs MP1 RSMU 0x03b10924
    hw.hostPciId = 0x14a41022u; // Shimada TR5 + Family 0x1A
    hw.smuLog.clear();
    const std::string jShEn3 = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "oc-enable3", "--apply"}, 0, &calls);
    assert(jShEn3.find("smu_cmd2(0x25,1)") != std::string::npos);
    assert(hw.smuLog.size() == 1u && hw.smuLog[0].first == 0x03b10930u && hw.smuLog[0].second == 0x25u);
    hw.smuLog.clear();
    const std::string jShFmax = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "fmax", "--offset-mhz", "200", "--apply"}, 0, &calls);
    assert(jShFmax.find("set_fmax(200)") != std::string::npos);
    assert(hw.smuLog.size() == 1u && hw.smuLog[0].first == 0x03b10924u && hw.smuLog[0].second == 0x70u);
    hw.hostPciId = 0x14d81022u; // restore Granite Ridge

    // 3. Zen 5 9-bit SVI3 VID in `cpufunctions pstate` & `amdvf decode-msr` & `amdvf dispatch --granite`
    hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)] = 0u;
    const std::string jPst9 = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "pstate", "--granite", "--pstate", "0",
             "--fid", "1100", "--vid", "260", "--logical-cpus", "1", "--apply"}, 0, &calls);
    assert(jPst9.find("pstate_zen5_msr(0xc0010064)") != std::string::npos);
    const std::uint64_t p0Raw = hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)];
    assert(((p0Raw >> 32) & 1u) == 1u);
    assert(((p0Raw >> 14) & 0xffu) == 4u);
    assert((p0Raw & 0xfffu) == 1100u);
    // --vid 512 (> 0x1ff) rejected BEFORE factory()!
    invokeD06(hw, {"r9-amd-oc", "cpufunctions", "--op", "pstate", "--granite",
                   "--fid", "1100", "--vid", "512", "--apply"}, 2, &calls);
    assert(calls == 0u);

    const std::string jVf9 = invokeD06(
        hw, {"r9-amd-oc", "amdvf", "--op", "decode-msr", "--msr", "0x000000010000444c", "--granite"}, 0, &calls);
    assert(calls == 0u);
    assert(jVf9.find("\"is_zen5\":true") != std::string::npos);
    assert(jVf9.find("\"freq_mhz\":5500") != std::string::npos);
    assert(jVf9.find("\"vid_mv\":1530") != std::string::npos);

    const std::string jDispGr = invokeD06(
        hw, {"r9-amd-oc", "amdvf", "--op", "dispatch", "--button", "get-sp",
             "--granite", "--brand", "AMD Ryzen 9 9950X3D2 16-Core Processor"}, 0, &calls);
    assert(calls == 0u);
    assert(jDispGr.find("\"is_granite\":true") != std::string::npos);
    assert(jDispGr.find("\"uses_raphael_path\":true") != std::string::npos);
    assert(jDispGr.find("\"helper_name\":\"raphael_pred\"") != std::string::npos);
    assert(jDispGr.find("\"known_granite_sku\":true") != std::string::npos);

    // 4. `bycore` 2-CCD 16-core 9950X3D2 fix: NEVER writes invalid CCD 2 or CCD 3!
    hw.smuLog.clear();
    const std::string jBy2Ccd = invokeD06(
        hw, {"r9-amd-oc", "bycore", "--op", "step",
             "--core-csv", "2,5500,5400,5300,5200,1260",
             "--temp-csv", "70,4800,4800,4800,4800,1150",
             "--core-c0", "95,90,10,5",
             "--core-temp", "55,55,55,55,55,55,55,66,55,55,55,55,55,55,62,55",
             "--core-count", "16", "--ccx-count", "2", "--apply"}, 0, &calls);
    assert(calls == 1u);
    assert(jBy2Ccd.find("\"core_count\":16") != std::string::npos);
    assert(jBy2Ccd.find("\"ccx_count\":2") != std::string::npos);
    assert(jBy2Ccd.find("CCX0 Temp: 66C") != std::string::npos);
    assert(jBy2Ccd.find("CCX1 Temp: 62C") != std::string::npos);
    assert(jBy2Ccd.find("CCX2 Temp:") == std::string::npos);
    // Count 0x27 per-core writes: 2 CCDs x 8 cores = 16 messages (NOT 4 CCDs x 8 = 32!)
    unsigned freqWrites27 = 0u;
    for (std::size_t i = 0; i < hw.smuLog.size(); ++i) {
        if (hw.smuLog[i].first == 0x03b10530u && hw.smuLog[i].second == 0x27u) ++freqWrites27;
    }
    assert(freqWrites27 == 16u);
    // Parse smu_trace and ensure ONLY CCD 0 (5500 MHz) & CCD 1 (5400 MHz) were written — NEVER CCD 2 or 3!
    {
        capture_json::Parser p(jBy2Ccd, 65536u, 4096u);
        const capture_json::Json root = p.parse();
        const capture_json::Json &trace = root.at("data").at("smu_trace");
        assert(trace.kind == capture_json::Json::Array);
        unsigned ccd0Count = 0u;
        unsigned ccd1Count = 0u;
        for (std::size_t i = 0; i < trace.items.size(); ++i) {
            if (trace.items[i].at("cmd").text != "0x27") continue;
            const std::string &argText = trace.items[i].at("arg").text;
            char *endPtr = nullptr;
            const std::uint64_t argVal = static_cast<std::uint64_t>(std::strtoull(argText.c_str(), &endPtr, 0));
            assert(endPtr != nullptr && *endPtr == '\0');
            const unsigned ccd = static_cast<unsigned>((argVal >> 28) & 0xfu);
            const unsigned mhz = static_cast<unsigned>(argVal & 0xffffu);
            assert(ccd < 2u);
            if (ccd == 0u) { assert(mhz == 5500u); ++ccd0Count; }
            if (ccd == 1u) { assert(mhz == 5400u); ++ccd1Count; }
        }
        assert(ccd0Count == 8u && ccd1Count == 8u);
    }

    // 5. AM5 cpufunctions SMBus: AMD host with FCH SMBus absent MUST fail cleanly with 0 accesses to 0xefa0!
    hw.enableAmdFchSmb = false;
    hw.intelSmbIoOps = 0u;
    invokeD06(hw, {"r9-amd-oc", "cpufunctions", "--op", "smbus-read", "--port", "0",
                   "--addr", "0x30", "--reg", "0x01"}, 3, &calls);
    assert(hw.intelSmbIoOps == 0u);
    invokeD06(hw, {"r9-amd-oc", "cpufunctions", "--op", "dram-mv", "--dram-mv", "1350", "--apply"}, 3, &calls);
    assert(hw.intelSmbIoOps == 0u);
    hw.enableAmdFchSmb = true;

    // Intel host still uses mb-smb (0xefa0) cleanly
    hw.hostPciId = 0xa7008086u;
    hw.smbRegs[0x3001u] = 0x77u;
    hw.intelSmbIoOps = 0u;
    const std::string jIntelSmb = invokeD06(
        hw, {"r9-amd-oc", "cpufunctions", "--op", "smbus-read", "--port", "0",
             "--addr", "0x30", "--reg", "0x01"}, 0, &calls);
    assert(jIntelSmb.find("\"resolved_bus\":\"mb-smb\"") != std::string::npos);
    assert(jIntelSmb.find("\"value_hex\":\"0x77\"") != std::string::npos);
    assert(hw.intelSmbIoOps > 0u);
    hw.hostPciId = 0x14d81022u;

    // 6. Live clkstretch delta sampling: custom --samples 5, idle static counters, wrap-around & validation guards
    hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)] = UINT64_C(0x800000004ab3444c); // 5500 MHz
    hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010293u)] = UINT64_C(0x000000400032844c); // 5500 MHz
    hw.msrs[MockAmdHardware::msrKey(0u, 0x000000e7u)] = ~UINT64_C(0) - UINT64_C(5000); // wrap-around test!
    hw.msrs[MockAmdHardware::msrKey(0u, 0x000000e8u)] = ~UINT64_C(0) - UINT64_C(5000);
    hw.mperfStep = 100000u;
    hw.aperfStep = 95000u; // 5% stretch = 275 MHz on 5500 MHz
    const std::string jClk5 = invokeD06(
        hw, {"r9-amd-oc", "clkstretch", "--cpu", "0", "--samples", "5", "--interval-ms", "0"}, 0, &calls);
    assert(jClk5.find("\"samples_ingested\":5") != std::string::npos);
    assert(jClk5.find("\"sample_count\":5") != std::string::npos);
    assert(jClk5.find("\"complete\":false") != std::string::npos);
    {
        capture_json::Parser p(jClk5, 65536u, 4096u);
        const capture_json::Json root = p.parse();
        double avg = 0.0;
        assert(R9CliOptions::parseDouble(root.at("data").at("average_stretch_mhz").text, avg));
        assert(std::fabs(avg - 275.0) < 0.5);
    }

    // Static counters (dMperf == 0) MUST NOT fabricate stretch from cumulative ratio!
    hw.mperfStep = 0u;
    hw.aperfStep = 0u;
    hw.msrs[MockAmdHardware::msrKey(0u, 0x000000e7u)] = 100000u;
    hw.msrs[MockAmdHardware::msrKey(0u, 0x000000e8u)] = 80000u;
    const std::string jClkIdle = invokeD06(
        hw, {"r9-amd-oc", "clkstretch", "--cpu", "0", "--samples", "5", "--interval-ms", "0"}, 0, &calls);
    assert(jClkIdle.find("\"samples_ingested\":5") != std::string::npos);
    assert(jClkIdle.find("\"sample_count\":0") != std::string::npos);
    assert(jClkIdle.find("\"complete\":false") != std::string::npos);

    // Invalid --samples count and --interval-ms rejected BEFORE factory()!
    invokeD06(hw, {"r9-amd-oc", "clkstretch", "--samples", "0"}, 2, &calls);
    assert(calls == 0u);
    invokeD06(hw, {"r9-amd-oc", "clkstretch", "--samples", "101"}, 2, &calls);
    assert(calls == 0u);
    invokeD06(hw, {"r9-amd-oc", "clkstretch", "--interval-ms", "501"}, 2, &calls);
    assert(calls == 0u);
}

void testR15Tr5FchSmbCliRegressions() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // 1. G5: Live AM5/TR5 tr5-fallback routes fchSmb through AMD FCH SMBus (0x0b00),
    //    NEVER touching Intel PCH SMBus 0xefa0!
    hw.hostPciId = 0x14a41022u; // TR5 Shimada / Storm Peak
    hw.enableAmdFchSmb = true;
    hw.fchSmbWrites = 0u;
    hw.intelSmbIoOps = 0u;

    // lineEdit_7 (MC Volt) writes vrm1928(0x40)[p1,0x21] over fchSmb!
    const std::string jFirstFch = invokeD06(
        hw, {"r9-amd-oc", "tr5-fallback", "--op", "first",
             "--edits", "lineEdit_7=1200", "--apply"}, 0, &calls);
    assert(calls == 1u);
    assert(jFirstFch.find("\"resolved_fch_bus\":\"amd-fch-smb\"") != std::string::npos);
    assert(hw.fchSmbWrites >= 2u);
    assert(hw.intelSmbIoOps == 0u);

    // lineEdit_9 (VSOC LL with --probe-6c) writes vrm1928(0x40)[p1,0x28] over fchSmb!
    const unsigned fchWritesBeforeSecond = hw.fchSmbWrites;
    const std::string jSecondFch = invokeD06(
        hw, {"r9-amd-oc", "tr5-fallback", "--op", "second", "--probe-6c",
             "--edits", "lineEdit_9=4", "--apply"}, 0, &calls);
    assert(calls == 1u);
    assert(jSecondFch.find("\"resolved_fch_bus\":\"amd-fch-smb\"") != std::string::npos);
    assert(hw.fchSmbWrites > fchWritesBeforeSecond);
    assert(hw.intelSmbIoOps == 0u);

    hw.mmio[UINT64_C(0xfed80e08)] = 0x1u;
    hw.mmio[UINT64_C(0xfed80e10)] = 0x0u;
    hw.mmio[UINT64_C(0xfed80e40)] = 0x0u;
    const std::string jBclkFch = invokeD06(
        hw, {"r9-amd-oc", "tr5-fallback", "--op", "bclk", "--d1-5", "102.5", "--apply"}, 0, &calls);
    assert(calls == 1u);
    assert(jBclkFch.find("\"resolved_fch_bus\":\"amd-fch-smb\"") != std::string::npos);
    assert(hw.intelSmbIoOps == 0u);

    // 2. G5 negative guard: AMD host with FCH SMBus absent MUST fail cleanly (-ENODEV)
    //    with ZERO accesses to Intel 0xefa0!
    hw.hostPciId = 0x14d81022u; // AM5 Granite / Raphael
    hw.enableAmdFchSmb = false;
    hw.intelSmbIoOps = 0u;
    invokeD06(hw, {"r9-amd-oc", "tr5-fallback", "--op", "first",
                   "--edits", "lineEdit_7=1200", "--apply"}, 3, &calls);
    assert(calls == 1u);
    assert(hw.intelSmbIoOps == 0u);

    invokeD06(hw, {"r9-amd-oc", "tr5-fallback", "--op", "second", "--probe-6c",
                   "--edits", "lineEdit_9=4", "--apply"}, 3, &calls);
    assert(calls == 1u);
    assert(hw.intelSmbIoOps == 0u);

    invokeD06(hw, {"r9-amd-oc", "tr5-fallback", "--op", "bclk",
                   "--d1-5", "102.5", "--apply"}, 3, &calls);
    assert(calls == 1u);
    assert(hw.intelSmbIoOps == 0u);

    // EC-only tr5-fallback ops (probe-ecsmb, rw-ecram) still succeed without FCH SMBus!
    invokeD06(hw, {"r9-amd-oc", "tr5-fallback", "--op", "probe-ecsmb", "--addr", "0x88"}, 0, &calls);
    assert(hw.intelSmbIoOps == 0u);
    invokeD06(hw, {"r9-amd-oc", "tr5-fallback", "--op", "rw-ecram",
                   "--offset", "0x21", "--value", "0x3c", "--bank", "0x02", "--apply"}, 0, &calls);
    assert(hw.intelSmbIoOps == 0u);

    // 3. Non-AMD host fallback to mb-smb remains functional
    hw.hostPciId = 0xa7008086u;
    hw.enableAmdFchSmb = false;
    hw.smbWrites = 0u;
    hw.intelSmbIoOps = 0u;
    const std::string jNonAmd = invokeD06(
        hw, {"r9-amd-oc", "tr5-fallback", "--op", "first",
             "--edits", "lineEdit_7=1200", "--apply"}, 0, &calls);
    assert(calls == 1u);
    assert(jNonAmd.find("\"resolved_fch_bus\":\"mb-smb\"") != std::string::npos);
    assert(hw.smbWrites >= 2u);
    assert(hw.intelSmbIoOps > 0u);
}

CpuIdReply makeCliVendorLeaf0(const char vendor[12]) {
    CpuIdReply r;
    r.words[0] = 0x16u;
    auto pack4 = [](const char *p) -> std::uint32_t {
        return static_cast<std::uint32_t>(static_cast<unsigned char>(p[0])) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(p[1])) << 8) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(p[2])) << 16) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(p[3])) << 24);
    };
    r.words[1] = pack4(vendor + 0);
    r.words[3] = pack4(vendor + 4);
    r.words[2] = pack4(vendor + 8);
    return r;
}

void testR16AmdOnlyEnodevGuardsAndIntelCcxZero() {
    MockAmdHardware hw;
    unsigned calls = 0;

    // Configure GenuineIntel host (e.g. 26C Intel SPR-WS / W790)
    hw.hostPciId = 0x34518086u;
    hw.cpuidLeaves[0x00000000u] = makeCliVendorLeaf0("GenuineIntel");
    hw.cpuidLeaves[0x00000001u].words[0] = 0x000806f8u; // SPR 06_8F

    // 1. EXEMPT: detect live + detect --action + detect --capture (26C Intel => ccx_count == 0, NOT 7!)
    {
        const std::string jDetLive = invokeD06(hw, {"r9-amd-oc", "detect", "--json"}, 0, &calls);
        assert(calls == 1u);
        assert(jDetLive.find("\"is_amd\":false") != std::string::npos);
        assert(jDetLive.find("\"ccx_count\":0") != std::string::npos);

        const std::string jDetAct = invokeD06(
            hw, {"r9-amd-oc", "detect", "--action", "AMDcpu", "--json"}, 0, &calls);
        assert(calls == 1u);
        assert(jDetAct.find("\"is_amd\":false") != std::string::npos);
        assert(jDetAct.find("\"ccx_count\":0") != std::string::npos);
        assert(jDetAct.find("\"launched\":false") != std::string::npos);

        TempFileGuard capIntel26(
            "r16_intel26_detect.json",
            "{\"pci_id\":\"0x34518086\",\"physical_cores\":26,\"logical_cpus\":52}");
        const std::string jDetCap = invokeD06(
            hw, {"r9-amd-oc", "detect", "--capture", capIntel26.path, "--json"}, 0, &calls);
        assert(calls == 0u);
        assert(jDetCap.find("\"is_amd\":false") != std::string::npos);
        assert(jDetCap.find("\"physical_cores\":26") != std::string::npos);
        assert(jDetCap.find("\"logical_cpus\":52") != std::string::npos);
        assert(jDetCap.find("\"ccx_count\":0") != std::string::npos);
    }

    // 2. EXEMPT: granite-audit & all pure offline subcommands still succeed with 0 hardware calls
    {
        hw.totalOps = 0u;
        invokeD06(hw, {"r9-amd-oc", "granite-audit", "--boundaries-only"}, 0, &calls);
        assert(calls == 0u && hw.totalOps == 0u);
        invokeD06(hw, {"r9-amd-oc", "cpufunctions", "--op", "smn-list"}, 0, &calls);
        assert(calls == 0u && hw.totalOps == 0u);
        invokeD06(hw, {"r9-amd-oc", "percore-cppc", "--op", "decode-p0", "--msr-p0", "0x00000890"}, 0, &calls);
        assert(calls == 0u && hw.totalOps == 0u);
        invokeD06(hw, {"r9-amd-oc", "clkstretch", "--samples", "99.0,5.4,5.1"}, 0, &calls);
        assert(calls == 0u && hw.totalOps == 0u);
        invokeD06(hw, {"r9-amd-oc", "xfr-sim", "--op", "eval", "--features", "1,1,1,1"}, 0, &calls);
        assert(calls == 0u && hw.totalOps == 0u);
        invokeD06(hw, {"r9-amd-oc", "amdvf", "--op", "decode-msr", "--msr", "0x001908b0"}, 0, &calls);
        assert(calls == 0u && hw.totalOps == 0u);
        invokeD06(hw, {"r9-amd-oc", "tr5-fallback", "--op", "mbec-boundaries"}, 0, &calls);
        assert(calls == 0u && hw.totalOps == 0u);
    }

    // 3. --apply gate still runs BEFORE hw.acquire() on GenuineIntel (exit 2, 0 factory calls)
    {
        hw.totalOps = 0u;
        invokeD06(hw, {"r9-amd-oc", "cpufunctions", "--op", "limits", "--ppt", "200"}, 2, &calls);
        assert(calls == 0u && hw.totalOps == 0u);
        invokeD06(hw, {"r9-amd-oc", "percore-cppc", "--op", "write", "--epp", "1"}, 2, &calls);
        assert(calls == 0u && hw.totalOps == 0u);
        invokeD06(hw, {"r9-amd-oc", "tr5-fallback", "--op", "first", "--edits", "lineEdit=1200"}, 2, &calls);
        assert(calls == 0u && hw.totalOps == 0u);
    }

    // 4. ALL live AMD subcommands & ops refused on GenuineIntel -> exit 3, -19 (-ENODEV),
    //    hardware_accessed:false, cpu_vendor:"GenuineIntel", and literally 0 MSR/PCI/MMIO/IO/EC/SMBus ops!
    {
        const std::vector<std::vector<std::string>> liveCmds = {
            {"r9-amd-oc", "strix-pm", "--base", "0x100000", "--cores", "8"},
            // cpufunctions: all 20 live ops
            {"r9-amd-oc", "cpufunctions", "--op", "bclk-read", "--backend", "0"},
            {"r9-amd-oc", "cpufunctions", "--op", "bclk-write", "--backend", "0", "--target-mhz", "101.0", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "smbus-read", "--port", "0", "--addr", "0x30", "--reg", "0x01"},
            {"r9-amd-oc", "cpufunctions", "--op", "smbus-write", "--port", "0", "--addr", "0x30", "--reg", "0x01", "--value", "1", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "imax-warn", "--vrm-type", "0x781", "--addr", "0x88"},
            {"r9-amd-oc", "cpufunctions", "--op", "tdc-thm", "--value", "120", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "limits", "--ppt", "200", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "oc-enable3", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "curve-opt", "--value", "-10", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "fmax", "--offset-mhz", "100", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "dynamic-mem", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "one-core", "--freq-mhz", "5200", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "mailbox", "--subpanel", "0", "--cmd-hex", "0x24", "--arg", "1", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "hotkey", "--hotkey", "alt-a", "--freq-mhz", "5000", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "perfbias", "--preset", "Defaults", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "skew", "--quadrants", "5000,5000,5000,5000", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "ccx-profile", "--ccx-mhz", "5000,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "pstate", "--pstate", "0", "--fid", "160", "--did", "8", "--vid", "64", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "smuio", "--reg", "0x10", "--value", "1", "--apply"},
            {"r9-amd-oc", "cpufunctions", "--op", "dram-mv", "--dram-mv", "1350", "--apply"},
            // percore-cppc live read & write
            {"r9-amd-oc", "percore-cppc", "--op", "read", "--cpu", "0"},
            {"r9-amd-oc", "percore-cppc", "--op", "write", "--cpu", "0", "--epp", "1", "--apply"},
            // clkstretch live
            {"r9-amd-oc", "clkstretch", "--cpu", "0", "--samples", "2", "--interval-ms", "0"},
            // slip live step
            {"r9-amd-oc", "slip", "--op", "step", "--ccx-mhz", "5000,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0",
             "--voltage-mv", "1250", "--load-threshold", "50", "--temp-threshold", "85", "--cpu-load", "80", "--temp-c", "60", "--apply"},
            // bycore live step
            {"r9-amd-oc", "bycore", "--op", "step", "--core-csv", "2,5200,5100,0,0,1250",
             "--core-c0", "90,90", "--apply"},
            // xfr-sim live temp-guard & close
            {"r9-amd-oc", "xfr-sim", "--op", "temp-guard", "--temp-c", "95", "--apply"},
            {"r9-amd-oc", "xfr-sim", "--op", "close", "--oc-enabled", "--apply"},
            // amdvf live live-msr & sweep
            {"r9-amd-oc", "amdvf", "--op", "live-msr", "--cpu", "0"},
            {"r9-amd-oc", "amdvf", "--op", "sweep", "--cpu", "0", "--freq-mhz", "5000", "--vid-mv", "1250", "--apply"},
            // tr5-fallback: all 7 live ops
            {"r9-amd-oc", "tr5-fallback", "--op", "probe-ecsmb", "--addr", "0x88"},
            {"r9-amd-oc", "tr5-fallback", "--op", "rw-ecram", "--offset", "0x21", "--value", "0x3c", "--bank", "0x02", "--apply"},
            {"r9-amd-oc", "tr5-fallback", "--op", "mb2-first", "--edits", "lineEdit=1200", "--apply"},
            {"r9-amd-oc", "tr5-fallback", "--op", "mb2-second", "--vcore0-ll", "4", "--apply"},
            {"r9-amd-oc", "tr5-fallback", "--op", "first", "--edits", "lineEdit_7=1200", "--apply"},
            {"r9-amd-oc", "tr5-fallback", "--op", "second", "--edits", "lineEdit_8=4", "--apply"},
            {"r9-amd-oc", "tr5-fallback", "--op", "bclk", "--d1-5", "101.0", "--apply"}
        };

        for (std::size_t i = 0; i < liveCmds.size(); ++i) {
            hw.totalOps = 0u;
            hw.totalWrites = 0u;
            hw.smuMessages = 0u;
            hw.intelSmbIoOps = 0u;
            const std::string json = invokeD06(hw, liveCmds[i], 3, &calls);
            assert(calls == 1u);
            assert(json.find("\"error\":-19") != std::string::npos);
            assert(json.find("\"hardware_accessed\":false") != std::string::npos);
            assert(json.find("\"cpu_vendor\":\"GenuineIntel\"") != std::string::npos);
            if (liveCmds[i][1] == "strix-pm") {
                assert(json.find("\"same_boot_verified\":false") != std::string::npos);
                assert(json.find("\"physical_unit_verified\":false") != std::string::npos);
            }
            assert(hw.totalOps == 0u);
            assert(hw.totalWrites == 0u);
            assert(hw.smuMessages == 0u);
            assert(hw.intelSmbIoOps == 0u);
        }
    }

    // 5. HygonGenuine host is ALLOWED across live subcommands
    {
        hw.hostPciId = 0x14d81022u;
        hw.cpuidLeaves[0x00000000u] = makeCliVendorLeaf0("HygonGenuine");
        hw.cpuidLeaves[0x00000001u].words[0] = 0x00900f00u; // Family 0x18 (Hygon Dhyana)
        hw.mmio[UINT64_C(0xfed80e10)] = (4u << 4);
        hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010064u)] = (8u << 8) | 0xa0u; // 4000 MHz
        hw.msrs[MockAmdHardware::msrKey(0u, 0xc00102b3u)] = (166u << 8) | 166u;
        hw.msrs[MockAmdHardware::msrKey(0u, 0xc0010293u)] = (0x40u << 14) | (8u << 8) | 0xa0u;
        hw.mperfStep = 10000u;
        hw.aperfStep = 9500u;

        invokeD06(hw, {"r9-amd-oc", "strix-pm", "--base", "0x100000", "--cores", "1"}, 0, &calls);
        invokeD06(hw, {"r9-amd-oc", "cpufunctions", "--op", "bclk-read", "--backend", "0"}, 0, &calls);
        invokeD06(hw, {"r9-amd-oc", "percore-cppc", "--op", "read", "--cpu", "0"}, 0, &calls);
        invokeD06(hw, {"r9-amd-oc", "clkstretch", "--cpu", "0", "--samples", "2", "--interval-ms", "0"}, 0, &calls);
        invokeD06(hw, {"r9-amd-oc", "amdvf", "--op", "live-msr", "--cpu", "0"}, 0, &calls);
        invokeD06(hw, {"r9-amd-oc", "tr5-fallback", "--op", "probe-ecsmb", "--addr", "0x88"}, 0, &calls);
    }

    // 6. Non-AMD fallback ensureMbSmb (cli/r9_d06_cmd.cpp:570 & 3734) discovers BAR4 0x0780 (0 hits to 0xefa0)
    {
        MockAmdHardware smbHw;
        smbHw.hostPciId = 0x34518086u; // non-AMD PCI host with unpopulated mock CPUID
        smbHw.enableAmdFchSmb = false;
        smbHw.pci[MockAmdHardware::pciKey(0u, 0x1fu, 4u, 0x00u)] = 0x7aa38086u;
        smbHw.pci[MockAmdHardware::pciKey(0u, 0x1fu, 4u, 0x04u)] = 0x00000003u;
        smbHw.pci[MockAmdHardware::pciKey(0u, 0x1fu, 4u, 0x08u)] = 0x0c050011u;
        smbHw.pci[MockAmdHardware::pciKey(0u, 0x1fu, 4u, 0x20u)] = 0x00000781u; // BAR4 -> 0x0780
        smbHw.intelSmbIoBase = 0x0780u;
        smbHw.smbRegs[0x3001u] = 0x6bu;

        const std::string jSmbBar4 = invokeD06(
            smbHw, {"r9-amd-oc", "cpufunctions", "--op", "smbus-read", "--port", "0",
                    "--addr", "0x30", "--reg", "0x01"}, 0, &calls);
        assert(calls == 1u);
        assert(jSmbBar4.find("\"resolved_bus\":\"mb-smb\"") != std::string::npos);
        assert(jSmbBar4.find("\"value_hex\":\"0x6b\"") != std::string::npos);
        assert(smbHw.bar4SmbIoOps > 0u && smbHw.intelSmbIoOps == 0u);

        const unsigned bar4BeforeTr5 = smbHw.bar4SmbIoOps;
        const std::string jTr5Bar4 = invokeD06(
            smbHw, {"r9-amd-oc", "tr5-fallback", "--op", "first",
                    "--edits", "lineEdit_7=1200", "--apply"}, 0, &calls);
        assert(calls == 1u);
        assert(jTr5Bar4.find("\"resolved_fch_bus\":\"mb-smb\"") != std::string::npos);
        assert(smbHw.bar4SmbIoOps > bar4BeforeTr5 && smbHw.intelSmbIoOps == 0u);
    }
}

} // namespace

int main() {
    testApiAndCatalogParity();
    testDetectSubcommand();
    testStrixPmSubcommand();
    testCpuFunctionsSubcommand();
    testPercoreCppcSubcommand();
    testClkStretchSubcommand();
    testSlipSubcommand();
    testByCoreSubcommand();
    testXfrSimSubcommand();
    testAmdVfSubcommand();
    testGraniteAuditSubcommand();
    testTr5FallbackSubcommand();
    testR10Wave2CliRegressions();
    testR11Zen5CliRegressions();
    testR13CliRegressions();
    testR15Tr5FchSmbCliRegressions();
    testR16AmdOnlyEnodevGuardsAndIntelCcxZero();
    std::cout << "r9_d06_cli_test: ALL 11 SUBCOMMANDS + APPLY GATES + HONESTY INVARIANTS + R10/R11/R13/R15/R16 REGRESSIONS PASSED\n";
    return 0;
}
