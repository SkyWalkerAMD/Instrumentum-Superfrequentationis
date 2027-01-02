// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d07_cmd.h"
#include "core/r84_s04a_intel_ctl.h"
#include "core/r8_intel_gaps.h"
#include "core/r8_route_actions.h"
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
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace octool::cli;
using namespace octool::core;
using namespace octool::core::r84_s04a;

namespace {

#define TEST_CHECK(cond)                                                               \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            std::cerr << "TEST_CHECK failed at line " << __LINE__ << ": " #cond "\n";  \
            std::abort();                                                              \
        }                                                                              \
    } while (false)

std::string tempDirPath() {
    const char *env = std::getenv("TMPDIR");
    if (!env || env[0] == '\0') env = std::getenv("TEMP");
    if (!env || env[0] == '\0') env = std::getenv("TMP");
    if (!env || env[0] == '\0') return "/tmp";
    return std::string(env);
}

std::string joinTempPath(const std::string &leaf) {
    std::string dir = tempDirPath();
    if (!dir.empty() && dir[dir.size() - 1u] != '/' && dir[dir.size() - 1u] != '\\') {
        dir.push_back('/');
    }
    return dir + leaf;
}

void writeTextFile(const std::string &path, const std::string &content) {
    std::ofstream os(path.c_str(), std::ios::binary | std::ios::trunc);
    TEST_CHECK(static_cast<bool>(os));
    os.write(content.data(), static_cast<std::streamsize>(content.size()));
    os.flush();
    TEST_CHECK(static_cast<bool>(os));
}

struct OcmbWriteRecord {
    unsigned cpu;
    std::uint32_t cmdEdx;
    std::uint32_t dataEax;
};

struct MemWriteRecord {
    std::uint64_t address;
    int width;
    std::uint64_t value;
};

struct MockState {
    unsigned factoryCalls = 0u;
    std::uint32_t pci0000VidDid = 0x46608086u; // Intel ADL host bridge default
    std::uint32_t pci0400VidDid = 0x461d8086u; // DPTF device
    std::uint64_t mchbarBase = 0xfed10000ULL;
    std::string cpuidVendor = "GenuineIntel";
    std::string cpuidBrand = "Intel(R) Xeon(R) 6980P";
    std::uint32_t cpuidMaxLeaf = 0x16u;
    std::uint32_t cpuidLeaf1Eax = 0u;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::array<std::uint32_t, 4>> cpuidExtra;
    std::uint32_t forceOcmbReadHi = 0u;

    // Optional EC 0x66/0x62 banked RAM & EC-SMBus simulator (for end-to-end w790-refresh tests)
    bool simulateEcSmbus = false;
    std::uint8_t ecSmbus0xc4Status = 0x80u; // 0x80 = Hit, 0x84 = Miss/NACK
    bool ecSmbus0xc4BusError = false;
    unsigned ec0xc4WriteCount = 0u;
    std::uint8_t ecCurrentBank = 0u;
    std::uint8_t ecPendingCmd = 0u;
    std::uint8_t ecPendingAddr = 0u;
    bool ecHaveAddr = false;
    bool ecDataReady = false;
    std::uint8_t ecReadVal = 0u;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> ecRam;

    std::map<std::pair<unsigned, std::uint32_t>, std::uint64_t> msrs;
    std::map<std::uint64_t, std::uint64_t> mem;
    std::map<std::uint32_t, std::uint32_t> pci;

    std::uint32_t lastOcmbCmd = 0u;
    std::uint32_t lastOcmbData = 0u;
    unsigned msrReadCount = 0u;
    unsigned msrWriteCount = 0u;
    unsigned memReadCount = 0u;
    unsigned memWriteCount = 0u;
    unsigned pciReadCount = 0u;
    unsigned pciWriteCount = 0u;
    unsigned pci0400ReadCount = 0u;
    unsigned ioEcOpCount = 0u;
    std::vector<OcmbWriteRecord> ocmbWrites;
    std::vector<MemWriteRecord> memWrites;
    std::vector<std::pair<unsigned, std::uint32_t>> msrWriteLog;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> msr607Writes;

    unsigned totalNonCpuidOps() const {
        return msrReadCount + msrWriteCount + memReadCount + memWriteCount +
               pciReadCount + pciWriteCount + ioEcOpCount;
    }

    void resetOpCounters() {
        msrReadCount = 0u;
        msrWriteCount = 0u;
        memReadCount = 0u;
        memWriteCount = 0u;
        pciReadCount = 0u;
        pciWriteCount = 0u;
        pci0400ReadCount = 0u;
        ioEcOpCount = 0u;
        ocmbWrites.clear();
        memWrites.clear();
        msrWriteLog.clear();
        msr607Writes.clear();
    }

    MockState() {
        // Default Nova Lake MMIO telemetry
        // SA Perf Status @ +0x5918: ipuRatio = 24 (bits 34:27), low=100, hi=120, bit8=0 -> (120+100)*5 = 1100 mV
        mem[0xfed10000ULL + 0x5918ULL] =
            (static_cast<std::uint64_t>(24u) << 27) |
            (static_cast<std::uint64_t>(120u) << 9) |
            static_cast<std::uint64_t>(100u);
        mem[0xfed10000ULL + 0x5848ULL] = 0x00000028ULL; // SA PLL status = 40
        mem[NovaLakeCpu::kDefaultRegbar + 0x1f64ULL] = 0x00000002ULL; // bandgap bypass bit 1 = 1
        mem[0xfed10000ULL + 0x12908ULL] = 0x00000024ULL; // MEMSS QCLK = 36
        mem[0xfed10000ULL + 0xe088ULL] = 0x00000001ULL;  // geardown = 1
        // DLL BW/CB @ +0x2804: bw=5 (bits 26:23), cb1=2 (bits 28:27), cb2=3 (bits 22:21)
        mem[0xfed10000ULL + 0x2804ULL] = (5u << 23) | (2u << 27) | (3u << 21);
        mem[0xfed10000ULL + 0x5da4ULL] = 0u; // BIOS mailbox idle (bit 31 = 0)

        // Z790 timings_adl probe & tRCD WR MMIO
        mem[0xfed10000ULL + 0x4000ULL] = 0x00181818ULL;
        mem[0xfedce000ULL] = 0x00000020ULL;

        // Default MSRs
        for (unsigned c = 0u; c < 16u; ++c) {
            // MSR 0x196: ratio_raw = 300 (300 * 16.67 = 5001 MHz), vid_raw = 480 (480 * 2.5 = 1200 mV)
            msrs[std::make_pair(c, 0x196u)] = (static_cast<std::uint64_t>(480u) << 16) | 300u;
            msrs[std::make_pair(c, 0x620u)] = 0x00002818ULL;
            msrs[std::make_pair(c, 0x774u)] = 0x00003210ULL;
        }
        msrs[std::make_pair(0u, 0x1adu)] = 0x3232323234353637ULL;
        msrs[std::make_pair(0u, 0x1aeu)] = 0x0807060504030201ULL;
        msrs[std::make_pair(0u, 0x650u)] = 0x282828282a2b2c2dULL;
        msrs[std::make_pair(0u, 0x651u)] = 0x0807060504030201ULL;
        msrs[std::make_pair(0u, 0x610u)] = 0x000000000000012cULL;
        msrs[std::make_pair(0u, 0x608u)] = 0x0000000000000100ULL;
        msrs[std::make_pair(0u, 0x1fcu)] = 0x0000000000000000ULL;
        msrs[std::make_pair(0u, 0x603u)] = 0x0000000000000000ULL;
    }
};

class MockHardwareBackend final : public HardwareBackend {
public:
    explicit MockHardwareBackend(MockState &state) : state_(state) {}

    Reply execute(const Request &req) override {
        Reply rep;
        rep.error = 0;
        rep.value = 0;

        if (req.space == Space::Msr) {
            const std::uint32_t reg = static_cast<std::uint32_t>(req.address);
            if (req.write) {
                ++state_.msrWriteCount;
                state_.msrWriteLog.push_back(std::make_pair(req.cpu, reg));
                if (reg == 0x150u) {
                    const std::uint32_t edx = static_cast<std::uint32_t>((req.value >> 32) & 0xffffffffu);
                    const std::uint32_t eax = static_cast<std::uint32_t>(req.value & 0xffffffffu);
                    state_.lastOcmbCmd = edx;
                    state_.lastOcmbData = eax;
                    state_.ocmbWrites.push_back(OcmbWriteRecord{req.cpu, edx, eax});
                } else {
                    if (reg == 0x607u) {
                        state_.msr607Writes.push_back(std::make_pair(reg, req.value));
                    }
                    state_.msrs[std::make_pair(req.cpu, reg)] = req.value;
                }
                return rep;
            }
            ++state_.msrReadCount;

            if (reg == 0x150u) {
                // Return completion with bit 31 clear (status byte 0x00)
                const std::uint32_t cmdLow = state_.lastOcmbCmd & 0xfffu;
                std::uint32_t data = state_.lastOcmbData;
                if (cmdLow == 0x005u) data = 0x000186a0u;      // 100000 kHz
                else if (cmdLow == 0x205u) data = 0x00000028u;
                else if (cmdLow == 0x001u) data = 55u;
                else if (cmdLow == 0x01cu) data = (55u << 8) | 50u; // byte 1 = fused ratio 55, byte 0 = active 50
                else if (cmdLow == 0x026u) data = 0x00000006u;  // granular stepCode 6 -> 16.67 MHz
                else if (cmdLow == 0x028u) data = 0xaa000000u;  // VLimit GET upper byte preserved
                else if (cmdLow == 0x128u || cmdLow == 0x228u || cmdLow == 0x328u ||
                         cmdLow == 0x428u || cmdLow == 0x528u || cmdLow == 0x628u) {
                    data = 0xaa000000u;
                }
                else if (cmdLow == 0x810u) data = 0x00026614u;  // NPU GET readback
                else if (cmdLow == 0x710u) data = 0x0000001cu;  // NGU GET readback
                else if (cmdLow == 0x110u) data = 0x00000020u;  // GT GET readback
                else if (cmdLow == 0x210u) data = 0x00000028u;  // Ring GET readback
                else if (cmdLow == 0x610u) data = 0x00000024u;  // MemSS GET readback
                else if (cmdLow == 0x010u) data = 0x00000032u;  // Core GET readback
                else if (cmdLow == 0x014u) data = 0x00000000u;  // Override flags GET
                else if (cmdLow == 0x016u) data = 0x00000100u;  // ICCMAX GET
                else if (cmdLow == 0x018u) data = 0x00000000u;  // TVB GET
                rep.value = (static_cast<std::uint64_t>(state_.forceOcmbReadHi) << 32) |
                            static_cast<std::uint64_t>(data); // hi=0 -> RUN_BUSY=0, status=0
                return rep;
            }

            const auto it = state_.msrs.find(std::make_pair(req.cpu, reg));
            if (it != state_.msrs.end()) {
                rep.value = it->second;
            } else {
                const auto it0 = state_.msrs.find(std::make_pair(0u, reg));
                rep.value = (it0 != state_.msrs.end()) ? it0->second : 0u;
            }
            return rep;
        }

        if (req.space == Space::Memory) {
            if (req.write) {
                ++state_.memWriteCount;
                state_.memWrites.push_back(MemWriteRecord{req.address, req.width, req.value});
                if (req.address == state_.mchbarBase + 0x5da4ULL) {
                    // BIOS mailbox write immediately clears bit 31 busy
                    state_.mem[req.address] = req.value & ~UINT64_C(0x80000000);
                } else {
                    state_.mem[req.address] = req.value;
                }
                return rep;
            }
            ++state_.memReadCount;
            const auto it = state_.mem.find(req.address);
            rep.value = (it != state_.mem.end()) ? it->second : 0u;
            return rep;
        }

        if (req.space == Space::Pci) {
            const std::uint32_t key =
                ((req.bus & 0xffu) << 24) | ((req.device & 0x1fu) << 19) |
                ((req.function & 0x7u) << 16) | static_cast<std::uint32_t>(req.address & 0xfffu);
            if (req.write) {
                ++state_.pciWriteCount;
                state_.pci[key] = static_cast<std::uint32_t>(req.value);
                return rep;
            }
            ++state_.pciReadCount;
            if (req.bus == 0u && req.device == 0u && req.function == 0u) {
                if (req.address == 0x00u) {
                    rep.value = state_.pci0000VidDid;
                    return rep;
                }
                if (req.address == 0x48u) {
                    rep.value = static_cast<std::uint32_t>((state_.mchbarBase & 0xffffffffULL) | 1u);
                    return rep;
                }
                if (req.address == 0x4cu) {
                    rep.value = static_cast<std::uint32_t>((state_.mchbarBase >> 32) & 0xffffffffULL);
                    return rep;
                }
            }
            if (req.bus == 0u && req.device == 4u && req.function == 0u && req.address == 0x00u) {
                ++state_.pci0400ReadCount;
                rep.value = state_.pci0400VidDid;
                return rep;
            }
            const auto it = state_.pci.find(key);
            rep.value = (it != state_.pci.end()) ? it->second : 0u;
            return rep;
        }

        if (req.space == Space::Io || req.space == Space::Ec) {
            ++state_.ioEcOpCount;
            if (state_.simulateEcSmbus && req.space == Space::Io) {
                const std::uint16_t port = static_cast<std::uint16_t>(req.address);
                if (!req.write) {
                    if (port == 0x66u) {
                        // IBF=0 (bit 1 clear); OBF=1 (bit 0 set) when read data ready
                        rep.value = state_.ecDataReady ? 0x01u : 0x00u;
                        return rep;
                    }
                    if (port == 0x62u) {
                        rep.value = state_.ecReadVal;
                        state_.ecDataReady = false;
                        return rep;
                    }
                } else {
                    const std::uint8_t val = static_cast<std::uint8_t>(req.value & 0xffu);
                    if (port == 0x66u) {
                        state_.ecPendingCmd = val;
                        state_.ecHaveAddr = false;
                        state_.ecDataReady = false;
                        return rep;
                    }
                    if (port == 0x62u) {
                        if (!state_.ecHaveAddr) {
                            state_.ecPendingAddr = val;
                            state_.ecHaveAddr = true;
                            if (state_.ecPendingCmd == 0x80u) {
                                const auto it = state_.ecRam.find(std::make_pair(state_.ecCurrentBank, val));
                                state_.ecReadVal = (it != state_.ecRam.end()) ? it->second : 0u;
                                state_.ecDataReady = true;
                                state_.ecHaveAddr = false;
                            }
                            return rep;
                        }
                        if (state_.ecPendingCmd == 0x81u) {
                            if (state_.ecPendingAddr == 0xffu) {
                                state_.ecCurrentBank = val;
                            } else {
                                state_.ecRam[std::make_pair(state_.ecCurrentBank, state_.ecPendingAddr)] = val;
                                if (state_.ecCurrentBank == 0u && state_.ecPendingAddr == 0x00u) {
                                    const std::uint8_t mbAddr = state_.ecRam[std::make_pair(std::uint8_t(0u), std::uint8_t(0x02u))];
                                    const std::uint8_t mbReg = state_.ecRam[std::make_pair(std::uint8_t(0u), std::uint8_t(0x03u))];
                                    if (mbAddr == 0xc4u && (val == 0x06u || val == 0x08u || val == 0x0au || val == 0x30u)) {
                                        ++state_.ec0xc4WriteCount;
                                    }
                                    if (mbAddr == 0xc4u && state_.ecSmbus0xc4BusError) {
                                        // Leave bit 7 clear -> mailbox timeout -> BusError
                                        state_.ecRam[std::make_pair(std::uint8_t(0u), std::uint8_t(0x01u))] = 0x00u;
                                    } else if (mbAddr == 0xc4u) {
                                        state_.ecRam[std::make_pair(std::uint8_t(0u), std::uint8_t(0x01u))] = state_.ecSmbus0xc4Status;
                                        state_.ecRam[std::make_pair(std::uint8_t(0u), std::uint8_t(0x04u))] = 0x00u;
                                        state_.ecRam[std::make_pair(std::uint8_t(0u), std::uint8_t(0x05u))] = 0x14u;
                                    } else {
                                        state_.ecRam[std::make_pair(std::uint8_t(0u), std::uint8_t(0x01u))] = 0x80u;
                                        if (mbAddr == 0xd2u && val == 0x31u) {
                                            // Clockgen 100 MHz divider byte 0 = 100
                                            state_.ecRam[std::make_pair(std::uint8_t(0u), std::uint8_t(0x04u))] = 100u;
                                            for (std::uint8_t k = 1u; k < 8u; ++k) {
                                                state_.ecRam[std::make_pair(std::uint8_t(0u), static_cast<std::uint8_t>(0x04u + k))] = 0u;
                                            }
                                        } else if (mbAddr == 0x22u && val == 0x07u) {
                                            state_.ecRam[std::make_pair(std::uint8_t(0u), std::uint8_t(0x04u))] =
                                                (mbReg == 0x01u) ? 0x0au : 0x00u;
                                        } else {
                                            state_.ecRam[std::make_pair(std::uint8_t(0u), std::uint8_t(0x04u))] = 0x01u;
                                            state_.ecRam[std::make_pair(std::uint8_t(0u), std::uint8_t(0x05u))] = 0x00u;
                                            state_.ecRam[std::make_pair(std::uint8_t(0u), std::uint8_t(0x06u))] = 0x10u;
                                            state_.ecRam[std::make_pair(std::uint8_t(0u), std::uint8_t(0x07u))] = 0x20u;
                                        }
                                    }
                                }
                            }
                            state_.ecHaveAddr = false;
                            return rep;
                        }
                    }
                }
            }
            rep.value = 0u;
            return rep;
        }

        rep.error = -ENOTSUP;
        return rep;
    }

    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t subleaf) override {
        CpuIdReply r;
        r.error = 0;
        const auto extIt = state_.cpuidExtra.find(std::make_pair(leaf, subleaf));
        if (extIt != state_.cpuidExtra.end()) {
            for (int i = 0; i < 4; ++i) r.words[i] = extIt->second[static_cast<std::size_t>(i)];
            return r;
        }
        if (leaf == 0u) {
            r.words[0] = state_.cpuidMaxLeaf;
            std::uint32_t v[3] = {0u, 0u, 0u};
            const std::size_t n = state_.cpuidVendor.size() < 12u ? state_.cpuidVendor.size() : 12u;
            std::memcpy(v, state_.cpuidVendor.data(), n);
            r.words[1] = v[0];
            r.words[3] = v[1];
            r.words[2] = v[2];
            return r;
        }
        if (leaf == 1u && state_.cpuidLeaf1Eax != 0u) {
            r.words[0] = state_.cpuidLeaf1Eax;
            return r;
        }
        if (leaf == 0x80000000u) {
            r.words[0] = 0x80000004u;
            return r;
        }
        if (leaf >= 0x80000002u && leaf <= 0x80000004u) {
            char buf[48];
            std::memset(buf, 0, sizeof(buf));
            const std::size_t n = state_.cpuidBrand.size() < 47u ? state_.cpuidBrand.size() : 47u;
            std::memcpy(buf, state_.cpuidBrand.data(), n);
            const std::size_t off = static_cast<std::size_t>(leaf - 0x80000002u) * 16u;
            std::memcpy(r.words, buf + off, 16u);
            return r;
        }
        return r;
    }

    Backend backend(Space) const override {
        return Backend::Module;
    }

private:
    MockState &state_;
};

BackendFactory makeFactory(MockState &state) {
    return [&state]() -> std::unique_ptr<HardwareBackend> {
        ++state.factoryCalls;
        return std::unique_ptr<HardwareBackend>(new MockHardwareBackend(state));
    };
}

std::string runCmd(MockState &state, const std::vector<std::string> &args, int expectedCode) {
    std::ostringstream out;
    const int code = runR9D07Command(args, out, makeFactory(state));
    if (code != expectedCode) {
        std::cerr << "Command failed: expected=" << expectedCode << " actual=" << code
                  << "\nOutput: " << out.str() << std::endl;
    }
    TEST_CHECK(code == expectedCode);
    return out.str();
}

void testCatalogAndDispatch() {
    TEST_CHECK(isR9D07Command("r9-intel-ctl"));
    TEST_CHECK(!isR9D07Command("r9-amd-oc"));
    TEST_CHECK(!isR9D07Command(""));

    const char *help = r9D07HelpAppendix();
    TEST_CHECK(help != nullptr);
    const std::string helpStr(help);
    TEST_CHECK(helpStr.find("r9-intel-ctl") != std::string::npos);

    const R9ParityEntry *entry = findR9ParityByCliCommand("r9-intel-ctl");
    TEST_CHECK(entry != nullptr);
    TEST_CHECK(entry->domain == "D07");
    TEST_CHECK(entry->cliSubcommands.size() == 13u);
    for (std::size_t i = 0; i < entry->cliSubcommands.size(); ++i) {
        TEST_CHECK(helpStr.find(entry->cliSubcommands[i]) != std::string::npos);
    }

    MockState st;
    (void)runCmd(st, {}, 2);
    (void)runCmd(st, {"r9-unknown"}, 2);
    (void)runCmd(st, {"r9-intel-ctl"}, 2);
    const std::string badSub = runCmd(st, {"r9-intel-ctl", "no-such-sub"}, 2);
    TEST_CHECK(badSub.find("Unknown r9-intel-ctl subcommand") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 0u);
}

void testLaunchAudit() {
    MockState st;
    // Offline NVL unlocked
    std::string out = runCmd(st, {"r9-intel-ctl", "launch-audit", "--is-nvl", "--json"}, 0);
    TEST_CHECK(out.find("\"target_class\":\"intel_ctl6\"") != std::string::npos);
    TEST_CHECK(out.find("\"restricted_read_only\":false") != std::string::npos);
    TEST_CHECK(out.find("\"hardware_accessed\":false") != std::string::npos);

    // Offline NVL locked
    out = runCmd(st, {"r9-intel-ctl", "launch-audit", "--is-nvl", "--nvl-oc-lock"}, 0);
    TEST_CHECK(out.find("\"target_class\":\"intel_ctl6\"") != std::string::npos);
    TEST_CHECK(out.find("\"restricted_read_only\":true") != std::string::npos);
    TEST_CHECK(out.find("OC Lock!") != std::string::npos);

    // Offline GNR-SP / ARL / HEDT / ADL / AMD
    out = runCmd(st, {"r9-intel-ctl", "launch-audit", "--is-gnr-sp"}, 0);
    TEST_CHECK(out.find("\"target_class\":\"intel_ctl5\"") != std::string::npos);
    out = runCmd(st, {"r9-intel-ctl", "launch-audit", "--is-arl"}, 0);
    TEST_CHECK(out.find("\"target_class\":\"intel_ctl3\"") != std::string::npos);
    out = runCmd(st, {"r9-intel-ctl", "launch-audit", "--hedt-id", "1"}, 0);
    TEST_CHECK(out.find("\"target_class\":\"intel_ctl2\"") != std::string::npos);
    out = runCmd(st, {"r9-intel-ctl", "launch-audit", "--is-adl"}, 0);
    TEST_CHECK(out.find("\"target_class\":\"intel_ctl\"") != std::string::npos);
    out = runCmd(st, {"r9-intel-ctl", "launch-audit", "--is-amd"}, 0);
    TEST_CHECK(out.find("\"launched\":false") != std::string::npos);
    TEST_CHECK(out.find("Not Supported!") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 0u);

    // Live PCI probe detecting GNR-SP R8 (0x8086:0x09a0)
    st.pci0000VidDid = 0x09a08086u;
    out = runCmd(st, {"r9-intel-ctl", "launch-audit", "--live"}, 0);
    TEST_CHECK(out.find("\"hardware_accessed\":true") != std::string::npos);
    TEST_CHECK(out.find("\"gnr_sp_r8\":true") != std::string::npos);
    TEST_CHECK(out.find("\"pci_461d_found\":true") != std::string::npos);
    TEST_CHECK(out.find("\"target_class\":\"intel_ctl5\"") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 1u);

    // Offline --capture JSON decode (r8-platform-detect)
    const std::string capPath = joinTempPath("r9_d07_launch_capture.json");
    writeTextFile(capPath,
                  "{\"schema\":1,\"board\":\"global\",\"action\":\"r8-platform-detect\","
                  "\"pci_vendor\":32902,\"inputs\":{"
                  "\"host_bridge_vendor\":32902,\"host_bridge_device\":2464,"
                  "\"pci_devices\":[]}}");
    out = runCmd(st, {"r9-intel-ctl", "launch-audit", "--capture", capPath}, 0);
    TEST_CHECK(out.find("\"offline\":true") != std::string::npos);
    TEST_CHECK(out.find("\"gnr_sp_r8\"") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 1u); // untouched
    std::remove(capPath.c_str());
}

void testNvlStatus() {
    MockState st;
    // Live with --init-probe
    std::string out = runCmd(st, {"r9-intel-ctl", "nvl-status", "--init-probe", "--cpu", "0"}, 0);
    TEST_CHECK(out.find("\"hardware_accessed\":true") != std::string::npos);
    TEST_CHECK(out.find("\"pci_461d_found\":true") != std::string::npos);
    TEST_CHECK(out.find("\"ipu_ratio\":24") != std::string::npos);
    TEST_CHECK(out.find("\"sav_vid_mv\":1100") != std::string::npos);
    TEST_CHECK(out.find("\"bandgap_bypass\":1") != std::string::npos);
    TEST_CHECK(out.find("\"memss_qclk_ratio\":36") != std::string::npos);
    TEST_CHECK(out.find("\"geardown\":1") != std::string::npos);
    TEST_CHECK(out.find("\"dll_bw\":5") != std::string::npos);
    TEST_CHECK(out.find("\"dll_cb1\":2") != std::string::npos);
    TEST_CHECK(out.find("\"dll_cb2\":3") != std::string::npos);
    TEST_CHECK(out.find("\"core_pll_vid_mv\":1200") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 1u);

    // Offline Q13 LVR target (valid idx=1 and OOB idx=4)
    out = runCmd(st, {"r9-intel-ctl", "nvl-status", "--lvr-only", "--lvr-raw", "512", "--lvr-idx", "1"}, 0);
    TEST_CHECK(out.find("\"hardware_accessed\":false") != std::string::npos);
    TEST_CHECK(out.find("\"lvr_target_mv\":1000") != std::string::npos);
    out = runCmd(st, {"r9-intel-ctl", "nvl-status", "--lvr-only", "--lvr-raw", "512",
                      "--lvr-idx", "4", "--mode", "replay"}, 3);
    TEST_CHECK(out.find("\"q13_oob_witnessed\":true") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 1u);
}

void testGnrVidTable() {
    MockState st;
    // Offline custom table
    std::string out = runCmd(st, {"r9-intel-ctl", "gnr-vidtable",
                                  "--core-vids", "1100,1150",
                                  "--core-ratios", "56,55",
                                  "--ring-vids", "920",
                                  "--ring-ratios", "42",
                                  "--favored", "0"}, 0);
    TEST_CHECK(out.find("\"hardware_accessed\":false") != std::string::npos);
    TEST_CHECK(out.find("\"*Core0\"") != std::string::npos);
    TEST_CHECK(out.find("\"Core1\"") != std::string::npos);
    TEST_CHECK(out.find("\"Ring0\"") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 0u);

    // Mismatched lengths rejected before hardware
    (void)runCmd(st, {"r9-intel-ctl", "gnr-vidtable", "--core-vids", "1100", "--core-ratios", "56,55"}, 2);
    TEST_CHECK(st.factoryCalls == 0u);

    // Live NVL fused ratio + MSR 0x196 VID
    out = runCmd(st, {"r9-intel-ctl", "gnr-vidtable", "--live", "--is-nvl", "--cores", "2"}, 0);
    TEST_CHECK(out.find("\"hardware_accessed\":true") != std::string::npos);
    TEST_CHECK(out.find("\"core_count\":2") != std::string::npos);
    TEST_CHECK(out.find("\"ratio\":55") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 1u);
}

void testApplyVoltageAndGate() {
    MockState st;
    // Gate check: missing --apply MUST reject without opening hardware!
    std::string out = runCmd(st, {"r9-intel-ctl", "apply-voltage", "--domain", "0", "--mv", "1250"}, 2);
    TEST_CHECK(out.find("--apply") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 0u);
    TEST_CHECK(st.ocmbWrites.empty());

    // Live ctl6 manual voltage (domain 0 = P-cores only; domain 1 = E-cores only; offset = 0x80000033)
    out = runCmd(st, {"r9-intel-ctl", "apply-voltage", "--family", "ctl6",
                      "--domain", "0", "--vmode", "manual", "--mv", "1250", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 1u);
    bool sawVoltageSet = false;
    bool sawECoreSetOnPMode = false;
    for (std::size_t i = 0; i < st.ocmbWrites.size(); ++i) {
        if (st.ocmbWrites[i].cmdEdx == 0x80000011u) sawVoltageSet = true;
        if (st.ocmbWrites[i].cmdEdx == (0x80000011u | (4u << 13))) sawECoreSetOnPMode = true;
    }
    TEST_CHECK(sawVoltageSet && !sawECoreSetOnPMode);

    // Live ctl6 E-core offset (Delta-46 #42: domain 1 targets E-cores 4..7 via 0x80000033, skips P-cores 0..3)
    st.ocmbWrites.clear();
    out = runCmd(st, {"r9-intel-ctl", "apply-voltage", "--family", "ctl6",
                      "--domain", "1", "--vmode", "offset", "--mv", "-25", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    unsigned eCoreOffsetWrites = 0u;
    bool sawPCoreOffsetOnEMode = false;
    for (std::size_t i = 0; i < st.ocmbWrites.size(); ++i) {
        if ((st.ocmbWrites[i].cmdEdx & 0xffu) == 0x33u) {
            const std::uint32_t phys = (st.ocmbWrites[i].cmdEdx >> 13) & 0x1fffu;
            if (phys >= 4u) ++eCoreOffsetWrites;
            else sawPCoreOffsetOnEMode = true;
        }
    }
    TEST_CHECK(eCoreOffsetWrites == 4u && !sawPCoreOffsetOnEMode);

    // Live ctl2 offset voltage
    st.ocmbWrites.clear();
    out = runCmd(st, {"r9-intel-ctl", "apply-voltage", "--family", "ctl2",
                      "--domain", "2", "--vmode", "offset", "--mv", "-25", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    bool sawRingSet = false;
    for (std::size_t i = 0; i < st.ocmbWrites.size(); ++i) {
        if (st.ocmbWrites[i].cmdEdx == 0x80000211u) sawRingSet = true;
    }
    TEST_CHECK(sawRingSet);

    // Live ctl3 ARL VLimits (R10-D0708-05: exact hardware domains {0 per-core, 1, 2, 4, 6, 7}, NEVER 3 or 5!)
    st.ocmbWrites.clear();
    out = runCmd(st, {"r9-intel-ctl", "apply-voltage", "--family", "ctl3", "--cores", "4",
                      "--vlimits", "1620,1200,1250,1150,1100,1100,1300", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    // 4 cores (domain 0) + 5 global {1, 2, 4, 6, 7} = 9 GET+SET pairs = 18 writes
    TEST_CHECK(st.ocmbWrites.size() == 18u);
    TEST_CHECK(st.ocmbWrites[0].cmdEdx == 0x80000028u);
    TEST_CHECK(st.ocmbWrites[1].cmdEdx == 0x80000029u);
    TEST_CHECK(st.ocmbWrites[1].dataEax == 0xaa00067au); // upper byte 0xaa preserved + 1620mV -> 0x67a
    bool sawDom4 = false, sawDom6 = false, sawDom7 = false, sawBadDom3Or5 = false;
    for (std::size_t i = 0; i < st.ocmbWrites.size(); ++i) {
        if (st.ocmbWrites[i].cmdEdx == 0x80000429u) sawDom4 = true;
        if (st.ocmbWrites[i].cmdEdx == 0x80000629u) sawDom6 = true;
        if (st.ocmbWrites[i].cmdEdx == 0x80000729u) sawDom7 = true;
        if (st.ocmbWrites[i].cmdEdx == 0x80000329u || st.ocmbWrites[i].cmdEdx == 0x80000529u) sawBadDom3Or5 = true;
    }
    TEST_CHECK(sawDom4 && sawDom6 && sawDom7 && !sawBadDom3Or5);

    // Live ctl3 dedicated per-core voltage (R10-D0708-10: no NVL 0x80000033 offset!)
    st.ocmbWrites.clear();
    out = runCmd(st, {"r9-intel-ctl", "apply-voltage", "--family", "ctl3", "--cores", "4",
                      "--domain", "0", "--vmode", "offset", "--mv", "-20", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    for (std::size_t i = 0; i < st.ocmbWrites.size(); ++i) {
        TEST_CHECK((st.ocmbWrites[i].cmdEdx & 0xffu) != 0x33u);
    }

    // Live ctl5 GNR-SP voltage routing
    st.ocmbWrites.clear();
    out = runCmd(st, {"r9-intel-ctl", "apply-voltage", "--family", "ctl5",
                      "--domain", "1", "--vmode", "manual", "--mv", "1150", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(st.ocmbWrites.back().cmdEdx == 0x80000111u);
}

void testApplyRatiosAndGate() {
    MockState st;
    // Gate check
    (void)runCmd(st, {"r9-intel-ctl", "apply-ratios", "--p-ratios", "56,55", "--e-ratios", "44,43"}, 2);
    TEST_CHECK(st.factoryCalls == 0u);

    // TRL write
    std::string out = runCmd(st, {"r9-intel-ctl", "apply-ratios",
                                  "--p-ratios", "56,55,54", "--e-ratios", "44,43",
                                  "--ccds", "2", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(out.find("\"action\":\"trl\"") != std::string::npos);
    TEST_CHECK((st.msrs[std::make_pair(0u, 0x1adu)] & 0xffu) == 56u);
    TEST_CHECK((st.msrs[std::make_pair(0u, 0x650u)] & 0xffu) == 44u);

    // Synch-P fractional granular
    st.ocmbWrites.clear();
    out = runCmd(st, {"r9-intel-ctl", "apply-ratios", "--synch-p", "54.5", "--cores", "4", "--p-cores", "2", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    bool sawGranular = false;
    for (std::size_t i = 0; i < st.ocmbWrites.size(); ++i) {
        if ((st.ocmbWrites[i].cmdEdx & 0xffu) == 0x27u) sawGranular = true;
    }
    TEST_CHECK(sawGranular);

    // Specific-core with Q17 secret "12345" suffix
    out = runCmd(st, {"r9-intel-ctl", "apply-ratios", "--core-ratios", "54.5123452,53",
                      "--cores", "2", "--p-cores", "2", "--voltage-rule", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(out.find("\"Q17\"") != std::string::npos);

    // Ring with Q07 single-CCD guard
    st.msrWriteLog.clear();
    out = runCmd(st, {"r9-intel-ctl", "apply-ratios", "--ring", "45", "--ccds", "1", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    unsigned msr620Writes = 0u;
    for (std::size_t i = 0; i < st.msrWriteLog.size(); ++i) {
        if (st.msrWriteLog[i].second == 0x620u) ++msr620Writes;
    }
    TEST_CHECK(msr620Writes == 1u); // CCD1 guarded!

    // Ring dual-CCD tile-routed 0x80000210/11 pairs (D07-BUG-5)
    st.ocmbWrites.clear();
    out = runCmd(st, {"r9-intel-ctl", "apply-ratios", "--ring", "45", "--cores", "8", "--ccds", "2", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(st.ocmbWrites.size() == 4u);
    TEST_CHECK(st.ocmbWrites[0].cmdEdx == 0x80000210u);
    TEST_CHECK(st.ocmbWrites[1].cmdEdx == 0x80000211u);
    TEST_CHECK(st.ocmbWrites[2].cmdEdx == (0x80000210u | (4u << 13)));
    TEST_CHECK(st.ocmbWrites[3].cmdEdx == (0x80000211u | (4u << 13)));

    // ARL MemSS Q05 RUN_BUSY bit 31 fix
    st.ocmbWrites.clear();
    out = runCmd(st, {"r9-intel-ctl", "apply-ratios", "--memss-ratio", "36", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(st.ocmbWrites.size() == 2u);
    TEST_CHECK(st.ocmbWrites[0].cmdEdx == 0x80000610u);
    TEST_CHECK(st.ocmbWrites[1].cmdEdx == 0x80000611u);

    // GNR-SP ctl5 TPMI 64-bit MMIO setting write (R10-D0708-02: index 124 = UFS_THROTTLE_MODE at real +0x08 offset)
    st.memWrites.clear();
    out = runCmd(st, {"r9-intel-ctl", "apply-ratios", "--family", "ctl5",
                      "--setting-index", "124", "--setting-value", "2", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(st.memWrites.size() == 5u); // 3 compute dies + 2 IO dies
    TEST_CHECK(st.memWrites.front().address == 0xfed10008ULL);
    TEST_CHECK(st.memWrites.back().address == 0xfed14008ULL);
}

void testApplyFabric() {
    MockState st;
    // Missing --apply
    (void)runCmd(st, {"r9-intel-ctl", "apply-fabric",
                      "--ccd0-min", "24", "--ccd0-max", "42", "--freq-mhz", "2400"}, 2);
    TEST_CHECK(st.factoryCalls == 0u);

    // Invalid min > max
    (void)runCmd(st, {"r9-intel-ctl", "apply-fabric",
                      "--ccd0-min", "45", "--ccd0-max", "40", "--freq-mhz", "2400", "--apply"}, 2);
    TEST_CHECK(st.factoryCalls == 0u);

    // Live apply
    std::string out = runCmd(st, {"r9-intel-ctl", "apply-fabric",
                                  "--ccd0-min", "24", "--ccd0-max", "42",
                                  "--ccd1-min", "24", "--ccd1-max", "40",
                                  "--freq-mhz", "2400", "--ccds", "2", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 1u);
    bool sawFabricOcmb = false;
    for (std::size_t i = 0; i < st.ocmbWrites.size(); ++i) {
        if (st.ocmbWrites[i].cmdEdx == 0x80000211u) sawFabricOcmb = true;
    }
    TEST_CHECK(sawFabricOcmb);
}

void testApplyNpu() {
    MockState st;
    // Gate check
    (void)runCmd(st, {"r9-intel-ctl", "apply-npu", "--ratio", "28"}, 2);
    TEST_CHECK(st.factoryCalls == 0u);

    // Live OCMB Domain 8 NPU (0x80000810 GET -> 0x80000811 SET + R10-D0708-09 0x26600 zero-VID floor)
    std::string out = runCmd(st, {"r9-intel-ctl", "apply-npu", "--ratio", "28",
                                  "--pci-toggle", "skip", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(out.find("\"set_mailbox_cmd_high\":\"0x80000811\"") != std::string::npos);
    TEST_CHECK(st.ocmbWrites.size() == 2u);
    TEST_CHECK(st.ocmbWrites[0].cmdEdx == 0x80000810u);
    TEST_CHECK(st.ocmbWrites[1].cmdEdx == 0x80000811u);
    TEST_CHECK(st.ocmbWrites[1].dataEax == (0x00026600u | 28u));

    // Offline r8-npu-apply capture exercising full PCI 0x8086:0xd71d unbind/MSR/rebind
    const std::string capPath = joinTempPath("r9_d07_npu_capture.json");
    writeTextFile(capPath,
                  "{\"schema\":1,\"board\":\"global\",\"action\":\"r8-npu-apply\","
                  "\"pci_vendor\":32902,\"inputs\":{"
                  "\"npu_ratio\":\"28\",\"apply_confirmed\":true,"
                  "\"pci_devices\":[{\"bdf\":\"0000:00:0b.0\",\"vendor\":\"0x8086\","
                  "\"device\":\"0xd71d\",\"bound\":true,\"has_enable\":true,\"readable\":true}],"
                  "\"msr_get_replies\":[{\"hi\":\"0x00000000\",\"lo\":\"0x00000010\"}],"
                  "\"msr_set_replies\":[{\"hi\":\"0x00000000\",\"lo\":\"0x0002661c\"}]}}");
    const unsigned prevCalls = st.factoryCalls;
    out = runCmd(st, {"r9-intel-ctl", "apply-npu", "--capture", capPath}, 0);
    TEST_CHECK(out.find("\"offline\":true") != std::string::npos);
    TEST_CHECK(out.find("\"0x0002661c\"") != std::string::npos);
    TEST_CHECK(out.find("\"0x80000811\"") != std::string::npos);
    TEST_CHECK(st.factoryCalls == prevCalls);
    std::remove(capPath.c_str());
}

void testApplyNguAndGt() {
    MockState st;
    // NGU gate check
    (void)runCmd(st, {"r9-intel-ctl", "apply-ngu", "--ratio", "26"}, 2);
    TEST_CHECK(st.factoryCalls == 0u);

    // NGU Q10 safe clamp on negative ratio + safe MCHBAR+0x5da0/0x5da4 MMIO
    std::string out = runCmd(st, {"r9-intel-ctl", "apply-ngu", "--ratio", "-5", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(out.find("\"clamped_low\":true") != std::string::npos);
    TEST_CHECK(out.find("\"effective_ratio\":0") != std::string::npos);
    TEST_CHECK(out.find("\"0x00000000fed15da0\"") != std::string::npos);
    TEST_CHECK(out.find("\"0x00000000fed15da4\"") != std::string::npos);

    // NGU ARL path (D07-BUG-4: PCode READ 0x80000022 on MSR 0x607, NOT WRITE 0x80000122!)
    st.memWrites.clear();
    st.msr607Writes.clear();
    out = runCmd(st, {"r9-intel-ctl", "apply-ngu", "--family", "arl", "--ratio", "26", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(out.find("\"effective_ratio\":26") != std::string::npos);
    TEST_CHECK(st.memWrites.size() == 4u); // double MMIO write pair
    TEST_CHECK(st.msr607Writes.size() == 1u);
    TEST_CHECK(st.msr607Writes[0].second == 0x80000022ULL);

    // GT gate check + live apply
    const unsigned beforeGt = st.factoryCalls;
    (void)runCmd(st, {"r9-intel-ctl", "apply-gt", "--ratio", "42"}, 2);
    TEST_CHECK(st.factoryCalls == beforeGt);

    st.ocmbWrites.clear();
    out = runCmd(st, {"r9-intel-ctl", "apply-gt", "--ratio", "42", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(st.ocmbWrites.size() == 2u);
    TEST_CHECK(st.ocmbWrites[0].cmdEdx == 0x80000110u);
    TEST_CHECK(st.ocmbWrites[1].cmdEdx == 0x80000111u);
    TEST_CHECK((st.ocmbWrites[1].dataEax & 0xffu) == 42u);
}

void testWaterPreset() {
    MockState st;
    // Gate check
    (void)runCmd(st, {"r9-intel-ctl", "water-preset", "--sp", "130"}, 2);
    TEST_CHECK(st.factoryCalls == 0u);

    // Live ctl6 auto-probing CPUID brand "Intel(R) Xeon(R) 6980P" -> base_sp=128, pl1_pl2=600W
    std::string out = runCmd(st, {"r9-intel-ctl", "water-preset", "--cores", "8", "--sp", "130", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(out.find("\"base_sp\":128") != std::string::npos);
    TEST_CHECK(out.find("\"pl1_pl2_watts\":600") != std::string::npos);
    TEST_CHECK((st.msrs[std::make_pair(0u, 0x610u)] & 0x7fffu) == 0x258u);

    // Live ctl6 supports 674 -> base_sp=116
    out = runCmd(st, {"r9-intel-ctl", "water-preset", "--family", "ctl6",
                      "--cpu-brand", "Xeon 674", "--cores", "8", "--sp", "120", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(out.find("\"base_sp\":116") != std::string::npos);

    // Live ctl5 rejects 674 (only supports 698/696)
    out = runCmd(st, {"r9-intel-ctl", "water-preset", "--family", "ctl5",
                      "--cpu-brand", "Xeon 674", "--cores", "8", "--sp", "120", "--apply"}, 3);
    TEST_CHECK(out.find("\"applied\":false") != std::string::npos);
}

void testProfileSaveAndLoad() {
    MockState st;
    const std::string pro6 = joinTempPath("r9_d07_test_ctl6.pro");
    const std::string pro5 = joinTempPath("r9_d07_test_ctl5.pro");
    const std::string pro3 = joinTempPath("r9_d07_test_ctl3.pro");
    const std::string pro2 = joinTempPath("r9_d07_test_ctl2.pro");
    const std::string proOversized = joinTempPath("r9_d07_test_oversized.pro");

    // 1. Offline save ctl6 (exact 6386B = 0x18f2)
    std::string out = runCmd(st, {"r9-intel-ctl", "profile-save", "--file", pro6, "--format", "ctl6",
                                  "--cpu-bclk", "102.5", "--ngu-ratio", "28", "--gt-ratio", "40",
                                  "--npu-ratio", "24", "--p-ratios", "55,54", "--per-core-ratios", "55,55,54,54"}, 0);
    TEST_CHECK(out.find("\"bytes_written\":6386") != std::string::npos);
    TEST_CHECK(out.find("\"hardware_accessed\":false") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 0u);

    // 2. Offline decode/validate ctl6 (zero hardware access)
    out = runCmd(st, {"r9-intel-ctl", "profile-load", "--file", pro6, "--format", "ctl6"}, 0);
    TEST_CHECK(out.find("\"valid\":true") != std::string::npos);
    TEST_CHECK(out.find("\"hardware_accessed\":false") != std::string::npos);
    TEST_CHECK(out.find("\"cpu_bclk_mhz\":102.5") != std::string::npos);
    TEST_CHECK(out.find("\"ngu_ratio\":28") != std::string::npos);
    TEST_CHECK(out.find("\"gt_ratio\":40") != std::string::npos);
    TEST_CHECK(out.find("\"npu_ratio\":24") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 0u);

    // 3. --live without --apply rejected by gate
    out = runCmd(st, {"r9-intel-ctl", "profile-load", "--file", pro6, "--format", "ctl6", "--live"}, 2);
    TEST_CHECK(out.find("--apply") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 0u);

    // 4. Q18 oversized file (6387B) MUST fail BEFORE touching hardware even with --apply!
    {
        std::vector<std::uint8_t> bad(kIntelCtl6ProfileBytes + 1u, 0u);
        std::ofstream os(proOversized.c_str(), std::ios::binary | std::ios::trunc);
        TEST_CHECK(static_cast<bool>(os));
        os.write(reinterpret_cast<const char *>(bad.data()), static_cast<std::streamsize>(bad.size()));
    }
    out = runCmd(st, {"r9-intel-ctl", "profile-load", "--file", proOversized, "--format", "ctl6", "--apply"}, 3);
    TEST_CHECK(out.find("\"oversized_rejected\":true") != std::string::npos);
    TEST_CHECK(out.find("\"Q18\"") != std::string::npos);
    TEST_CHECK(out.find("\"hardware_accessed\":false") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 0u);

    // 5. Live apply valid ctl6 profile with --apply
    out = runCmd(st, {"r9-intel-ctl", "profile-load", "--file", pro6, "--format", "ctl6",
                      "--cores", "4", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(out.find("\"hardware_accessed\":true") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 1u);

    // 6. Round-trip ctl5 (exact 1962B = 0x7aa), ctl3 (ARL CSV), and ctl2 (HEDT CSV)
    out = runCmd(st, {"r9-intel-ctl", "profile-save", "--file", pro5, "--format", "ctl5",
                      "--cpu-bclk", "101.0", "--p-ratios", "50,49"}, 0);
    TEST_CHECK(out.find("\"bytes_written\":1962") != std::string::npos);
    out = runCmd(st, {"r9-intel-ctl", "profile-load", "--file", pro5, "--format", "ctl5",
                      "--cores", "4", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);

    out = runCmd(st, {"r9-intel-ctl", "profile-save", "--file", pro3, "--format", "ctl3",
                      "--cpu-bclk", "100.5", "--memss-ratio", "34", "--ngu-ratio", "26"}, 0);
    TEST_CHECK(out.find("\"format\":\"ctl3\"") != std::string::npos);
    out = runCmd(st, {"r9-intel-ctl", "profile-load", "--file", pro3, "--format", "ctl3",
                      "--cores", "4", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);

    out = runCmd(st, {"r9-intel-ctl", "profile-save", "--file", pro2, "--format", "ctl2",
                      "--cpu-bclk", "100.0"}, 0);
    TEST_CHECK(out.find("\"format\":\"ctl2\"") != std::string::npos);
    out = runCmd(st, {"r9-intel-ctl", "profile-load", "--file", pro2, "--format", "ctl2",
                      "--cores", "4", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);

    std::remove(pro6.c_str());
    std::remove(pro5.c_str());
    std::remove(pro3.c_str());
    std::remove(pro2.c_str());
    std::remove(proOversized.c_str());
}

void testW790W890Z790() {
    MockState st;
    // 1. Offline catalog
    std::string out = runCmd(st, {"r9-intel-ctl", "w790-w890-z790", "--op", "catalog"}, 0);
    TEST_CHECK(out.find("\"total_partials\":117") != std::string::npos);
    TEST_CHECK(out.find("\"w790_partials\":1") != std::string::npos);
    TEST_CHECK(out.find("\"w890_partials\":11") != std::string::npos);
    TEST_CHECK(out.find("\"z790_partials\":105") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 0u);

    // 2. Offline W790 EC encode polarity-flip guard
    out = runCmd(st, {"r9-intel-ctl", "w790-w890-z790", "--op", "w790-ec-encode",
                      "--rail", "0", "--mv", "2100", "--mode", "safe"}, 3);
    TEST_CHECK(out.find("\"polarity_flip_hazard\":true") != std::string::npos);
    out = runCmd(st, {"r9-intel-ctl", "w790-w890-z790", "--op", "w790-ec-encode",
                      "--rail", "0", "--mv", "900", "--mode", "safe"}, 0);
    TEST_CHECK(out.find("\"decoded_back_mv\":900") != std::string::npos);

    // 3. Offline W890 EC encode upper clamp
    out = runCmd(st, {"r9-intel-ctl", "w790-w890-z790", "--op", "w890-ec-encode",
                      "--rail", "0", "--mv", "1950", "--mode", "safe"}, 0);
    TEST_CHECK(out.find("\"clamped_upper\":true") != std::string::npos);
    TEST_CHECK(out.find("\"clamped_mv\":1800") != std::string::npos);

    // 4. Offline W890 hidden clock (0 bus ops)
    out = runCmd(st, {"r9-intel-ctl", "w790-w890-z790", "--op", "w890-hidden-clock"}, 0);
    TEST_CHECK(out.find("\"bus_ops_issued\":0") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 0u);

    // 5. Write gate on z790-domain2 & z790-adl-edit
    (void)runCmd(st, {"r9-intel-ctl", "w790-w890-z790", "--op", "z790-domain2",
                      "--setting-index", "2", "--value", "42"}, 2);
    (void)runCmd(st, {"r9-intel-ctl", "w790-w890-z790", "--op", "z790-adl-edit",
                      "--ordinal", "4", "--value", "2"}, 2);
    TEST_CHECK(st.factoryCalls == 0u);

    // 6. Live read-only z790-timings-adl (109 rows)
    out = runCmd(st, {"r9-intel-ctl", "w790-w890-z790", "--op", "z790-timings-adl"}, 0);
    TEST_CHECK(out.find("\"row_count\":109") != std::string::npos);
    TEST_CHECK(out.find("\"trtp_legacy_bug_active\":false") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 1u);

    // 7. Live write z790-domain2 TAU (index 2 -> safe PL1 window fixed!)
    out = runCmd(st, {"r9-intel-ctl", "w790-w890-z790", "--op", "z790-domain2",
                      "--setting-index", "2", "--value", "42", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(out.find("\"tau_pl1_window_fixed\":true") != std::string::npos);

    // 8. Live write z790-adl-edit CMD Rate (ordinal 4, value 2 -> wire 1, bug fixed!)
    out = runCmd(st, {"r9-intel-ctl", "w790-w890-z790", "--op", "z790-adl-edit",
                      "--ordinal", "4", "--value", "2", "--apply"}, 0);
    TEST_CHECK(out.find("\"applied\":true") != std::string::npos);
    TEST_CHECK(out.find("\"cmd_rate_bug_fixed\":true") != std::string::npos);
    TEST_CHECK(out.find("\"written_field_value\":1") != std::string::npos);

    // 9. Offline capture JSON decode for Z790 domain2
    const std::string capPath = joinTempPath("r9_d07_z790_capture.json");
    writeTextFile(capPath,
                  "{\"schema\":1,\"board\":\"z790\",\"action\":\"r8-intel-ctl-domain2\","
                  "\"pci_vendor\":32902,\"inputs\":{"
                  "\"domain_2_index\":2,\"value\":\"42\"}}");
    const unsigned prevCalls = st.factoryCalls;
    out = runCmd(st, {"r9-intel-ctl", "w790-w890-z790", "--capture", capPath}, 0);
    TEST_CHECK(out.find("\"offline\":true") != std::string::npos);
    TEST_CHECK(out.find("\"board\":\"z790\"") != std::string::npos);
    TEST_CHECK(st.factoryCalls == prevCalls);
    std::remove(capPath.c_str());
}

void testAmdHostRefusalAndLaunchAuditExempt() {
    MockState st;
    st.cpuidVendor = "AuthenticAMD";
    st.cpuidBrand = "AMD Ryzen Threadripper PRO 9995WX";
    st.pci0000VidDid = 0x14d81022u; // AMD root complex

    // 1. Offline paths and missing --apply gates still work with 0 factoryCalls on AMD!
    std::string out = runCmd(st, {"r9-intel-ctl", "gnr-vidtable", "--core-vids", "1100,1150",
                                  "--core-ratios", "50,52"}, 0);
    TEST_CHECK(out.find("\"offline\":true") != std::string::npos);
    out = runCmd(st, {"r9-intel-ctl", "nvl-status", "--lvr-only", "--lvr-raw", "512", "--lvr-idx", "1"}, 0);
    TEST_CHECK(out.find("\"offline\":true") != std::string::npos);
    out = runCmd(st, {"r9-intel-ctl", "w790-w890-z790", "--op", "catalog"}, 0);
    TEST_CHECK(out.find("\"total_partials\":117") != std::string::npos);
    (void)runCmd(st, {"r9-intel-ctl", "apply-voltage", "--domain", "0", "--mv", "1200"}, 2);
    TEST_CHECK(st.factoryCalls == 0u);
    TEST_CHECK(st.totalNonCpuidOps() == 0u);

    // Prepare a valid ctl6 profile offline (must succeed on AMD with 0 HW ops)
    const std::string validPro = joinTempPath("r9_d07_amd_valid_ctl6.pro");
    out = runCmd(st, {"r9-intel-ctl", "profile-save", "--file", validPro, "--format", "ctl6",
                      "--cpu-bclk", "100.0"}, 0);
    TEST_CHECK(out.find("\"bytes_written\":6386") != std::string::npos);
    TEST_CHECK(st.factoryCalls == 0u);

    // 2. profile-save --live on AMD MUST refuse with -ENODEV and NOT write fake zeros to disk!
    const std::string refusedPro = joinTempPath("r9_d07_amd_refused_live.pro");
    std::remove(refusedPro.c_str());
    out = runCmd(st, {"r9-intel-ctl", "profile-save", "--file", refusedPro, "--format", "ctl6", "--live"}, 3);
    TEST_CHECK(out.find("\"ok\":false") != std::string::npos);
    TEST_CHECK(out.find("\"error\":-19") != std::string::npos);
    TEST_CHECK(out.find("Intel-only command refused on non-Intel host (AuthenticAMD)") != std::string::npos);
    TEST_CHECK(out.find("\"hardware_accessed\":false") != std::string::npos);
    TEST_CHECK(st.totalNonCpuidOps() == 0u);
    {
        std::ifstream chk(refusedPro.c_str(), std::ios::binary);
        TEST_CHECK(!chk.good()); // File MUST NOT be created!
    }

    // 3. ALL other Intel-only live subcommands (and all 9 live w790-w890-z790 ops) refuse with -ENODEV & 0 HW ops!
    const std::vector<std::vector<std::string>> liveCmds = {
        {"r9-intel-ctl", "nvl-status"},
        {"r9-intel-ctl", "nvl-status", "--init-probe"},
        {"r9-intel-ctl", "gnr-vidtable", "--live", "--cores", "4"},
        {"r9-intel-ctl", "apply-voltage", "--domain", "0", "--mv", "1200", "--apply"},
        {"r9-intel-ctl", "apply-ratios", "--p-ratios", "55,54", "--apply"},
        {"r9-intel-ctl", "apply-fabric", "--ccd0-min", "24", "--ccd0-max", "40", "--freq-mhz", "2400", "--apply"},
        {"r9-intel-ctl", "apply-npu", "--ratio", "28", "--pci-toggle", "skip", "--apply"},
        {"r9-intel-ctl", "apply-ngu", "--ratio", "26", "--apply"},
        {"r9-intel-ctl", "apply-gt", "--ratio", "40", "--apply"},
        {"r9-intel-ctl", "water-preset", "--cores", "8", "--sp", "130", "--apply"},
        {"r9-intel-ctl", "profile-load", "--file", validPro, "--format", "ctl6", "--cores", "4", "--apply"},
        {"r9-intel-ctl", "w790-w890-z790", "--op", "w790-refresh"},
        {"r9-intel-ctl", "w790-w890-z790", "--op", "w790-first-apply", "--pch-v082", "850", "--apply"},
        {"r9-intel-ctl", "w790-w890-z790", "--op", "w890-refresh"},
        {"r9-intel-ctl", "w790-w890-z790", "--op", "w890-primary-apply", "--pch-v082", "850", "--apply"},
        {"r9-intel-ctl", "w790-w890-z790", "--op", "w890-dis-ocp", "--apply"},
        {"r9-intel-ctl", "w790-w890-z790", "--op", "z790-timings-adl"},
        {"r9-intel-ctl", "w790-w890-z790", "--op", "z790-adl-report"},
        {"r9-intel-ctl", "w790-w890-z790", "--op", "z790-domain2", "--setting-index", "2", "--value", "42", "--apply"},
        {"r9-intel-ctl", "w790-w890-z790", "--op", "z790-adl-edit", "--ordinal", "4", "--value", "2", "--apply"}
    };
    for (std::size_t i = 0u; i < liveCmds.size(); ++i) {
        st.resetOpCounters();
        out = runCmd(st, liveCmds[i], 3);
        TEST_CHECK(out.find("\"ok\":false") != std::string::npos);
        TEST_CHECK(out.find("\"error\":-19") != std::string::npos);
        TEST_CHECK(out.find("Intel-only command refused on non-Intel host (AuthenticAMD)") != std::string::npos);
        TEST_CHECK(out.find("\"hardware_accessed\":false") != std::string::npos);
        TEST_CHECK(st.totalNonCpuidOps() == 0u);
    }

    // 4. EXEMPT: launch-audit --live on AMD reports ok:true, is_amd:true, launched:false, launch_error:-ENOTSUP,
    //    and skips the Intel-only PCI 0:4:0 DPTF probe!
    st.resetOpCounters();
    out = runCmd(st, {"r9-intel-ctl", "launch-audit", "--live"}, 0);
    TEST_CHECK(out.find("\"ok\":true") != std::string::npos);
    TEST_CHECK(out.find("\"is_amd\":true") != std::string::npos);
    TEST_CHECK(out.find("\"launched\":false") != std::string::npos);
    TEST_CHECK(out.find("\"launch_error\":" + std::to_string(-ENOTSUP)) != std::string::npos);
    TEST_CHECK(out.find("\"pci_461d_found\":false") != std::string::npos);
    TEST_CHECK(st.pci0400ReadCount == 0u);

    std::remove(validPro.c_str());
    std::remove(refusedPro.c_str());
}

void testR16SprWsRouteGuardsAndW790OptionalMcVccd() {
    // 1. launch-audit --live on SPR-WS (06_8F, 8086:09a2, 26C/26T via CPUID 0x1F) -> intel_ctl2, core_count=26, gnr_sp_r8=false
    {
        MockState st;
        st.pci0000VidDid = 0x09a28086u;
        st.cpuidMaxLeaf = 0x20u;
        st.cpuidLeaf1Eax = 0x000806F8u; // SPR-WS 06_8F
        st.cpuidExtra[std::make_pair(0x1Fu, 0u)] = {{0u, 1u, (1u << 8), 0u}};   // SMT width = 1
        st.cpuidExtra[std::make_pair(0x1Fu, 1u)] = {{0u, 26u, (2u << 8), 0u}};  // Core level = 26
        st.cpuidExtra[std::make_pair(0x1Fu, 2u)] = {{0u, 0u, 0u, 0u}};

        std::string out = runCmd(st, {"r9-intel-ctl", "launch-audit", "--live"}, 0);
        TEST_CHECK(out.find("\"gnr_sp_r8\":false") != std::string::npos);
        TEST_CHECK(out.find("\"is_gnr_sp\":false") != std::string::npos);
        TEST_CHECK(out.find("\"core_count\":26") != std::string::npos);
        TEST_CHECK(out.find("\"intel_hedt_id\":0") != std::string::npos);
        TEST_CHECK(out.find("\"target_class\":\"intel_ctl2\"") != std::string::npos);

        // Explicit --cores override MUST be respected even when leaf1Eax != 0!
        out = runCmd(st, {"r9-intel-ctl", "launch-audit", "--live", "--cores", "12"}, 0);
        TEST_CHECK(out.find("\"core_count\":12") != std::string::npos);
        TEST_CHECK(out.find("\"intel_hedt_id\":0") != std::string::npos);
        TEST_CHECK(out.find("\"target_class\":\"intel_ctl2\"") != std::string::npos);

        // Leaf 0x0B fallback (SMT=2, 52 logical -> 26 physical cores)
        MockState st0b;
        st0b.pci0000VidDid = 0x09a28086u;
        st0b.cpuidMaxLeaf = 0x16u;
        st0b.cpuidLeaf1Eax = 0x000806F8u;
        st0b.cpuidExtra[std::make_pair(0x0Bu, 0u)] = {{0u, 2u, (1u << 8), 0u}};
        st0b.cpuidExtra[std::make_pair(0x0Bu, 1u)] = {{0u, 52u, (2u << 8), 0u}};
        st0b.cpuidExtra[std::make_pair(0x0Bu, 2u)] = {{0u, 0u, 0u, 0u}};
        out = runCmd(st0b, {"r9-intel-ctl", "launch-audit", "--live"}, 0);
        TEST_CHECK(out.find("\"core_count\":26") != std::string::npos);
        TEST_CHECK(out.find("\"target_class\":\"intel_ctl2\"") != std::string::npos);

        // GNR-SP (06_AD + 0x09a2) -> intel_ctl5, gnr_sp_r8=true
        MockState stGnr;
        stGnr.pci0000VidDid = 0x09a28086u;
        stGnr.cpuidLeaf1Eax = 0x000A06D0u;
        out = runCmd(stGnr, {"r9-intel-ctl", "launch-audit", "--live"}, 0);
        TEST_CHECK(out.find("\"gnr_sp_r8\":true") != std::string::npos);
        TEST_CHECK(out.find("\"is_gnr_sp\":true") != std::string::npos);
        TEST_CHECK(out.find("\"target_class\":\"intel_ctl5\"") != std::string::npos);

        // ARL (0x7D00) -> intel_ctl3, ADL (0x4660) -> intel_ctl, NVL (0xD700) -> intel_ctl6
        MockState stArl; stArl.pci0000VidDid = 0x7D008086u; stArl.cpuidLeaf1Eax = 0x000C0660u;
        out = runCmd(stArl, {"r9-intel-ctl", "launch-audit", "--live"}, 0);
        TEST_CHECK(out.find("\"is_arl\":true") != std::string::npos);
        TEST_CHECK(out.find("\"target_class\":\"intel_ctl3\"") != std::string::npos);

        MockState stAdl; stAdl.pci0000VidDid = 0x46608086u; stAdl.cpuidLeaf1Eax = 0x000B0671u;
        out = runCmd(stAdl, {"r9-intel-ctl", "launch-audit", "--live"}, 0);
        TEST_CHECK(out.find("\"is_adl\":true") != std::string::npos);
        TEST_CHECK(out.find("\"target_class\":\"intel_ctl\"") != std::string::npos);

        MockState stNvl; stNvl.pci0000VidDid = 0xD7008086u; stNvl.cpuidLeaf1Eax = 0x000E0600u;
        out = runCmd(stNvl, {"r9-intel-ctl", "launch-audit", "--live"}, 0);
        TEST_CHECK(out.find("\"is_nvl\":true") != std::string::npos);
        TEST_CHECK(out.find("\"target_class\":\"intel_ctl6\"") != std::string::npos);
    }

    // 2. Non-matching Intel gen guards on SPR-WS (06_8F): nvl-status, gnr-vidtable --live, z790-timings-adl, z790-adl-report/edit
    {
        MockState spr;
        spr.pci0000VidDid = 0x09a28086u;
        spr.cpuidLeaf1Eax = 0x000806F8u; // SPR-WS 06_8F

        const std::vector<std::vector<std::string>> sprRefused = {
            {"r9-intel-ctl", "nvl-status"},
            {"r9-intel-ctl", "nvl-status", "--init-probe"},
            {"r9-intel-ctl", "gnr-vidtable", "--live", "--cores", "2"},
            {"r9-intel-ctl", "gnr-vidtable", "--live", "--is-nvl", "--cores", "2"},
            {"r9-intel-ctl", "w790-w890-z790", "--op", "z790-timings-adl"},
            {"r9-intel-ctl", "w790-w890-z790", "--op", "z790-adl-report"},
            {"r9-intel-ctl", "w790-w890-z790", "--op", "z790-adl-edit", "--ordinal", "0", "--value", "32", "--apply"}
        };
        for (std::size_t i = 0u; i < sprRefused.size(); ++i) {
            spr.resetOpCounters();
            const std::string out = runCmd(spr, sprRefused[i], 3);
            TEST_CHECK(out.find("\"ok\":false") != std::string::npos);
            TEST_CHECK(out.find("\"error\":-19") != std::string::npos);
            TEST_CHECK(out.find("\"hardware_accessed\":false") != std::string::npos);
            TEST_CHECK(spr.totalNonCpuidOps() == 0u);
        }

        // Exempt offline paths still succeed on SPR-WS with 0 HW ops!
        spr.resetOpCounters();
        std::string out = runCmd(spr, {"r9-intel-ctl", "nvl-status", "--lvr-only", "--lvr-raw", "512", "--lvr-idx", "1"}, 0);
        TEST_CHECK(out.find("\"lvr_target_mv\":1000") != std::string::npos);
        out = runCmd(spr, {"r9-intel-ctl", "gnr-vidtable", "--core-vids", "1100", "--core-ratios", "52"}, 0);
        TEST_CHECK(out.find("\"hardware_accessed\":false") != std::string::npos);
        TEST_CHECK(spr.totalNonCpuidOps() == 0u);

        // W790 host bridge 0x09a2 blocks z790-timings-adl with 0 MMIO reads even if leaf 1 == 0!
        MockState w790NoLeaf1;
        w790NoLeaf1.pci0000VidDid = 0x09a28086u;
        out = runCmd(w790NoLeaf1, {"r9-intel-ctl", "w790-w890-z790", "--op", "z790-timings-adl"}, 3);
        TEST_CHECK(out.find("\"error\":-19") != std::string::npos);
        TEST_CHECK(out.find("\"hardware_accessed\":false") != std::string::npos);
        TEST_CHECK(w790NoLeaf1.memReadCount == 0u);

        // Non-zero OCMB CC blocks z790-adl-report on ADL (06_B7) with -ENODEV
        MockState adlBadCc;
        adlBadCc.cpuidLeaf1Eax = 0x000B0671u;
        adlBadCc.forceOcmbReadHi = 0x01u;
        out = runCmd(adlBadCc, {"r9-intel-ctl", "w790-w890-z790", "--op", "z790-adl-report"}, 3);
        TEST_CHECK(out.find("\"error\":-19") != std::string::npos);
        TEST_CHECK(out.find("\"hardware_accessed\":false") != std::string::npos);

        // GNR-SP (06_AD): gnr-vidtable --live allowed; gnr-vidtable --live --is-nvl refused (-19)
        MockState gnr;
        gnr.cpuidLeaf1Eax = 0x000A06D0u;
        out = runCmd(gnr, {"r9-intel-ctl", "gnr-vidtable", "--live", "--cores", "2"}, 0);
        TEST_CHECK(out.find("\"hardware_accessed\":true") != std::string::npos);
        gnr.resetOpCounters();
        out = runCmd(gnr, {"r9-intel-ctl", "gnr-vidtable", "--live", "--is-nvl", "--cores", "2"}, 3);
        TEST_CHECK(out.find("\"error\":-19") != std::string::npos);
        TEST_CHECK(gnr.totalNonCpuidOps() == 0u);
    }

    // 3. w790-refresh optional 0xc4 (MC_VCCD): Miss -> mc_vccd_present:false + 16 labels + N/A; Hit -> true; BusError -> -EIO
    {
        // Miss (NACK 0x84)
        MockState stMiss;
        stMiss.simulateEcSmbus = true;
        stMiss.ecSmbus0xc4Status = 0x84u;
        std::string out = runCmd(stMiss, {"r9-intel-ctl", "w790-w890-z790", "--op", "w790-refresh"}, 0);
        TEST_CHECK(out.find("\"mc_vccd_present\":false") != std::string::npos);
        TEST_CHECK(out.find("\"labels_updated\":16") != std::string::npos);
        TEST_CHECK(out.find("\"name\":\"MC_VCCD\",\"available\":false,\"value\":0,\"display\":\"N/A\"") != std::string::npos);
        TEST_CHECK(stMiss.ec0xc4WriteCount == 0u);

        // Hit (0x80)
        MockState stHit;
        stHit.simulateEcSmbus = true;
        stHit.ecSmbus0xc4Status = 0x80u;
        out = runCmd(stHit, {"r9-intel-ctl", "w790-w890-z790", "--op", "w790-refresh"}, 0);
        TEST_CHECK(out.find("\"mc_vccd_present\":true") != std::string::npos);
        TEST_CHECK(out.find("\"labels_updated\":16") != std::string::npos);
        TEST_CHECK(out.find("\"name\":\"MC_VCCD\",\"available\":true") != std::string::npos);

        // BusError -> fail closed!
        MockState stErr;
        stErr.simulateEcSmbus = true;
        stErr.ecSmbus0xc4BusError = true;
        out = runCmd(stErr, {"r9-intel-ctl", "w790-w890-z790", "--op", "w790-refresh"}, 3);
        TEST_CHECK(out.find("\"ok\":false") != std::string::npos);
        TEST_CHECK(out.find("\"labels_updated\":0") != std::string::npos);
        TEST_CHECK(stErr.ec0xc4WriteCount == 0u);
    }
}

} // namespace

int main() {
    testCatalogAndDispatch();
    testLaunchAudit();
    testNvlStatus();
    testGnrVidTable();
    testApplyVoltageAndGate();
    testApplyRatiosAndGate();
    testApplyFabric();
    testApplyNpu();
    testApplyNguAndGt();
    testWaterPreset();
    testProfileSaveAndLoad();
    testW790W890Z790();
    testAmdHostRefusalAndLaunchAuditExempt();
    testR16SprWsRouteGuardsAndW790OptionalMcVccd();
    std::cout << "r9_d07_cli_test: ALL 13 SUBCOMMANDS & GATES PASSED" << std::endl;
    return 0;
}
