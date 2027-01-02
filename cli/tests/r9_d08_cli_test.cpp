// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d08_cmd.h"
#include "r9_cli_common.h"
#include "core/r84_s04b_xoc_pm_tools.h"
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
#include <deque>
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
using namespace octool::core::r84_s04b;

namespace {

std::string tempDirBase() {
    const char *envTmp = std::getenv("TMPDIR");
    if (!envTmp || envTmp[0] == '\0') envTmp = std::getenv("TEMP");
    if (!envTmp || envTmp[0] == '\0') envTmp = std::getenv("TMP");
    if (envTmp && envTmp[0] != '\0') return std::string(envTmp);
    return std::string(".");
}

class TempFileGuard {
public:
    TempFileGuard(const std::string &name, const std::string &contents) {
        static unsigned seq = 0u;
        ++seq;
        path_ = tempDirBase() + "/octool_r9_d08_" + std::to_string(seq) + "_" + name;
        if (!contents.empty()) {
            std::ofstream ofs(path_.c_str(), std::ios::binary | std::ios::trunc);
            assert(ofs.good());
            ofs.write(contents.data(), static_cast<std::streamsize>(contents.size()));
            ofs.flush();
            assert(ofs.good());
        }
    }
    ~TempFileGuard() {
        if (!path_.empty()) std::remove(path_.c_str());
    }
    const std::string &path() const { return path_; }

private:
    std::string path_;
};

struct OcmbMockReply {
    unsigned busyPolls;
    std::uint8_t statusByte;
    std::uint32_t data;
    bool hangForever;
    OcmbMockReply(unsigned bp = 0u, std::uint8_t st = 0u,
                  std::uint32_t d = 0u, bool hang = false)
        : busyPolls(bp), statusByte(st), data(d), hangForever(hang) {}
};

struct MockDeviceState {
    unsigned openCount = 0u;
    unsigned hwOpCount = 0u;
    CpuIdReply cpuidLeaf0;
    CpuIdReply cpuidLeaf1;

    // MSR state + trace
    std::map<std::pair<unsigned, std::uint32_t>, std::uint64_t> msrs;
    std::vector<std::uint32_t> msrReadRegs;
    std::uint64_t pm0EnergyStepPerRead = 0ULL;
    std::vector<Request> msrWrites;
    std::vector<std::pair<unsigned, std::uint64_t> > ocmbWrites;
    unsigned ocmbReadCount = 0u;
    std::deque<OcmbMockReply> ocmbQueue;
    std::map<std::uint32_t, OcmbMockReply> ocmbByCmd;
    OcmbMockReply activeOcmb;
    unsigned activeBusyRemaining = 0u;

    // PCI config & MB_SMB I/O trace for ensureMbSmb verification
    std::map<std::uint32_t, std::uint32_t> pciDwords;
    unsigned pciReadCount = 0u;
    std::vector<std::uint16_t> mbSmbIoPortsHit;

    // EC port 0x66/0x62 banked RAM + SMBus mailbox emulation
    std::uint8_t ecBank = 0u;
    std::uint8_t ecRam[8][256];
    int ecPhase = 0; // 0=idle, 1=read_off, 2=write_off, 3=write_val
    std::uint8_t ecPendingOff = 0u;
    std::uint8_t ecReadLatched = 0u;
    unsigned ecStopCount = 0u;
    unsigned ecStartCount = 0u;

    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> smbusBytes;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint16_t> smbusWords;
    std::vector<std::pair<std::uint16_t, std::uint16_t> > smbusWordWrites;
    std::vector<std::pair<std::uint16_t, std::uint8_t> > smbusByteWrites;

    MockDeviceState() {
        std::memset(ecRam, 0, sizeof(ecRam));
        ecRam[0][0x01] = 0x80u; // mailbox done
    }

    static std::uint32_t pciKey(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off) {
        return ((bus & 0xffu) << 16) | ((dev & 0x1fu) << 11) | ((fn & 0x7u) << 8) | (off & 0xffu);
    }

    void setPciDword(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off, std::uint32_t val) {
        pciDwords[pciKey(bus, dev, fn, off)] = val;
    }

    void setAmdCpuid() {
        cpuidLeaf0 = CpuIdReply();
        cpuidLeaf1 = CpuIdReply();
        cpuidLeaf0.error = 0;
        cpuidLeaf0.words[0] = 0x10u;
        cpuidLeaf0.words[1] = 0x68747541u; // "Auth"
        cpuidLeaf0.words[3] = 0x69746e65u; // "enti"
        cpuidLeaf0.words[2] = 0x444d4163u; // "cAMD"
    }

    void setIntelCpuid() {
        cpuidLeaf0 = CpuIdReply();
        cpuidLeaf1 = CpuIdReply();
        cpuidLeaf0.error = 0;
        cpuidLeaf0.words[0] = 0x20u;
        cpuidLeaf0.words[1] = 0x756e6547u; // "Genu"
        cpuidLeaf0.words[3] = 0x49656e69u; // "ineI"
        cpuidLeaf0.words[2] = 0x6c65746eu; // "ntel"
    }

    void setIntelCpuidLeaf1(std::uint32_t leaf1Eax) {
        setIntelCpuid();
        cpuidLeaf1.error = 0;
        cpuidLeaf1.words[0] = leaf1Eax;
    }

    void setMsr(unsigned cpu, std::uint32_t reg, std::uint64_t val) {
        msrs[std::make_pair(cpu, reg)] = val;
    }

    std::uint64_t getMsr(unsigned cpu, std::uint32_t reg) const {
        const auto it = msrs.find(std::make_pair(cpu, reg));
        return (it != msrs.end()) ? it->second : 0ULL;
    }

    void handleEcMailboxLaunch(std::uint8_t opcode) {
        const std::uint8_t addr = ecRam[0][0x02];
        const std::uint8_t reg = ecRam[0][0x03];
        if (opcode == 0x06u) { // WrSmbByte
            const std::uint8_t val = ecRam[0][0x04];
            smbusBytes[std::make_pair(addr, reg)] = val;
            smbusByteWrites.push_back(std::make_pair(
                static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8) | reg), val));
            ecRam[0][0x01] = 0x80u;
        } else if (opcode == 0x07u) { // RdSmbByte
            const auto it = smbusBytes.find(std::make_pair(addr, reg));
            ecRam[0][0x04] = (it != smbusBytes.end()) ? it->second : 0u;
            ecRam[0][0x01] = 0x80u;
        } else if (opcode == 0x08u) { // WrSmbWord
            const std::uint16_t val = static_cast<std::uint16_t>(
                static_cast<unsigned>(ecRam[0][0x04]) |
                (static_cast<unsigned>(ecRam[0][0x05]) << 8));
            smbusWords[std::make_pair(addr, reg)] = val;
            smbusWordWrites.push_back(std::make_pair(
                static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8) | reg), val));
            ecRam[0][0x01] = 0x80u;
        } else if (opcode == 0x09u) { // RdSmbWord
            const auto it = smbusWords.find(std::make_pair(addr, reg));
            const std::uint16_t val = (it != smbusWords.end()) ? it->second : 0u;
            ecRam[0][0x04] = static_cast<std::uint8_t>(val & 0xffu);
            ecRam[0][0x05] = static_cast<std::uint8_t>((val >> 8) & 0xffu);
            ecRam[0][0x01] = 0x80u;
        } else {
            ecRam[0][0x01] = 0x80u;
        }
    }
};

class MockD08HardwareBackend final : public HardwareBackend {
public:
    explicit MockD08HardwareBackend(MockDeviceState &state) : state_(state) {}

    Reply execute(const Request &req) override {
        ++state_.hwOpCount;
        Reply r;
        if (req.space == Space::Msr) {
            const std::uint32_t reg = static_cast<std::uint32_t>(req.address);
            if (req.write) {
                state_.msrWrites.push_back(req);
                if (reg == kMsrOcMailbox) {
                    state_.ocmbWrites.push_back(std::make_pair(req.cpu, req.value));
                    const std::uint32_t cmd = static_cast<std::uint32_t>(req.value >> 32);
                    const std::uint32_t data = static_cast<std::uint32_t>(req.value & 0xffffffffu);
                    if (!state_.ocmbQueue.empty()) {
                        state_.activeOcmb = state_.ocmbQueue.front();
                        state_.ocmbQueue.pop_front();
                        state_.activeBusyRemaining = state_.activeOcmb.busyPolls;
                        return r;
                    }
                    const auto it = state_.ocmbByCmd.find(cmd);
                    if (it != state_.ocmbByCmd.end()) {
                        state_.activeOcmb = it->second;
                        state_.activeBusyRemaining = state_.activeOcmb.busyPolls;
                        return r;
                    }
                    state_.activeOcmb = OcmbMockReply(0u, 0u, data, false);
                    state_.activeBusyRemaining = 0u;
                    return r;
                }
                state_.msrs[std::make_pair(req.cpu, reg)] = req.value;
                return r;
            }
            if (reg == kMsrOcMailbox) {
                ++state_.ocmbReadCount;
                if (state_.activeOcmb.hangForever) {
                    r.value = (static_cast<std::uint64_t>(0x80000000u) << 32) | state_.activeOcmb.data;
                    return r;
                }
                if (state_.activeBusyRemaining > 0u) {
                    --state_.activeBusyRemaining;
                    r.value = (static_cast<std::uint64_t>(0x80000000u) << 32) | state_.activeOcmb.data;
                    return r;
                }
                r.value = (static_cast<std::uint64_t>(state_.activeOcmb.statusByte) << 32) |
                          state_.activeOcmb.data;
                return r;
            }
            state_.msrReadRegs.push_back(reg);
            const auto it = state_.msrs.find(std::make_pair(req.cpu, reg));
            if (it != state_.msrs.end()) {
                r.value = it->second;
                if (reg == kMsrPkgEnergyStatus && state_.pm0EnergyStepPerRead > 0ULL) {
                    it->second = (it->second + state_.pm0EnergyStepPerRead) & 0xffffffffULL;
                }
                return r;
            }
            const auto it0 = state_.msrs.find(std::make_pair(0u, reg));
            if (it0 != state_.msrs.end()) {
                r.value = it0->second;
                if (reg == kMsrPkgEnergyStatus && state_.pm0EnergyStepPerRead > 0ULL) {
                    it0->second = (it0->second + state_.pm0EnergyStepPerRead) & 0xffffffffULL;
                }
                return r;
            }
            r.value = 0ULL;
            return r;
        }

        if (req.space == Space::Pci) {
            if (!req.write) {
                ++state_.pciReadCount;
                const std::uint32_t key = MockDeviceState::pciKey(
                    req.bus, req.device, req.function, static_cast<std::uint16_t>(req.address));
                const auto it = state_.pciDwords.find(key);
                r.value = (it != state_.pciDwords.end()) ? it->second : 0xffffffffu;
            }
            return r;
        }

        if (req.space == Space::Io) {
            if (req.address == 0x66u) {
                if (!req.write) {
                    r.value = 0x01u; // OBF=1, IBF=0
                    return r;
                }
                const std::uint8_t cmd = static_cast<std::uint8_t>(req.value & 0xffu);
                if (cmd == 0x80u) state_.ecPhase = 1;
                else if (cmd == 0x81u) state_.ecPhase = 2;
                return r;
            }
            if (req.address == 0x62u) {
                if (!req.write) {
                    r.value = state_.ecReadLatched;
                    return r;
                }
                const std::uint8_t b = static_cast<std::uint8_t>(req.value & 0xffu);
                if (state_.ecPhase == 1) {
                    state_.ecReadLatched = state_.ecRam[state_.ecBank & 7u][b];
                    state_.ecPhase = 0;
                } else if (state_.ecPhase == 2) {
                    state_.ecPendingOff = b;
                    state_.ecPhase = 3;
                } else if (state_.ecPhase == 3) {
                    if (state_.ecPendingOff == 0xffu) {
                        state_.ecBank = b;
                    } else {
                        state_.ecRam[state_.ecBank & 7u][state_.ecPendingOff] = b;
                        if ((state_.ecBank & 7u) == 4u && state_.ecPendingOff == 0x00u) {
                            if (b == 0x00u) ++state_.ecStopCount;
                            else if (b == 0x02u) ++state_.ecStartCount;
                        }
                        if ((state_.ecBank & 7u) == 0u && state_.ecPendingOff == 0x00u) {
                            state_.handleEcMailboxLaunch(b);
                        }
                    }
                    state_.ecPhase = 0;
                }
                return r;
            }
            const std::uint16_t port = static_cast<std::uint16_t>(req.address);
            if ((port >= 0x0780u && port <= 0x078fu) || (port >= 0xefa0u && port <= 0xefafu)) {
                state_.mbSmbIoPortsHit.push_back(port);
                const std::uint16_t off = static_cast<std::uint16_t>(port & 0x0fu);
                if (!req.write) {
                    if (off == 0x00u) r.value = 0x02u; // INTR=1, BUSY=0, INUSE=0
                    else if (off == 0x05u) r.value = 0xddu; // VID 221 lo byte (1350 mV on 3701)
                    else if (off == 0x06u) r.value = 0x00u;
                    else r.value = 0x00u;
                }
                return r;
            }
            r.value = 0ULL;
            return r;
        }

        r.value = 0ULL;
        return r;
    }

    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        if (leaf == 0u) return state_.cpuidLeaf0;
        if (leaf == 1u) return state_.cpuidLeaf1;
        return CpuIdReply();
    }

    Backend backend(Space) const override {
        return Backend::Direct;
    }

private:
    MockDeviceState &state_;
};

BackendFactory makeFactory(MockDeviceState &state) {
    return [&state]() -> std::unique_ptr<HardwareBackend> {
        ++state.openCount;
        return std::unique_ptr<HardwareBackend>(new MockD08HardwareBackend(state));
    };
}

std::string runCmd(MockDeviceState &state,
                   const std::vector<std::string> &args,
                   int expectedExit) {
    std::ostringstream out;
    const int rc = runR9D08Command(args, out, makeFactory(state));
    if (rc != expectedExit) {
        std::cerr << "Expected exit " << expectedExit << ", got " << rc
                  << "\nOutput: " << out.str() << "\n";
    }
    assert(rc == expectedExit);
    return out.str();
}

void assertHas(const std::string &haystack, const std::string &needle) {
    if (haystack.find(needle) == std::string::npos) {
        std::cerr << "Missing expected substring: " << needle << "\nIn output:\n" << haystack << "\n";
        assert(false);
    }
}

void testApiAndCatalogParity() {
    assert(isR9D08Command("r9-intel-xoc-pm"));
    assert(!isR9D08Command("r9-intel-ctl"));
    assert(!isR9D08Command(""));

    const char *help = r9D08HelpAppendix();
    assert(help != nullptr);
    const std::string helpStr(help);
    assertHas(helpStr, "r9-intel-xoc-pm");

    const R9ParityEntry *entry = findR9ParityByCliCommand("r9-intel-xoc-pm");
    assert(entry != nullptr);
    assert(entry->domain == "D08");
    assert(entry->safety == R9WriteSafety::ExplicitApplyConfirm);
    assert(entry->cliSubcommands.size() == 12u);

    for (std::size_t i = 0; i < entry->cliSubcommands.size(); ++i) {
        assertHas(helpStr, entry->cliSubcommands[i]);
    }

    MockDeviceState st;
    std::string out = runCmd(st, {"r9-intel-xoc-pm"}, 2);
    assertHas(out, "\"ok\":false");
    assert(st.openCount == 0u);

    out = runCmd(st, {"r9-intel-xoc-pm", "nonexistent-sub"}, 2);
    assertHas(out, "Unknown subcommand");
    assert(st.openCount == 0u);

    out = runCmd(st, {"r9-intel-xoc-pm", "pm0", "--unknown-flag"}, 2);
    assertHas(out, "Unknown option");
    assert(st.openCount == 0u);

    out = runCmd(st, {"r9-intel-xoc-pm", "pm0", "--cpu", "0", "--cpus", "0,1"}, 2);
    assertHas(out, "Conflicting options");
    assert(st.openCount == 0u);
}

void testAdlXoc() {
    MockDeviceState st;
    // Primary VRM6926 (R8Vrm3701 @ 0x40): 0xcf bit 11 override active, VID code 231 => 245 + 231*5 = 1400 mV
    st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0xcfu))] = 0x0800u;
    st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] = 231u;
    // Secondary VRM2940 (R8Vrm2825 @ 0x42): 0x5f bit 9 override active, VID code 220 => 220*5 = 1100 mV
    st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x42u), static_cast<std::uint8_t>(0x5fu))] = 0x0200u;
    st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x42u), static_cast<std::uint8_t>(0x21u))] = 220u;
    st.setMsr(0u, kMsrTurboRatioLimit, fillEightBytes(54u));
    st.setMsr(0u, kMsrAtomTurboLimit, fillEightBytes(42u));
    st.setMsr(0u, kMsrUncoreRatioLimit, (44ULL << 8) | 44ULL);
    st.setMsr(0u, kMsrThermStatus, 100ULL << 16); // 100 - 100 = 0 C

    // 1. Offline capture (zero hardware access)
    TempFileGuard cap("adl.json",
                      "{\"schema\":1,\"board\":\"z790\",\"action\":\"adl_xoc\","
                      "\"pci_vendor\":32902,\"inputs\":{\"xoc_risky\":true,\"core0_temp_c\":0,\"vcore_mv\":1400}}");
    std::string out = runCmd(st, {"r9-intel-xoc-pm", "adl-xoc", "--capture", cap.path()}, 0);
    assert(st.openCount == 0u);
    assertHas(out, "\"offline\":true");
    assertHas(out, "\"action\":\"adl_xoc\"");
    assertHas(out, "\"raw\":\"true\"");

    // Capture + --apply rejected
    out = runCmd(st, {"r9-intel-xoc-pm", "adl-xoc", "--capture", cap.path(), "--apply"}, 2);
    assert(st.openCount == 0u);

    // Invalid --vrm-family rejected before hardware open
    out = runCmd(st, {"r9-intel-xoc-pm", "adl-xoc", "--vrm-family", "bogus"}, 2);
    assert(st.openCount == 0u);

    // 2. --apply gate on write ops (zero hardware opens!)
    const char *const kAdlWriteOps[4] = {"step-p", "step-e", "step-ring", "apply-voltages"};
    for (int i = 0; i < 4; ++i) {
        std::vector<std::string> cmd = {"r9-intel-xoc-pm", "adl-xoc", "--op", kAdlWriteOps[i]};
        if (std::string(kAdlWriteOps[i]) == "apply-voltages") {
            cmd.push_back("--vcore-mv");
            cmd.push_back("1450");
        }
        out = runCmd(st, cmd, 2);
        assertHas(out, "--apply");
        assert(st.openCount == 0u);
    }

    // 3. Live read without --apply (VID codes decoded to mV + balanced EC arbitration)
    out = runCmd(st, {"r9-intel-xoc-pm", "adl-xoc", "--op", "read", "--xoc-risky"}, 0);
    assert(st.openCount == 1u);
    assertHas(out, "\"vrm_family\":\"vrm3701\"");
    assertHas(out, "\"vrm2940_family\":\"vrm2825\"");
    assertHas(out, "\"vcore_mv\":1400");
    assertHas(out, "\"vrm2940_mv\":1100");
    assertHas(out, "\"ln2_patch_eligible\":true");
    assert(st.ecStopCount > 0u && st.ecStopCount == st.ecStartCount);

    // 4. Live apply-voltages with --apply (writes VID codes 241 & 230, NEVER raw mV 1450/1150!)
    st.smbusWordWrites.clear();
    out = runCmd(st, {
        "r9-intel-xoc-pm", "adl-xoc", "--op", "apply-voltages",
        "--vcore-mv", "1450", "--vrm2940-mv", "1150",
        "--ivr-sa-mv", "1200", "--ivr-l2-mv", "1250", "--apply"
    }, 0);
    assertHas(out, "\"applied\":true");
    assert(st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] == 241u);
    assert(st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x42u), static_cast<std::uint8_t>(0x21u))] == 230u);
    assert(st.ecStopCount == st.ecStartCount);

    // 5. Live step-p (LN2 2050mV patch-in writes VID 361 then restores VID 241, NEVER raw 2050!)
    st.smbusWordWrites.clear();
    out = runCmd(st, {
        "r9-intel-xoc-pm", "adl-xoc", "--op", "step-p",
        "--p-ratio", "54", "--delta", "1", "--core0-temp", "0", "--xoc-risky", "--apply"
    }, 0);
    assertHas(out, "\"p_ratio\":55");
    assertHas(out, "\"saved_patch_vcore_mv\":1450");
    bool sawPatchVid361 = false;
    bool sawRaw2050 = false;
    for (std::size_t i = 0; i < st.smbusWordWrites.size(); ++i) {
        if (st.smbusWordWrites[i].first == 0x4021u) {
            if (st.smbusWordWrites[i].second == 361u) sawPatchVid361 = true;
            if (st.smbusWordWrites[i].second == 2050u) sawRaw2050 = true;
        }
    }
    assert(sawPatchVid361 && !sawRaw2050);
    assert(st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] == 241u);
    assert(st.ecStopCount == st.ecStartCount);

    out = runCmd(st, {"r9-intel-xoc-pm", "adl-xoc", "--op", "step-e", "--e-ratio", "42", "--delta", "1", "--apply"}, 0);
    assertHas(out, "\"e_ratio\":43");

    out = runCmd(st, {"r9-intel-xoc-pm", "adl-xoc", "--op", "step-ring", "--ring-ratio", "44", "--delta", "1", "--apply"}, 0);
    assertHas(out, "\"ring_ratio\":45");

    // 6. Profile save & offline/live load (1380 mV -> VID (1380-245)/5 = 227)
    TempFileGuard prof("adl.sav", "");
    const unsigned opensBefore = st.openCount;
    out = runCmd(st, {
        "r9-intel-xoc-pm", "adl-xoc", "--op", "save-profile", "--profile", prof.path(),
        "--vcore-mv", "1380", "--vrm2940-mv", "1120", "--ivr-sa-mv", "1190", "--ivr-l2-mv", "1210",
        "--p-ratio", "56", "--e-ratio", "44", "--ring-ratio", "46"
    }, 0);
    assert(st.openCount == opensBefore);

    out = runCmd(st, {"r9-intel-xoc-pm", "adl-xoc", "--op", "load-profile", "--profile", prof.path()}, 0);
    assert(st.openCount == opensBefore);
    assertHas(out, "\"vcore_mv\":1380");
    assertHas(out, "\"applied\":false");

    out = runCmd(st, {"r9-intel-xoc-pm", "adl-xoc", "--op", "load-profile", "--profile", prof.path(), "--apply"}, 0);
    assert(st.openCount == opensBefore + 1u);
    assertHas(out, "\"applied\":true");
    assert(st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] == 227u);
    assert(st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x42u), static_cast<std::uint8_t>(0x21u))] == 224u);
    assert(st.ecStopCount == st.ecStartCount);
}

void testArlXoc() {
    MockDeviceState st;
    // ARL VRM (R8Vrm3701 @ 0x40): 0xcf bit 11 override active, VID code 207 => 245 + 207*5 = 1280 mV
    st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0xcfu))] = 0x0800u;
    st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] = 207u;
    st.smbusBytes[std::make_pair(kEcSmbus1p8Addr, kEcSmbus1p8Cmd)] = 0x05u; // 1850 mV
    st.ocmbByCmd[0x80000026u] = OcmbMockReply(0u, 0u, (2u << 8) | 6u, false); // 2 * 16.67 MHz

    TempFileGuard cap("arl.json",
                      "{\"schema\":1,\"board\":\"arl\",\"action\":\"arl_xoc\","
                      "\"pci_vendor\":32902,\"inputs\":{\"v1p8_mv\":1850,\"mode\":\"safe\"}}");
    std::string out = runCmd(st, {"r9-intel-xoc-pm", "arl-xoc", "--capture", cap.path()}, 0);
    assert(st.openCount == 0u);
    assertHas(out, "E-core (fixed)");

    // --apply gate
    out = runCmd(st, {"r9-intel-xoc-pm", "arl-xoc", "--op", "apply-voltages", "--ecore-mv", "1180"}, 2);
    assertHas(out, "--apply");
    assert(st.openCount == 0u);

    // Live read without --apply
    out = runCmd(st, {"r9-intel-xoc-pm", "arl-xoc", "--op", "read"}, 0);
    assert(st.openCount == 1u);
    assertHas(out, "\"vrm_family\":\"vrm3701\"");
    assertHas(out, "\"vcore_mv\":1280");
    assertHas(out, "\"ec_1p8_mv\":1850");
    assert(st.ecStopCount > 0u && st.ecStopCount == st.ecStartCount);

    // Live init + apply-voltages (verifies D08-BUG-2 0x80000028/29 preserving [31:24],
    // Q04 fix targets CPU 1 E-core & VID code 219 for 1340 mV!)
    for (unsigned dom = 0u; dom <= 7u; ++dom) {
        st.ocmbByCmd[0x80000028u | (dom << 8)] = OcmbMockReply(0u, 0u, 0xaa000000u, false);
    }
    st.ocmbWrites.clear();
    out = runCmd(st, {"r9-intel-xoc-pm", "arl-xoc", "--op", "init", "--apply"}, 0);
    assertHas(out, "\"applied\":true");
    assertHas(out, "\"vcore_mv\":1280");
    unsigned arlVlim29Count = 0u;
    for (std::size_t i = 0; i < st.ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(st.ocmbWrites[i].second >> 32);
        const std::uint32_t eax = static_cast<std::uint32_t>(st.ocmbWrites[i].second & 0xffffffffu);
        if ((cmd & 0xffu) == 0x29u) {
            assert(eax == 0xaa00067au); // 1620 mV -> 0x67a (D08-BUG-3) + upper byte preserved (D08-BUG-2)
            ++arlVlim29Count;
        }
        assert((cmd & 0xffu) != 0x15u);
    }
    assert(arlVlim29Count == 8u);

    st.ocmbWrites.clear();
    out = runCmd(st, {
        "r9-intel-xoc-pm", "arl-xoc", "--op", "apply-voltages",
        "--cpus", "0,1", "--ecpus", "1",
        "--vcore-mv", "1340", "--pcore-mv", "1310", "--ecore-mv", "1170",
        "--v1p8-mv", "1750", "--ring-mv", "1210", "--apply"
    }, 0);
    assertHas(out, "\"ecore_mv\":1170");
    assertHas(out, "\"ec_1p8_mv\":1750");
    // 1340 mV => R8Vrm3701 VID (1340 - 245) / 5 = 219 (NEVER raw 1340!)
    assert(st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] == 219u);
    assert(st.ecStopCount == st.ecStartCount);
    // Verify E-core CPU 1 received an OCMB write (Q04 fix!)
    bool sawCpu1Ocmb = false;
    for (std::size_t i = 0; i < st.ocmbWrites.size(); ++i) {
        if (st.ocmbWrites[i].first == 1u) sawCpu1Ocmb = true;
    }
    assert(sawCpu1Ocmb);
    assert(st.smbusBytes[std::make_pair(kEcSmbus1p8Addr, kEcSmbus1p8Cmd)] == 0x85u);

    // Step P/E/Ring
    out = runCmd(st, {"r9-intel-xoc-pm", "arl-xoc", "--op", "step-p", "--cpus", "0,1", "--ecpus", "1", "--p-ratio", "55", "--step", "1", "--apply"}, 0);
    assertHas(out, "\"applied\":true");
    out = runCmd(st, {"r9-intel-xoc-pm", "arl-xoc", "--op", "step-e", "--e-ratio", "44", "--delta", "1", "--apply"}, 0);
    assertHas(out, "\"e_ratio\":45");
    out = runCmd(st, {"r9-intel-xoc-pm", "arl-xoc", "--op", "step-ring", "--ring-ratio", "40", "--delta", "1", "--apply"}, 0);
    assertHas(out, "\"ring_ratio\":41");
}

void testGnrXoc() {
    MockDeviceState st;
    // GNR VRM (R8Vrm2825 @ 0x40): 0x5f bit 9 override active, VID code 244 => 244*5 = 1220 mV
    st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x5fu))] = 0x0200u;
    st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] = 244u;

    // Offline capture
    TempFileGuard cap("gnr.json",
                      "{\"schema\":1,\"board\":\"global\",\"action\":\"gnr_xoc\","
                      "\"pci_vendor\":32902,\"inputs\":{\"freq_mhz\":5900,\"fused_ratio\":48,\"fused_vid_mv\":1050}}");
    std::string out = runCmd(st, {"r9-intel-xoc-pm", "gnr-xoc", "--capture", cap.path()}, 0);
    assert(st.openCount == 0u);
    assertHas(out, "\"control\":\"r23_branch\"");
    assertHas(out, "\"raw\":\"3\"");

    // Offline predict-r23 (safe branch 3 vs replay branch 2 Q08 witness)
    out = runCmd(st, {
        "r9-intel-xoc-pm", "gnr-xoc", "--op", "predict-r23",
        "--freq-mhz", "5900", "--fused-ratio", "48", "--fused-vid", "1050"
    }, 0);
    assert(st.openCount == 0u);
    assertHas(out, "\"curve_branch\":3");
    assertHas(out, "\"q08_witnessed\":false");

    out = runCmd(st, {
        "r9-intel-xoc-pm", "gnr-xoc", "--op", "predict-r23", "--mode", "replay",
        "--freq-mhz", "5900", "--fused-ratio", "48", "--fused-vid", "1050"
    }, 0);
    assert(st.openCount == 0u);
    assertHas(out, "\"curve_branch\":2");
    assertHas(out, "\"q08_witnessed\":true");

    // --apply gate
    out = runCmd(st, {"r9-intel-xoc-pm", "gnr-xoc", "--op", "apply-r23", "--cpus", "0,1"}, 2);
    assertHas(out, "--apply");
    assert(st.openCount == 0u);

    // Live read
    out = runCmd(st, {"r9-intel-xoc-pm", "gnr-xoc", "--op", "read"}, 0);
    assert(st.openCount == 1u);
    assertHas(out, "\"vrm_family\":\"vrm2825\"");
    assertHas(out, "\"vcore_mv\":1220");
    assert(st.ecStopCount > 0u && st.ecStopCount == st.ecStartCount);

    // Live apply-voltages clamps VCore <= 3000mV => R8Vrm2825 VID 3000/5 = 600 (NEVER raw 3000!)
    out = runCmd(st, {
        "r9-intel-xoc-pm", "gnr-xoc", "--op", "apply-voltages",
        "--vcore-mv", "3400", "--percore-mv", "1240", "--ring-mv", "1120", "--apply"
    }, 0);
    assertHas(out, "gnr_vcore_clamped=3000");
    assert(st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] == 600u);
    assert(st.ecStopCount == st.ecStartCount);

    // Live apply-r23 + step-ring
    out = runCmd(st, {
        "r9-intel-xoc-pm", "gnr-xoc", "--op", "apply-r23",
        "--cpus", "0,1", "--fused-ratio", "48", "--fused-vids", "1020,1080",
        "--max-voltage-mv", "1250", "--min-freq-mhz", "5200", "--max-freq-mhz", "5600", "--apply"
    }, 0);
    assertHas(out, "\"xoc_set_emitted\":true");
    assert(st.getMsr(0u, kMsrHwpRequest) != 0ULL);

    out = runCmd(st, {"r9-intel-xoc-pm", "gnr-xoc", "--op", "step-ring", "--delta", "1", "--ccd-count", "2", "--apply"}, 0);
    assertHas(out, "\"applied\":true");
    assertHas(out, "ufs_ccd1");
}

void testNvlXoc() {
    MockDeviceState st;
    // checkvrm=22 (0x0b56) selects R8Vrm2901 (non-Strix-Halo: 490 + 10*code).
    // Seed code 82 => 490 + 82*10 = 1310 mV.
    st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] = 82u;
    // MSR 0x196: freq = 300 * 16.67 = 5001 MHz, vid = 440 * 2.5 = 1100 mV
    st.setMsr(0u, kMsrCorePllRatioVolt, (440ULL << 16) | 300ULL);
    st.ocmbByCmd[0x80000026u] = OcmbMockReply(0u, 0u, 6u, false);

    TempFileGuard cap("nvl.json",
                      "{\"schema\":1,\"board\":\"nvl\",\"action\":\"nvl_xoc\","
                      "\"pci_vendor\":32902,\"inputs\":{\"checkvrm\":22,\"vcore_mv\":2800}}");
    std::string out = runCmd(st, {"r9-intel-xoc-pm", "nvl-xoc", "--capture", cap.path()}, 0);
    assert(st.openCount == 0u);
    assertHas(out, "\"raw\":\"0x0b56\"");
    assertHas(out, "\"raw\":\"2400\"");

    // --apply gate
    out = runCmd(st, {"r9-intel-xoc-pm", "nvl-xoc", "--op", "step-ring", "--delta", "1"}, 2);
    assertHas(out, "--apply");
    assert(st.openCount == 0u);

    // Live read without --apply (checkvrm=22 -> R8Vrm2901 decodes code 82 -> 1310 mV)
    out = runCmd(st, {"r9-intel-xoc-pm", "nvl-xoc", "--op", "read", "--checkvrm", "22"}, 0);
    assert(st.openCount == 1u);
    assertHas(out, "\"vrm_parent_id\":\"0x0b56\"");
    assertHas(out, "\"vrm_family\":\"vrm2901\"");
    assertHas(out, "\"vcore_mv\":1310");
    assertHas(out, "\"msr196_vid_mv\":1100");
    assert(st.ecStopCount > 0u && st.ecStopCount == st.ecStartCount);

    // Live apply-voltages on checkvrm=22 (R8Vrm2901): 2700 mV clamps to 2400 mV => VID (2400-490)/10 = 191!
    out = runCmd(st, {
        "r9-intel-xoc-pm", "nvl-xoc", "--op", "apply-voltages",
        "--checkvrm", "22", "--vcore-mv", "2700", "--apply"
    }, 0);
    assertHas(out, "\"vrm_family\":\"vrm2901\"");
    assertHas(out, "\"vcore_mv\":2400");
    assert(st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] == 191u);
    assert(st.ecStopCount == st.ecStartCount);

    // Live init on checkvrm=0 (0x054c -> R8Vrm1356Svid wrapped in D08LiveVrmAdapter 5mV SVID VID!)
    // Also verify D08-BUG-1 (percoreoverride_en 0x80000014 -> |8 -> 0x80000015) & D08-BUG-2 (0x80000028/29)!
    st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] = 213u; // 245 + 213*5 = 1310 mV
    st.ocmbByCmd[0x80000014u] = OcmbMockReply(0u, 0u, 0x00000001u, false);
    for (unsigned dom = 0u; dom <= 8u; ++dom) {
        st.ocmbByCmd[0x80000028u | (dom << 8)] = OcmbMockReply(0u, 0u, 0xaa000000u, false);
    }
    st.ocmbWrites.clear();
    out = runCmd(st, {"r9-intel-xoc-pm", "nvl-xoc", "--op", "init", "--checkvrm", "0", "--apply"}, 0);
    assertHas(out, "\"vrm_parent_id\":\"0x054c\"");
    assertHas(out, "\"vrm_family\":\"vrm1356\"");
    assertHas(out, "\"vcore_mv\":1310");
    bool sawNvlOverride15 = false;
    unsigned nvlVlim29Count = 0u;
    for (std::size_t i = 0; i < st.ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(st.ocmbWrites[i].second >> 32);
        const std::uint32_t eax = static_cast<std::uint32_t>(st.ocmbWrites[i].second & 0xffffffffu);
        if (cmd == 0x80000015u && eax == 0x00000009u) sawNvlOverride15 = true;
        if ((cmd & 0xffu) == 0x29u) {
            assert(eax == 0xaa00067au);
            ++nvlVlim29Count;
        }
    }
    assert(sawNvlOverride15 && nvlVlim29Count == 9u);

    out = runCmd(st, {
        "r9-intel-xoc-pm", "nvl-xoc", "--op", "step-ring",
        "--ring-ratio", "40", "--delta", "2", "--ccd-count", "2", "--apply"
    }, 0);
    assertHas(out, "\"label_14_text\":\"42\"");

    // Live apply-voltages on default 1356Svid with VCore clamp <= 2400 (VID (2400-245)/5 = 431) & status 0x12 stepdown!
    st.ocmbQueue.clear();
    st.ocmbQueue.push_back(OcmbMockReply(0u, 0u, 0u, false));       // GET pcore 0 (ratio==0 -> fused+1)
    st.ocmbQueue.push_back(OcmbMockReply(0u, 0x12u, 0u, false));    // SET rejected 0x12 -> -10mV retry
    st.ocmbQueue.push_back(OcmbMockReply(0u, 0u, 0u, false));       // SET accepted!
    out = runCmd(st, {
        "r9-intel-xoc-pm", "nvl-xoc", "--op", "apply-voltages",
        "--cpus", "0", "--vcore-mv", "2700", "--pcore-mv", "1320", "--apply"
    }, 0);
    assertHas(out, "\"vcore_mv\":2400");
    assertHas(out, "\"stepdown_retries\":1");
    assert(st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] == 431u);
    assert(st.ecStopCount == st.ecStartCount);

    // Explicit checkvrm=23 (0x17 -> R8Vrm3701) read/write VID verification (1350 mV -> (1350-245)/5 = 221)
    st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0xcfu))] = 0x0800u;
    out = runCmd(st, {
        "r9-intel-xoc-pm", "nvl-xoc", "--op", "apply-voltages",
        "--checkvrm", "23", "--vcore-mv", "1350", "--apply"
    }, 0);
    assertHas(out, "\"vrm_family\":\"vrm3701\"");
    assert(st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] == 221u);
    out = runCmd(st, {"r9-intel-xoc-pm", "nvl-xoc", "--op", "read", "--checkvrm", "23"}, 0);
    assertHas(out, "\"vcore_mv\":1350");

    // Save + live load profile (R8 Diff 7; 1350 mV on default 1356Svid -> VID 221)
    TempFileGuard prof("nvl.sav", "");
    out = runCmd(st, {
        "r9-intel-xoc-pm", "nvl-xoc", "--op", "save-profile", "--profile", prof.path(),
        "--vcore-mv", "1350", "--pcore-mv", "1300", "--ecore-mv", "1150", "--ring-mv", "1180",
        "--v1p8-mv", "1810", "--p-ratio", "56", "--e-ratio", "45", "--ring-ratio", "42"
    }, 0);
    out = runCmd(st, {"r9-intel-xoc-pm", "nvl-xoc", "--op", "load-profile", "--profile", prof.path()}, 2);
    assertHas(out, "--apply");

    out = runCmd(st, {
        "r9-intel-xoc-pm", "nvl-xoc", "--op", "load-profile", "--profile", prof.path(),
        "--cpus", "0,1", "--ecpus", "1", "--ccd-count", "2", "--apply"
    }, 0);
    assertHas(out, "\"applied\":true");
    assertHas(out, "\"vcore_mv\":1350");
    assert(st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] == 221u);
    assert(st.ecStopCount == st.ecStartCount);
}

void testPm0Pm2Pm3() {
    MockDeviceState st;
    st.setMsr(0u, kMsrUcodeRev, 0x00000123ULL << 32);
    st.setMsr(0u, kMsrTurboRatioLimit, fillEightBytes(54u));
    st.setMsr(0u, kMsrAtomTurboLimit, fillEightBytes(42u));
    st.setMsr(0u, kMsrPkgEnergyStatus, 100000ULL);
    st.setMsr(0u, kMsrPerfStatus, (static_cast<std::uint64_t>(9000u) << 32) | (52ULL << 8));
    st.setMsr(1u, kMsrPerfStatus, (static_cast<std::uint64_t>(8800u) << 32) | (50ULL << 8));
    st.setMsr(0u, kMsrThermStatus, 35ULL << 16); // 65 C
    st.setMsr(1u, kMsrThermStatus, 32ULL << 16); // 68 C
    st.setMsr(0u, kMsrCorePllRatioVolt, (460ULL << 16) | 312ULL); // 5201 MHz, 1150 mV
    st.setMsr(1u, kMsrCorePllRatioVolt, (450ULL << 16) | 300ULL); // 5001 MHz, 1125 mV
    st.ocmbByCmd[0x8000001cu] = OcmbMockReply(0u, 0u, 0x12345678u, false);

    // Offline captures for pm0, pm2, pm3 (zero hardware access)
    TempFileGuard cap0("pm0.json",
                       "{\"schema\":1,\"board\":\"global\",\"action\":\"intel_pm0\","
                       "\"pci_vendor\":32902,\"inputs\":{\"bclk_mhz\":102.5}}");
    TempFileGuard cap2("pm2.json",
                       "{\"schema\":1,\"board\":\"global\",\"action\":\"intel_pm2\","
                       "\"pci_vendor\":32902,\"inputs\":{\"mode\":\"safe\"}}");
    TempFileGuard cap3("pm3.json",
                       "{\"schema\":1,\"board\":\"nvl\",\"action\":\"intel_pm3\","
                       "\"pci_vendor\":32902,\"inputs\":{\"tick\":15}}");

    std::string out = runCmd(st, {"r9-intel-xoc-pm", "pm0", "--capture", cap0.path()}, 0);
    assertHas(out, "\"raw\":\"1000\"");
    out = runCmd(st, {"r9-intel-xoc-pm", "pm2", "--capture", cap2.path()}, 0);
    assertHas(out, "\"raw\":\"200\"");
    out = runCmd(st, {"r9-intel-xoc-pm", "pm3", "--capture", cap3.path()}, 0);
    assertHas(out, "\"raw\":\"true\"");
    assert(st.openCount == 0u);

    // Strictly read-only monitors reject --apply
    out = runCmd(st, {"r9-intel-xoc-pm", "pm0", "--apply"}, 2);
    out = runCmd(st, {"r9-intel-xoc-pm", "pm2", "--apply"}, 2);
    out = runCmd(st, {"r9-intel-xoc-pm", "pm3", "--apply"}, 2);
    assert(st.openCount == 0u);

    // Live PM0 without --apply (--interval-ms 0 keeps legacy test instant)
    out = runCmd(st, {"r9-intel-xoc-pm", "pm0", "--cpus", "0,1", "--bclk-mhz", "100", "--tcc", "100", "--ticks", "2", "--interval-ms", "0"}, 0);
    assertHas(out, "\"read_only\":true");
    assertHas(out, "\"ucode_rev\":\"0x00000123\"");
    assertHas(out, "\"freq_mhz\":5200");
    assertHas(out, "\"dts_temp_c\":65");

    // Live PM2 without --apply
    out = runCmd(st, {"r9-intel-xoc-pm", "pm2", "--cpus", "0,1"}, 0);
    assertHas(out, "\"read_only\":true");
    assertHas(out, "\"restretch_count\":1");
    assertHas(out, "\"0x12345678\"");

    // Live PM2 Q11 bounded timeout proof
    st.ocmbByCmd[0x8000001cu] = OcmbMockReply(0u, 0u, 0u, true); // hang forever
    st.ocmbReadCount = 0u;
    out = runCmd(st, {"r9-intel-xoc-pm", "pm2", "--cpus", "0", "--max-ocmb-polls", "7"}, 3);
    assertHas(out, "\"ok\":false");
    assert(st.ocmbReadCount == 7u);
    st.ocmbByCmd[0x8000001cu] = OcmbMockReply(0u, 0u, 0xabcdef01u, false);

    // Live PM3 without --apply (MSR 0x196 fast path + VZEDC ADC + tick%15)
    out = runCmd(st, {
        "r9-intel-xoc-pm", "pm3", "--cpus", "0,1",
        "--motherboard", "VZEDC_REF", "--use-adc", "--ticks", "2"
    }, 0);
    assertHas(out, "\"read_only\":true");
    assertHas(out, "\"pll_fast_path_flag\":\"0x0101\"");
    assertHas(out, "\"uses_msr196_fast_path\":true");
    assertHas(out, "\"adc_prompt_shown\":true");
    assertHas(out, "\"using_adc_reader\":true");
    assertHas(out, "\"used_msr196\":true");
    assertHas(out, "\"polled_ocmb1c_last_tick\":false");
}

void testPerfBias() {
    MockDeviceState st;
    st.setMsr(0u, kMsrSpecCtrl, 0x02ULL);
    st.setMsr(0u, kMsrPrefetchCtrl, 0x100ULL);

    TempFileGuard capIntel("pb_intel.json",
                           "{\"schema\":1,\"board\":\"global\",\"action\":\"intel_perfbias\","
                           "\"pci_vendor\":32902,\"inputs\":{\"enabled\":true}}");
    TempFileGuard capArl("pb_arl.json",
                         "{\"schema\":1,\"board\":\"arl\",\"action\":\"arl_perf_bias\","
                         "\"pci_vendor\":32902,\"inputs\":{\"preset_index\":2}}");
    TempFileGuard capGnr("pb_gnr.json",
                         "{\"schema\":1,\"board\":\"global\",\"action\":\"gnr_sp_perf_bias\","
                         "\"pci_vendor\":32902,\"inputs\":{\"preset_index\":6}}");
    std::string out = runCmd(st, {"r9-intel-xoc-pm", "perfbias", "--capture", capIntel.path()}, 0);
    assertHas(out, "\"raw\":\"1\"");
    out = runCmd(st, {"r9-intel-xoc-pm", "perfbias", "--capture", capArl.path()}, 0);
    assertHas(out, "3D Mark");
    out = runCmd(st, {"r9-intel-xoc-pm", "perfbias", "--capture", capGnr.path()}, 0);
    assertHas(out, "7Zip");
    assert(st.openCount == 0u);

    // --apply gate for all 3 families
    const char *const kFamilies[3] = {"intel", "arl", "gnr-sp"};
    for (int i = 0; i < 3; ++i) {
        out = runCmd(st, {"r9-intel-xoc-pm", "perfbias", "--family", kFamilies[i], "--op", "apply"}, 2);
        assertHas(out, "--apply");
        assert(st.openCount == 0u);
    }

    // Live read without --apply
    out = runCmd(st, {"r9-intel-xoc-pm", "perfbias", "--family", "intel", "--op", "read"}, 0);
    assertHas(out, "\"enabled\":true");
    out = runCmd(st, {"r9-intel-xoc-pm", "perfbias", "--family", "arl", "--op", "read"}, 0);
    assertHas(out, "\"presets\"");
    out = runCmd(st, {"r9-intel-xoc-pm", "perfbias", "--family", "gnr-sp", "--op", "read", "--preset", "7zip"}, 0);
    assertHas(out, "\"preset_msr_table\"");

    // Live apply with --apply
    out = runCmd(st, {"r9-intel-xoc-pm", "perfbias", "--family", "intel", "--op", "apply", "--enable", "false", "--cpus", "0,1", "--apply"}, 0);
    assertHas(out, "\"applied\":true");
    assert((st.getMsr(0u, kMsrSpecCtrl) & 2ULL) == 0ULL);
    assert((st.getMsr(1u, kMsrSpecCtrl) & 2ULL) == 0ULL);

    out = runCmd(st, {"r9-intel-xoc-pm", "perfbias", "--family", "arl", "--op", "apply", "--preset", "3dmark", "--cpus", "0,1", "--ecpus", "1", "--apply"}, 0);
    assertHas(out, "\"applied\":true");
    assert(st.getMsr(1u, kMsrPrefetchCtrl) == 0x88ULL);

    out = runCmd(st, {"r9-intel-xoc-pm", "perfbias", "--family", "gnr-sp", "--op", "apply", "--preset", "7zip", "--cpus", "0,1", "--apply"}, 0);
    assertHas(out, "\"applied\":true");
    assertHas(out, "\"Q19\"");
    assert(st.getMsr(0u, kMsrInvalidateLlc) == 0xffffffffffffffffULL);
}

void testArcOc() {
    MockDeviceState st;

    // Offline capture safe & replay modes (Q01 exit(0) avoided!)
    TempFileGuard capSafe("arc_safe.json",
                          "{\"schema\":1,\"board\":\"global\",\"action\":\"arc_oc\","
                          "\"pci_vendor\":32902,\"inputs\":{\"mode\":\"safe\"}}");
    TempFileGuard capReplay("arc_replay.json",
                            "{\"schema\":1,\"board\":\"global\",\"action\":\"arc_oc\","
                            "\"pci_vendor\":32902,\"inputs\":{\"mode\":\"replay\"}}");

    std::string out = runCmd(st, {"r9-intel-xoc-pm", "arc-oc", "--capture", capSafe.path()}, 0);
    assert(st.openCount == 0u);
    assertHas(out, "\"igcl_result\":\"0x40000026\"");
    assertHas(out, "\"fatal_exit_requested\":false");
    assertHas(out, "\"q01_exit_avoided\":true");

    out = runCmd(st, {"r9-intel-xoc-pm", "arc-oc", "--capture", capReplay.path()}, 0);
    assert(st.openCount == 0u);
    assertHas(out, "\"fatal_exit_requested\":true");
    assertHas(out, "\"Q01\"");

    // --apply gate before any OS probe
    out = runCmd(st, {"r9-intel-xoc-pm", "arc-oc", "--op", "apply", "--freq-offset", "100"}, 2);
    assertHas(out, "--apply");
    assert(st.openCount == 0u);

    // Live status & apply: never calls exit(0); on hosts without Arc IGCL returns clean exit 3 (-ENODEV)
    {
        std::ostringstream oss;
        const int rc = runR9D08Command({"r9-intel-xoc-pm", "arc-oc", "--op", "status"}, oss, makeFactory(st));
        assert(rc == 0 || rc == 3);
        assertHas(oss.str(), "\"fatal_exit_requested\":false");
    }
    {
        std::ostringstream oss;
        const int rc = runR9D08Command({
            "r9-intel-xoc-pm", "arc-oc", "--op", "apply",
            "--freq-offset", "125", "--power-limit", "200", "--apply"
        }, oss, makeFactory(st));
        assert(rc == 0 || rc == 3);
        assertHas(oss.str(), "\"fatal_exit_requested\":false");
    }
}

void testHgsAndPerfMetrics() {
    MockDeviceState st;
    // HGS read row=2, class=1 => cmd 0x80010226, perf=180 (0xb4), ee=120 (0x78)
    st.ocmbByCmd[0x80000026u] = OcmbMockReply(0u, 0u, 0u, false);
    st.ocmbByCmd[0x80010226u] = OcmbMockReply(0u, 0u, (120u << 8) | 180u, false);

    TempFileGuard capHgs("hgs.json",
                         "{\"schema\":1,\"board\":\"global\",\"action\":\"intel_hgs\","
                         "\"pci_vendor\":32902,\"inputs\":{\"row\":2,\"class\":1}}");
    std::string out = runCmd(st, {"r9-intel-xoc-pm", "hgs", "--capture", capHgs.path()}, 0);
    assert(st.openCount == 0u);
    assertHas(out, "0x80010226");

    // HGS --apply gate on write
    out = runCmd(st, {"r9-intel-xoc-pm", "hgs", "--op", "write", "--row", "2", "--class", "1", "--perf", "190", "--ee", "110"}, 2);
    assertHas(out, "--apply");
    assert(st.openCount == 0u);

    // HGS live probe & read without --apply
    out = runCmd(st, {"r9-intel-xoc-pm", "hgs", "--op", "probe"}, 0);
    assertHas(out, "\"supported\":true");
    out = runCmd(st, {"r9-intel-xoc-pm", "hgs", "--op", "read", "--row", "2", "--class", "1"}, 0);
    assertHas(out, "\"perf_raw\":180");
    assertHas(out, "\"ee_raw\":120");
    assertHas(out, "\"perf_override_active\":true");

    // HGS live write with --apply
    st.ocmbWrites.clear();
    out = runCmd(st, {
        "r9-intel-xoc-pm", "hgs", "--op", "write",
        "--row", "2", "--class", "1", "--perf", "190", "--ee", "110", "--apply"
    }, 0);
    assertHas(out, "\"applied\":true");
    assert(!st.ocmbWrites.empty());
    assert(static_cast<std::uint32_t>(st.ocmbWrites.back().second >> 32) == 0x80010227u);

    // Perf Metrics offline capture + live status/sample + --apply gate on enable/disable
    TempFileGuard capPm("pm_metric.json",
                        "{\"schema\":1,\"board\":\"global\",\"action\":\"intel_perf_metric\","
                        "\"pci_vendor\":32902,\"inputs\":{\"raw_byte0\":255,\"mode\":\"safe\"}}");
    const unsigned opensBeforePm = st.openCount;
    out = runCmd(st, {"r9-intel-xoc-pm", "perf-metrics", "--capture", capPm.path()}, 0);
    assert(st.openCount == opensBeforePm);
    assertHas(out, "100.00%");

    out = runCmd(st, {"r9-intel-xoc-pm", "perf-metrics", "--op", "enable", "--cpus", "0,1"}, 2);
    assertHas(out, "--apply");
    assert(st.openCount == opensBeforePm);
    out = runCmd(st, {"r9-intel-xoc-pm", "perf-metrics", "--op", "disable", "--cpus", "0,1"}, 2);
    assertHas(out, "--apply");
    assert(st.openCount == opensBeforePm);

    st.setMsr(0u, kMsrPerfCapabilities, 1ULL << 15);
    st.setMsr(0u, kMsrPerfMetrics, 0x336699cc00ff8040ULL);
    st.setMsr(1u, kMsrPerfMetrics, 0x336699cc00ff8040ULL);

    out = runCmd(st, {"r9-intel-xoc-pm", "perf-metrics", "--op", "status"}, 0);
    assertHas(out, "\"available\":true");

    out = runCmd(st, {"r9-intel-xoc-pm", "perf-metrics", "--op", "sample", "--cpus", "0,1", "--samples", "2", "--clear-after"}, 0);
    assertHas(out, "\"Retiring%\"");
    assertHas(out, "\"sample_count\":2");
    assertHas(out, "\"sample_count_after_clear\":0");

    out = runCmd(st, {"r9-intel-xoc-pm", "perf-metrics", "--op", "enable", "--cpus", "0,1", "--apply"}, 0);
    assertHas(out, "\"applied\":true");
    assert(st.getMsr(0u, kMsrPerfGlobalCtrl) != 0ULL);

    out = runCmd(st, {"r9-intel-xoc-pm", "perf-metrics", "--op", "disable", "--cpus", "0,1", "--apply"}, 0);
    assertHas(out, "\"applied\":true");
    assert(st.getMsr(0u, kMsrPerfGlobalCtrl) == 0ULL);
}

void testHedtTools() {
    MockDeviceState st;
    st.ocmbByCmd[0x80000026u] = OcmbMockReply(0u, 0u, 0u, false);

    // Offline captures for all 3 HEDT actions
    TempFileGuard capHedt("hedt.json",
                          "{\"schema\":1,\"board\":\"global\",\"action\":\"intel_hedt_window\","
                          "\"pci_vendor\":32902,\"inputs\":{\"core_count\":8,\"pct_worst\":25}}");
    TempFileGuard capFv("fv.json",
                        "{\"schema\":1,\"board\":\"global\",\"action\":\"freq_valid\","
                        "\"pci_vendor\":32902,\"inputs\":{\"mode\":\"safe\"}}");
    TempFileGuard capRep("rep.json",
                         "{\"schema\":1,\"board\":\"global\",\"action\":\"intel_report_ui\","
                         "\"pci_vendor\":32902,\"inputs\":{\"vr_volt_limit_mv\":1400,\"pl1_maxed\":false}}");

    std::string out = runCmd(st, {"r9-intel-xoc-pm", "hedt-tools", "--capture", capHedt.path()}, 0);
    assertHas(out, "\"raw\":\"6\"");
    out = runCmd(st, {"r9-intel-xoc-pm", "hedt-tools", "--capture", capFv.path()}, 0);
    assertHas(out, "injected_seam_safe");
    out = runCmd(st, {"r9-intel-xoc-pm", "hedt-tools", "--capture", capRep.path()}, 0);
    assertHas(out, "\"raw\":\"2\"");
    assert(st.openCount == 0u);

    // Mismatched capture action rejected cleanly
    TempFileGuard capWrong("wrong.json",
                           "{\"schema\":1,\"board\":\"global\",\"action\":\"intel_pm0\","
                           "\"pci_vendor\":32902,\"inputs\":{\"bclk_mhz\":100}}");
    out = runCmd(st, {"r9-intel-xoc-pm", "hedt-tools", "--capture", capWrong.path()}, 2);
    assertHas(out, "does not match subcommand");
    assert(st.openCount == 0u);

    // Read-only report + save + launch-audit + hotkey-loop (no --apply required!)
    TempFileGuard savedRep("report.txt", "");
    out = runCmd(st, {
        "r9-intel-xoc-pm", "hedt-tools", "--op", "report",
        "--gnr-sp", "--vr-volt-limit-mv", "1400", "--pl1-maxed", "false",
        "--save-path", savedRep.path()
    }, 0);
    assert(st.openCount == 0u);
    assertHas(out, "\"concern_count\":2");
    assertHas(out, "print_pcu");

    out = runCmd(st, {"r9-intel-xoc-pm", "hedt-tools", "--op", "launch-audit", "--action", "Monitoring", "--is-nvl"}, 0);
    assert(st.openCount == 0u);
    assertHas(out, "\"target_panel\":\"intel_pm3\"");

    out = runCmd(st, {"r9-intel-xoc-pm", "hedt-tools", "--op", "hotkey-loop"}, 3);
    assert(st.openCount == 0u);
    assertHas(out, "\"Q16\"");

    // --apply gate on all 3 hardware-writing HEDT operations
    out = runCmd(st, {"r9-intel-xoc-pm", "hedt-tools", "--op", "voltage-skew", "--target-mv", "1250"}, 2);
    assertHas(out, "--apply");
    out = runCmd(st, {"r9-intel-xoc-pm", "hedt-tools", "--op", "ratio-skew", "--base-ratio", "50"}, 2);
    assertHas(out, "--apply");
    out = runCmd(st, {"r9-intel-xoc-pm", "hedt-tools", "--op", "freq-valid"}, 2);
    assertHas(out, "--apply");
    assert(st.openCount == 0u);

    // Live launch-audit probing HGS
    out = runCmd(st, {"r9-intel-xoc-pm", "hedt-tools", "--op", "launch-audit", "--action", "HGS"}, 0);
    assert(st.openCount == 1u);
    assertHas(out, "\"allowed\":true");
    assertHas(out, "\"target_panel\":\"intel_hgs\"");

    // Live voltage-skew with --apply
    out = runCmd(st, {
        "r9-intel-xoc-pm", "hedt-tools", "--op", "voltage-skew",
        "--cpus", "0,1", "--fused-vids", "1000,1200",
        "--target-mv", "1250", "--skew-mode", "normal", "--apply"
    }, 0);
    assertHas(out, "\"applied\":true");
    assertHas(out, "\"dialog_title\":\"Status\"");

    // Live ratio-skew with --apply (verifies Q15 fix & D08-BUG-1 0x80000014/15 bit 3!)
    st.ocmbByCmd[0x80000014u] = OcmbMockReply(0u, 0u, 0x00000001u, false);
    st.ocmbWrites.clear();
    out = runCmd(st, {
        "r9-intel-xoc-pm", "hedt-tools", "--op", "ratio-skew",
        "--cpus", "0,1,2,3", "--fused-vids", "1000,1050,1150,1200",
        "--base-ratio", "50", "--pct-worst", "25", "--apply"
    }, 0);
    assertHas(out, "\"applied\":true");
    assertHas(out, "\"best_core_count\":3");
    assertHas(out, "\"per_core_ratios\":[50,50,50,49]");
    assertHas(out, "\"max_ratio_pc_writes\":[50,50,50,49]");
    bool sawHedtOverride15 = false;
    for (std::size_t i = 0; i < st.ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(st.ocmbWrites[i].second >> 32);
        const std::uint32_t eax = static_cast<std::uint32_t>(st.ocmbWrites[i].second & 0xffffffffu);
        if (cmd == 0x80000015u && eax == 0x00000009u) sawHedtOverride15 = true;
        assert(cmd != 0x80000019u);
    }
    assert(sawHedtOverride15);
    assert(encodeOcmbVid(1200) == 1228u);
    assert(encodeOcmbVid(1620) == 1658u);
    assert(decodeOcmbVid(1000u) == 976);
}

void testR10Wave2CliRegressions() {
    MockDeviceState st;

    // 1. R10-D0708-17: CliMemCfgSeam uses OCMB 0x8000002b (8x per CCD, commit bit 28 on slot 7)
    //    and RMW MSR 0x620 on per-CCD representative CPU preserving upper 48 bits!
    st.ocmbByCmd[0x80000026u | (20u << 13)] = OcmbMockReply(0u, 0u, 6u, false);
    st.ocmbByCmd[0x80000026u | (21u << 13)] = OcmbMockReply(0u, 0u, 6u, false);
    const std::uint64_t u620Ccd0 = 0x1122334455660000ULL;
    const std::uint64_t u620Ccd1 = 0x9988776655440000ULL;
    st.setMsr(0u, kMsrUncoreRatioLimit, u620Ccd0 | 0x2828ULL);
    st.setMsr(3u, kMsrUncoreRatioLimit, u620Ccd1 | 0x2828ULL);

    st.ocmbWrites.clear();
    std::string out = runCmd(st, {
        "r9-intel-xoc-pm", "nvl-xoc", "--op", "step-p",
        "--cpus", "0,3", "--ecpus", "3", "--phys-id-base", "20",
        "--p-ratio", "54", "--step", "1", "--ccd-count", "2", "--apply"
    }, 0);
    assertHas(out, "\"applied\":true");
    unsigned trl2bCcd0 = 0u;
    unsigned trl2bCcd1 = 0u;
    bool sawCommit0 = false;
    bool sawCommit1 = false;
    for (std::size_t i = 0; i < st.ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(st.ocmbWrites[i].second >> 32);
        if ((cmd & 0xffu) == 0x2bu) {
            if ((cmd & (1u << 21)) == 0u) {
                ++trl2bCcd0;
                if ((cmd & (1u << 28)) != 0u) sawCommit0 = true;
            } else {
                ++trl2bCcd1;
                if ((cmd & (1u << 28)) != 0u) sawCommit1 = true;
            }
        }
    }
    assert(trl2bCcd0 == 8u && trl2bCcd1 == 8u && sawCommit0 && sawCommit1);

    st.ocmbWrites.clear();
    out = runCmd(st, {
        "r9-intel-xoc-pm", "nvl-xoc", "--op", "step-ring",
        "--cpus", "0,3", "--phys-id-base", "20",
        "--ring-ratio", "40", "--delta", "2", "--ccd-count", "2", "--apply"
    }, 0);
    assertHas(out, "\"label_14_text\":\"42\"");
    assert(st.getMsr(0u, kMsrUncoreRatioLimit) == (u620Ccd0 | (42ULL << 8) | 42ULL));
    assert(st.getMsr(3u, kMsrUncoreRatioLimit) == (u620Ccd1 | (42ULL << 8) | 42ULL));
    bool sawRingTile20 = false;
    bool sawRingTile21 = false;
    for (std::size_t i = 0; i < st.ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(st.ocmbWrites[i].second >> 32);
        if (cmd == (0x80000211u | (20u << 13))) sawRingTile20 = true;
        if (cmd == (0x80000211u | (21u << 13))) sawRingTile21 = true;
    }
    assert(sawRingTile20 && sawRingTile21);

    // 2. R10-D0708-13 & R10-D0708-14: ADL & ARL load-profile --apply write HW ratios & float .sav lines
    TempFileGuard adlProf("adl_r10.sav", "1380\n1120\n1190\n1210\n57\n45\n47\n");
    st.setMsr(0u, kMsrUncoreRatioLimit, u620Ccd0 | 0x2020ULL);
    out = runCmd(st, {"r9-intel-xoc-pm", "adl-xoc", "--op", "load-profile", "--profile", adlProf.path(), "--apply"}, 0);
    assertHas(out, "\"applied\":true");
    assert(st.getMsr(0u, kMsrTurboRatioLimit) == fillEightBytes(57u));
    assert(st.getMsr(0u, kMsrAtomTurboLimit) == fillEightBytes(45u));
    assert(st.getMsr(0u, kMsrUncoreRatioLimit) == (u620Ccd0 | (47ULL << 8) | 47ULL));

    TempFileGuard arlProf("arl_r10.sav", "1340.0\n1310.0\n1170.0\n1210.0\n1820.0\n55.33\n44.50\n41.0\n");
    st.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0xcfu))] = 0x0800u;
    st.ocmbByCmd[0x80000014u] = OcmbMockReply(0u, 0u, 0x00000001u, false);
    st.ocmbByCmd[0x80000026u] = OcmbMockReply(0u, 0u, 6u, false);
    st.setMsr(0u, kMsrUncoreRatioLimit, u620Ccd0 | 0x2020ULL);
    st.ocmbWrites.clear();
    out = runCmd(st, {
        "r9-intel-xoc-pm", "arl-xoc", "--op", "load-profile", "--profile", arlProf.path(),
        "--cpus", "0,1", "--ecpus", "1", "--apply"
    }, 0);
    assertHas(out, "\"applied\":true");
    assert(st.getMsr(0u, kMsrTurboRatioLimit) == fillEightBytes(56u));
    assert(st.getMsr(0u, kMsrAtomTurboLimit) == fillEightBytes(45u));
    assert(st.getMsr(0u, kMsrUncoreRatioLimit) == (u620Ccd0 | (41ULL << 8) | 41ULL));

    // 3. R10-D0708-15: GNR apply-r23 preserves MSR 0x774 [63:16] & writes multi-CPU MSR 0x199
    const std::uint64_t hwpUpper = 0xabcdef0180000000ULL;
    st.setMsr(0u, kMsrHwpRequest, hwpUpper | 0x3020ULL);
    st.setMsr(1u, kMsrHwpRequest, hwpUpper | 0x3020ULL);
    out = runCmd(st, {
        "r9-intel-xoc-pm", "gnr-xoc", "--op", "apply-r23",
        "--cpus", "0,1", "--fused-ratio", "48", "--fused-vids", "1020,1080",
        "--max-voltage-mv", "1250", "--min-freq-mhz", "5200", "--max-freq-mhz", "5600", "--apply"
    }, 0);
    assertHas(out, "\"xoc_set_emitted\":true");
    assert((st.getMsr(0u, kMsrHwpRequest) & ~0xffffULL) == hwpUpper);
    assert((st.getMsr(1u, kMsrHwpRequest) & ~0xffffULL) == hwpUpper);
    assert(st.getMsr(0u, kMsrPerfCtl) != 0ULL && st.getMsr(0u, kMsrPerfCtl) == st.getMsr(1u, kMsrPerfCtl));
}

void testAmdHostIntelOnlyGuardsAndArcExempt() {
    MockDeviceState st;
    st.setAmdCpuid();
    st.setMsr(0u, kMsrSpecCtrl, 0x55ULL); // Canary: AMD IA32_SPEC_CTRL MUST NEVER be touched!
    st.setMsr(1u, kMsrSpecCtrl, 0x55ULL);

    // 1. Offline capture & --apply gates STILL run BEFORE hw.acquire() on AMD!
    TempFileGuard capHgs("amd_hgs.json",
                         "{\"schema\":1,\"board\":\"global\",\"action\":\"intel_hgs\","
                         "\"pci_vendor\":32902,\"inputs\":{\"row\":2,\"class\":1}}");
    std::string out = runCmd(st, {"r9-intel-xoc-pm", "hgs", "--capture", capHgs.path()}, 0);
    assert(st.openCount == 0u && st.hwOpCount == 0u);
    assertHas(out, "\"offline\":true");

    out = runCmd(st, {"r9-intel-xoc-pm", "perfbias", "--family", "intel", "--op", "apply"}, 2);
    assertHas(out, "--apply");
    assert(st.openCount == 0u && st.hwOpCount == 0u);

    out = runCmd(st, {"r9-intel-xoc-pm", "hedt-tools", "--op", "report"}, 0);
    assert(st.openCount == 0u && st.hwOpCount == 0u);

    // 2. ALL 11 Intel-only live subcommands refuse cleanly with -ENODEV (-19) and ZERO HW ops!
    const std::vector<std::vector<std::string> > amdRefusedCmds = {
        // P0 perfbias (MSR 0x48 IA32_SPEC_CTRL cross-vendor hazard!)
        {"r9-intel-xoc-pm", "perfbias", "--family", "intel", "--op", "read"},
        {"r9-intel-xoc-pm", "perfbias", "--family", "intel", "--op", "apply", "--enable", "true", "--cpus", "0,1", "--apply"},
        {"r9-intel-xoc-pm", "perfbias", "--family", "arl", "--op", "read"},
        {"r9-intel-xoc-pm", "perfbias", "--family", "arl", "--op", "apply", "--preset", "gb", "--apply"},
        {"r9-intel-xoc-pm", "perfbias", "--family", "gnr-sp", "--op", "read"},
        {"r9-intel-xoc-pm", "perfbias", "--family", "gnr-sp", "--op", "apply", "--preset", "gb", "--apply"},
        // hgs (host-210 -EIO -> clean -ENODEV)
        {"r9-intel-xoc-pm", "hgs", "--op", "probe"},
        {"r9-intel-xoc-pm", "hgs", "--op", "read", "--row", "0", "--class", "0"},
        {"r9-intel-xoc-pm", "hgs", "--op", "write", "--row", "0", "--class", "0", "--perf", "10", "--apply"},
        // perf-metrics
        {"r9-intel-xoc-pm", "perf-metrics", "--op", "status"},
        {"r9-intel-xoc-pm", "perf-metrics", "--op", "sample", "--cpus", "0,1"},
        {"r9-intel-xoc-pm", "perf-metrics", "--op", "enable", "--cpus", "0,1", "--apply"},
        {"r9-intel-xoc-pm", "perf-metrics", "--op", "disable", "--cpus", "0,1", "--apply"},
        // adl-xoc / arl-xoc / gnr-xoc / nvl-xoc
        {"r9-intel-xoc-pm", "adl-xoc", "--op", "read"},
        {"r9-intel-xoc-pm", "adl-xoc", "--op", "apply-voltages", "--vcore-mv", "1350", "--apply"},
        {"r9-intel-xoc-pm", "adl-xoc", "--op", "step-p", "--delta", "1", "--apply"},
        {"r9-intel-xoc-pm", "arl-xoc", "--op", "read"},
        {"r9-intel-xoc-pm", "arl-xoc", "--op", "init", "--apply"},
        {"r9-intel-xoc-pm", "arl-xoc", "--op", "apply-voltages", "--ecore-mv", "1150", "--apply"},
        {"r9-intel-xoc-pm", "gnr-xoc", "--op", "read"},
        {"r9-intel-xoc-pm", "gnr-xoc", "--op", "apply-voltages", "--vcore-mv", "1300", "--apply"},
        {"r9-intel-xoc-pm", "gnr-xoc", "--op", "apply-r23", "--cpus", "0,1", "--apply"},
        {"r9-intel-xoc-pm", "nvl-xoc", "--op", "read"},
        {"r9-intel-xoc-pm", "nvl-xoc", "--op", "init", "--apply"},
        {"r9-intel-xoc-pm", "nvl-xoc", "--op", "apply-voltages", "--vcore-mv", "1350", "--apply"},
        // pm0 / pm2 / pm3
        {"r9-intel-xoc-pm", "pm0", "--cpus", "0,1"},
        {"r9-intel-xoc-pm", "pm2", "--cpus", "0,1"},
        {"r9-intel-xoc-pm", "pm3", "--cpus", "0,1"},
        // hedt-tools live ops
        {"r9-intel-xoc-pm", "hedt-tools", "--op", "voltage-skew", "--target-mv", "1200", "--apply"},
        {"r9-intel-xoc-pm", "hedt-tools", "--op", "ratio-skew", "--base-ratio", "50", "--apply"},
        {"r9-intel-xoc-pm", "hedt-tools", "--op", "freq-valid", "--apply"}
    };

    for (std::size_t i = 0; i < amdRefusedCmds.size(); ++i) {
        out = runCmd(st, amdRefusedCmds[i], 3);
        assertHas(out, "\"ok\":false");
        assertHas(out, "\"error\":-19");
        assertHas(out, "AuthenticAMD");
        assertHas(out, "\"hardware_accessed\":false");
    }

    // 3. hedt-tools launch-audit auto-detects AMD from CPUID when --is-amd is omitted!
    out = runCmd(st, {"r9-intel-xoc-pm", "hedt-tools", "--op", "launch-audit", "--action", "HGS"}, 3);
    assertHas(out, "\"error\":-19");
    assertHas(out, "\"allowed\":false");
    assertHas(out, "\"non_intel_auto_detected\":true");
    assertHas(out, "AuthenticAMD");

    out = runCmd(st, {"r9-intel-xoc-pm", "hedt-tools", "--op", "launch-audit", "--action", "Perf_Metrics"}, 3);
    assertHas(out, "\"error\":-19");
    assertHas(out, "\"allowed\":false");
    assertHas(out, "\"non_intel_auto_detected\":true");

    // ZERO MSR/MMIO/PCI/EC/SMBus/VRM operations executed across ALL AMD refusals!
    assert(st.hwOpCount == 0u);
    assert(st.msrWrites.empty());
    assert(st.ocmbWrites.empty());
    assert(st.ocmbReadCount == 0u);
    assert(st.ecStopCount == 0u && st.ecStartCount == 0u);
    assert(st.smbusByteWrites.empty() && st.smbusWordWrites.empty());
    assert(st.getMsr(0u, kMsrSpecCtrl) == 0x55ULL);
    assert(st.getMsr(1u, kMsrSpecCtrl) == 0x55ULL);

    // 4. arc-oc MUST stay 100% EXEMPT on AMD hosts (discrete Intel Arc GPUs run on AMD hosts!)
    {
        const unsigned opensBefore = st.openCount;
        std::ostringstream oss;
        const int rc = runR9D08Command({"r9-intel-xoc-pm", "arc-oc", "--op", "status"}, oss, makeFactory(st));
        assert(rc == 0 || rc == 3);
        const std::string arcOut = oss.str();
        assert(arcOut.find("Intel-only command refused") == std::string::npos);
        assertHas(arcOut, "\"fatal_exit_requested\":false");
        assert(st.openCount == opensBefore);
        assert(st.hwOpCount == 0u);
    }

    // 5. Positive GenuineIntel CPUID check confirms Intel hosts proceed normally
    {
        MockDeviceState intelSt;
        intelSt.setIntelCpuid();
        intelSt.setMsr(0u, kMsrSpecCtrl, 0x02ULL);
        intelSt.ocmbByCmd[0x80000026u] = OcmbMockReply(0u, 0u, 0u, false);
        out = runCmd(intelSt, {"r9-intel-xoc-pm", "hgs", "--op", "probe"}, 0);
        assertHas(out, "\"supported\":true");
        out = runCmd(intelSt, {"r9-intel-xoc-pm", "perfbias", "--family", "intel", "--op", "read"}, 0);
        assertHas(out, "\"enabled\":true");
        assert(intelSt.hwOpCount > 0u);
    }
}

double extractJsonNumber(const std::string &json, const std::string &key) {
    const std::string needle = "\"" + key + "\":";
    const std::size_t pos = json.find(needle);
    if (pos == std::string::npos) {
        std::cerr << "Missing JSON numeric key: " << key << "\nIn:\n" << json << "\n";
        assert(false);
    }
    const char *start = json.c_str() + pos + needle.size();
    char *end = nullptr;
    const double val = std::strtod(start, &end);
    assert(end != start);
    return val;
}

void testR16Pm0LiveRaplGenGuardsAndEnsureMbSmb() {
    // 1. Live RAPL pm0: --interval-ms validation, real delta/dtSec, MSR 0x606 ESU, cli_override, default_2e-14
    {
        MockDeviceState st;
        st.setIntelCpuidLeaf1(0x000806F8u); // SPR-WS 06_8F
        st.setMsr(0u, kMsrUcodeRev, 0x000002B0ULL << 32);
        st.setMsr(0u, kMsrRaplPowerUnit, 0x00000000000a0e03ULL); // ESU=14 -> 2^-14 J
        st.setMsr(0u, kMsrPkgEnergyStatus, 0x10000000ULL);
        st.setMsr(0u, kMsrPerfStatus, (10240ULL << 32) | (48ULL << 8));
        st.setMsr(1u, kMsrPerfStatus, (10240ULL << 32) | (48ULL << 8));
        st.setMsr(0u, kMsrThermStatus, 35ULL << 16);
        st.setMsr(1u, kMsrThermStatus, 35ULL << 16);
        st.pm0EnergyStepPerRead = 327680ULL; // 20.0 J at 2^-14 J/LSB

        // Invalid --interval-ms rejected BEFORE acquiring hardware
        std::string out = runCmd(st, {"r9-intel-xoc-pm", "pm0", "--interval-ms", "5001"}, 2);
        assert(st.openCount == 0u);

        // Real 50 ms RAPL window on default --ticks 1!
        out = runCmd(st, {"r9-intel-xoc-pm", "pm0", "--cpus", "0,1", "--interval-ms", "50"}, 0);
        assertHas(out, "\"sample_interval_ms\":50");
        assertHas(out, "\"energy_unit_source\":\"msr_0x606\"");
        assertHas(out, "\"rapl_esu\":14");
        assertHas(out, "\"energy_delta_raw\":327680");
        const double dtMs = extractJsonNumber(out, "measured_dt_ms");
        const double powerW = extractJsonNumber(out, "package_power_w");
        const double unitJ = extractJsonNumber(out, "energy_unit_joules");
        assert(std::fabs(unitJ - (1.0 / 16384.0)) < 1e-10);
        assert(dtMs >= 35.0 && dtMs <= 500.0);
        assert(powerW >= 40.0 && powerW <= 600.0);
        const double expectedW = (327680.0 / 16384.0) / (dtMs / 1000.0);
        assert(std::fabs(powerW - expectedW) < 0.5);

        // --interval-ms 0 skips delay and still uses MSR 0x606
        st.pm0EnergyStepPerRead = 0ULL;
        out = runCmd(st, {"r9-intel-xoc-pm", "pm0", "--cpus", "0", "--interval-ms", "0"}, 0);
        assertHas(out, "\"sample_interval_ms\":0");
        assertHas(out, "\"energy_unit_source\":\"msr_0x606\"");
        assertHas(out, "\"rapl_esu\":14");

        // Explicit --energy-unit selects cli_override
        out = runCmd(st, {"r9-intel-xoc-pm", "pm0", "--cpus", "0", "--interval-ms", "0", "--energy-unit", "0.0625"}, 0);
        assertHas(out, "\"energy_unit_source\":\"cli_override\"");
        assert(std::fabs(extractJsonNumber(out, "energy_unit_joules") - 0.0625) < 1e-9);

        // Unseeded MSR 0x606 == 0 selects default_2e-14
        st.setMsr(0u, kMsrRaplPowerUnit, 0ULL);
        out = runCmd(st, {"r9-intel-xoc-pm", "pm0", "--cpus", "0", "--interval-ms", "0"}, 0);
        assertHas(out, "\"energy_unit_source\":\"default_2e-14\"");
        assertHas(out, "\"rapl_esu\":0");
    }

    // 2. D08 Intel-gen guards on SPR-WS (06_8F = 0x000806F8)
    {
        MockDeviceState spr;
        spr.setIntelCpuidLeaf1(0x000806F8u);
        spr.setMsr(0u, kMsrSpecCtrl, 0x02ULL);
        spr.setMsr(0u, kMsrPrefetchCtrl, 0x100ULL);
        spr.setMsr(0u, kMsrCorePllRatioVolt, (500ULL << 16) | 330ULL); // Canary: MUST NOT be read!
        spr.setMsr(0u, kMsrPerfStatus, (10240ULL << 32) | (52ULL << 8));
        spr.setMsr(0u, kMsrThermStatus, 35ULL << 16);
        spr.ocmbByCmd[0x8000001cu] = OcmbMockReply(0u, 0u, 0x11223344u, false);

        const std::vector<std::vector<std::string> > sprRefusedCmds = {
            {"r9-intel-xoc-pm", "adl-xoc", "--op", "read"},
            {"r9-intel-xoc-pm", "adl-xoc", "--op", "step-e", "--delta", "1", "--apply"},
            {"r9-intel-xoc-pm", "adl-xoc", "--op", "apply-voltages", "--vcore-mv", "1300", "--apply"},
            {"r9-intel-xoc-pm", "arl-xoc", "--op", "read"},
            {"r9-intel-xoc-pm", "arl-xoc", "--op", "init", "--apply"},
            {"r9-intel-xoc-pm", "arl-xoc", "--op", "apply-voltages", "--vcore-mv", "1300", "--apply"},
            {"r9-intel-xoc-pm", "gnr-xoc", "--op", "read"},
            {"r9-intel-xoc-pm", "gnr-xoc", "--op", "init", "--apply"},
            {"r9-intel-xoc-pm", "gnr-xoc", "--op", "apply-r23", "--cpus", "0", "--apply"},
            {"r9-intel-xoc-pm", "nvl-xoc", "--op", "read"},
            {"r9-intel-xoc-pm", "nvl-xoc", "--op", "init", "--apply"},
            {"r9-intel-xoc-pm", "nvl-xoc", "--op", "apply-voltages", "--vcore-mv", "1350", "--apply"},
            {"r9-intel-xoc-pm", "perfbias", "--family", "gnr-sp", "--op", "read"},
            {"r9-intel-xoc-pm", "perfbias", "--family", "gnr-sp", "--op", "apply", "--preset", "gb", "--apply"}
        };
        for (std::size_t i = 0; i < sprRefusedCmds.size(); ++i) {
            const std::string out = runCmd(spr, sprRefusedCmds[i], 3);
            assertHas(out, "\"ok\":false");
            assertHas(out, "\"error\":-19");
            assertHas(out, "\"hardware_accessed\":false");
            assertHas(out, "Intel 06_8Fh (SPR)");
        }
        assert(spr.hwOpCount == 0u);
        assert(spr.msrWrites.empty());
        assert(spr.ocmbWrites.empty());
        assert(spr.ecStopCount == 0u && spr.ecStartCount == 0u);

        // Exempt offline & SPR-compatible commands still SUCCEED on SPR-WS!
        const unsigned opensBeforeOffline = spr.openCount;
        TempFileGuard profAdl("spr_adl.sav", "1300\n1100\n1150\n1180\n52\n42\n44\n");
        std::string out = runCmd(spr, {"r9-intel-xoc-pm", "adl-xoc", "--op", "load-profile", "--profile", profAdl.path()}, 0);
        assertHas(out, "\"offline\":true");
        out = runCmd(spr, {"r9-intel-xoc-pm", "gnr-xoc", "--op", "predict-r23", "--freq-mhz", "5500"}, 0);
        assertHas(out, "\"offline\":true");
        assert(spr.openCount == opensBeforeOffline);

        // perfbias --family intel & --family arl stay exempt on SPR-WS!
        out = runCmd(spr, {"r9-intel-xoc-pm", "perfbias", "--family", "intel", "--op", "read"}, 0);
        assertHas(out, "\"enabled\":true");
        out = runCmd(spr, {"r9-intel-xoc-pm", "perfbias", "--family", "arl", "--op", "read"}, 0);
        assertHas(out, "\"presets\"");

        // pm3 falls back cleanly to MSR 0x198 on SPR-WS without ever reading MSR 0x196!
        spr.msrReadRegs.clear();
        out = runCmd(spr, {"r9-intel-xoc-pm", "pm3", "--cpus", "0"}, 0);
        assertHas(out, "\"uses_msr196_fast_path\":false");
        assertHas(out, "\"used_msr196\":false");
        assertHas(out, "\"freq_mhz\":5200");
        for (std::size_t i = 0; i < spr.msrReadRegs.size(); ++i) {
            assert(spr.msrReadRegs[i] != kMsrCorePllRatioVolt);
        }

        // arc-oc stays exempt on SPR-WS
        {
            std::ostringstream oss;
            const int rc = runR9D08Command({"r9-intel-xoc-pm", "arc-oc", "--op", "status"}, oss, makeFactory(spr));
            assert(rc == 0 || rc == 3);
            assert(oss.str().find("unsupported Intel CPU generation") == std::string::npos);
        }
    }

    // 3. Positive matching Intel generation checks (ADL, ARL, GNR, NVL)
    {
        // ADL/RPL (06_B7)
        MockDeviceState adl;
        adl.setIntelCpuidLeaf1(0x000B0671u);
        adl.smbusWords[std::make_pair(static_cast<std::uint8_t>(0x40u), static_cast<std::uint8_t>(0x21u))] = 221u;
        std::string out = runCmd(adl, {"r9-intel-xoc-pm", "adl-xoc", "--op", "read"}, 0);
        assertHas(out, "\"hardware_accessed\":true");
        out = runCmd(adl, {"r9-intel-xoc-pm", "arl-xoc", "--op", "read"}, 3);
        assertHas(out, "\"error\":-19");

        // ARL (06_C6)
        MockDeviceState arl;
        arl.setIntelCpuidLeaf1(0x000C0662u);
        out = runCmd(arl, {"r9-intel-xoc-pm", "arl-xoc", "--op", "read"}, 0);
        assertHas(out, "\"hardware_accessed\":true");
        out = runCmd(arl, {"r9-intel-xoc-pm", "gnr-xoc", "--op", "read"}, 3);
        assertHas(out, "\"error\":-19");

        // GNR (06_AD)
        MockDeviceState gnr;
        gnr.setIntelCpuidLeaf1(0x000A06D1u);
        out = runCmd(gnr, {"r9-intel-xoc-pm", "gnr-xoc", "--op", "read"}, 0);
        assertHas(out, "\"hardware_accessed\":true");
        out = runCmd(gnr, {"r9-intel-xoc-pm", "perfbias", "--family", "gnr-sp", "--op", "read"}, 0);
        assertHas(out, "\"preset_msr_table\"");
        out = runCmd(gnr, {"r9-intel-xoc-pm", "nvl-xoc", "--op", "read"}, 3);
        assertHas(out, "\"error\":-19");

        // NVL (06_D7)
        MockDeviceState nvl;
        nvl.setIntelCpuidLeaf1(0x000D0670u);
        nvl.setMsr(0u, kMsrCorePllRatioVolt, (500ULL << 16) | 330ULL);
        out = runCmd(nvl, {"r9-intel-xoc-pm", "nvl-xoc", "--op", "read"}, 0);
        assertHas(out, "\"msr196_ok\":true");
        out = runCmd(nvl, {"r9-intel-xoc-pm", "perfbias", "--family", "gnr-sp", "--op", "read"}, 3);
        assertHas(out, "\"error\":-19");
    }

    // 4. ensureMbSmb(bundle) wired into makeCliVrmController (--vrm-bus mb-smb)
    {
        MockDeviceState mb;
        mb.setIntelCpuidLeaf1(0x000B0671u); // ADL host
        // Mock Intel PCH SMBus PCI 00:1f.4 (8086:7aa3, class 0x0c05, IOEN+MEMEN, BAR4=0x0781 -> 0x0780)
        mb.setPciDword(0u, 0x1fu, 4u, 0x00u, 0x7aa38086u);
        mb.setPciDword(0u, 0x1fu, 4u, 0x04u, 0x00000003u);
        mb.setPciDword(0u, 0x1fu, 4u, 0x08u, 0x0c050000u);
        mb.setPciDword(0u, 0x1fu, 4u, 0x20u, 0x00000781u);

        // Determine expected base from R8MbSmbTransport::discover() so this works both before
        // and after peer BAR4 discovery lands in r8_bus_vrm.cpp (and proves ensureMbSmb ran!).
        R9LiveTransportBundle probeBundle;
        R9CliLazyHardware probeHw(makeFactory(mb));
        assert(probeHw.acquire(probeBundle, nullptr) == 0);
        R8MbSmbConfig discCfg;
        assert(R8MbSmbTransport::discover(*probeBundle.lowLevel, false, false, discCfg) == 0);
        mb.pciReadCount = 0u;
        mb.mbSmbIoPortsHit.clear();

        const std::string out = runCmd(mb, {
            "r9-intel-xoc-pm", "adl-xoc", "--op", "read",
            "--vrm-bus", "mb-smb", "--vrm-family", "3701", "--vrm2940-family", "3701"
        }, 0);
        assertHas(out, "\"hardware_accessed\":true");
        assert(!mb.mbSmbIoPortsHit.empty());
        for (std::size_t i = 0; i < mb.mbSmbIoPortsHit.size(); ++i) {
            const std::uint16_t base = static_cast<std::uint16_t>(mb.mbSmbIoPortsHit[i] & 0xfff0u);
            assert(base == discCfg.ioBase);
        }
        if (discCfg.ioBase == 0x0780u) {
            assert(mb.pciReadCount > 0u);
        }
    }
}

} // namespace

int main() {
    testApiAndCatalogParity();
    testAdlXoc();
    testArlXoc();
    testGnrXoc();
    testNvlXoc();
    testPm0Pm2Pm3();
    testPerfBias();
    testArcOc();
    testHgsAndPerfMetrics();
    testHedtTools();
    testR10Wave2CliRegressions();
    testAmdHostIntelOnlyGuardsAndArcExempt();
    testR16Pm0LiveRaplGenGuardsAndEnsureMbSmb();
    std::cout << "r9_d08_cli_test: ALL PASS (12/12 subcommands, live + offline captures + --apply gates + R10-Wave2 + R15 AMD guards + R16 RAPL/GenGuards/ensureMbSmb verified)\n";
    return 0;
}
