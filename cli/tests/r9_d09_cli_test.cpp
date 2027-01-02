// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d09_cmd.h"
#include "r9_cli_common.h"

#include "core/bounded_json.h"
#include "core/hardware.h"
#include "core/r84_s05_octvb_vf.h"
#include "core/r9_parity_catalog.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
using octool::core::capture_json::Json;
using octool::core::capture_json::Parser;

namespace {

// ---------------------------------------------------------------------------
// Portable RAII Temporary Capture File (honors TMPDIR/TEMP/TMP -> zero C: writes)
// ---------------------------------------------------------------------------
class TempCaptureFile {
public:
    explicit TempCaptureFile(const std::string &content) {
        static unsigned counter = 0u;
        ++counter;
        const char *dir = std::getenv("TMPDIR");
        if (!dir || !dir[0]) dir = std::getenv("TEMP");
        if (!dir || !dir[0]) dir = std::getenv("TMP");
        if (!dir || !dir[0]) dir = "/tmp";
        const long long tick = static_cast<long long>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        std::ostringstream oss;
        oss << dir << "/octool_r9_d09_test_" << tick << "_" << counter << ".json";
        path_ = oss.str();
        std::ofstream out(path_.c_str(), std::ios::binary);
        assert(static_cast<bool>(out));
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.close();
        assert(static_cast<bool>(out));
    }

    ~TempCaptureFile() {
        if (!path_.empty()) {
            (void)std::remove(path_.c_str());
        }
    }

    const std::string &path() const { return path_; }

private:
    std::string path_;
};

// ---------------------------------------------------------------------------
// High-Fidelity Stateful Intel S05 Mock HardwareBackend
// ---------------------------------------------------------------------------
class MockD09Hardware final : public HardwareBackend {
public:
    bool octvbSupported = true;
    bool mockIsArl = false;
    std::uint32_t ocmbMisc18 = 0u;
    std::uint32_t ocmbPerCore14 = 0u;
    std::uint32_t ocmbBclkKhz = 100250u;
    std::uint32_t lastOcmbDataLo = 0u;
    std::uint8_t lastOcmbStatus = 0u;

    std::map<std::uint32_t, std::uint32_t> legacyOctvb;
    std::map<std::uint32_t, std::uint32_t> arlOctvb;
    std::map<std::uint32_t, std::uint32_t> nvlTrlOctvb;
    std::map<std::uint32_t, std::uint32_t> nvlPcOctvb;

    std::map<std::uint32_t, std::uint32_t> legacyVfPoints;
    std::map<std::uint32_t, std::uint32_t> nvlVfPoints;
    std::map<std::uint32_t, std::uint32_t> nvlTurboLimits;
    std::map<std::pair<unsigned, std::uint32_t>, std::uint32_t> perCoreRatioLimits;

    std::map<std::uint32_t, std::uint32_t> pcodeData;
    std::uint32_t lastPcodeCmd = 0u;

    std::map<std::pair<unsigned, std::uint32_t>, std::uint64_t> msrs;
    std::map<std::uint64_t, std::uint64_t> mmio;
    std::map<std::uint16_t, std::uint32_t> pciHost;

    std::map<int, std::uint64_t> perfStatusByRatio;
    std::map<int, std::uint64_t> pll196ByRatio;
    std::map<int, std::uint64_t> ring621ByRatio;
    int lastWrittenRatio = 0;
    int lastWrittenRingRatio = 0;

    std::size_t writeCount = 0u;
    std::size_t totalHwOps = 0u;
    std::size_t pciOpCount = 0u;
    std::size_t msrOpCount = 0u;
    std::size_t mmioOpCount = 0u;
    std::size_t cpuidCount = 0u;
    std::size_t nvlTurboSetCount = 0u;
    std::size_t nvlTurboCommitSeen = 0u;
    CpuIdReply cpuidLeaf0;
    CpuIdReply cpuidLeaf1;
    std::uint32_t ocmbCaps01 = 0u;
    std::uint8_t ocmbCaps01Status = 0u;
    std::uint8_t legacyVfMissStatus = 1u;

    void setAuthenticAmd() {
        cpuidLeaf0 = CpuIdReply();
        cpuidLeaf0.words[0] = 0x00000010u;
        cpuidLeaf0.words[1] = 0x68747541u; // "Auth"
        cpuidLeaf0.words[2] = 0x444d4163u; // "cAMD"
        cpuidLeaf0.words[3] = 0x69746e65u; // "enti"
    }

    void setGenuineIntel() {
        cpuidLeaf0 = CpuIdReply();
        cpuidLeaf0.words[0] = 0x00000020u;
        cpuidLeaf0.words[1] = 0x756e6547u; // "Genu"
        cpuidLeaf0.words[2] = 0x6c65746eu; // "ntel"
        cpuidLeaf0.words[3] = 0x49656e69u; // "ineI"
    }

    void setIntelSprWs() {
        setGenuineIntel();
        cpuidLeaf1 = CpuIdReply();
        cpuidLeaf1.words[0] = 0x000806F8u; // Family 6 Model 0x8F Stepping 8 (SPR-WS)
    }

    Backend backend(Space) const override { return Backend::Module; }

    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        ++cpuidCount;
        if (leaf == 0u) return cpuidLeaf0;
        if (leaf == 1u) return cpuidLeaf1;
        return CpuIdReply();
    }

    Reply execute(const Request &req) override {
        Reply rep;
        ++totalHwOps;
        if (req.write) ++writeCount;

        if (req.space == Space::Pci) {
            ++pciOpCount;
            const std::uint16_t off = static_cast<std::uint16_t>(req.address & 0xffffu);
            if (req.write) {
                pciHost[off] = static_cast<std::uint32_t>(req.value & 0xffffffffu);
            } else {
                const auto it = pciHost.find(off);
                rep.value = (it == pciHost.end()) ? 0u : it->second;
            }
            return rep;
        }

        if (req.space == Space::Memory) {
            ++mmioOpCount;
            if (req.write) {
                mmio[req.address] = req.value;
            } else {
                const auto it = mmio.find(req.address);
                rep.value = (it == mmio.end()) ? 0u : it->second;
            }
            return rep;
        }

        if (req.space == Space::Msr) {
            ++msrOpCount;
            const std::uint32_t reg = static_cast<std::uint32_t>(req.address & 0xffffffffu);
            if (req.write) {
                if (reg == 0x150u) {
                    handleOcmbWrite(req.cpu,
                                    static_cast<std::uint32_t>((req.value >> 32) & 0xffffffffu),
                                    static_cast<std::uint32_t>(req.value & 0xffffffffu));
                    return rep;
                }
                if (reg == 0x607u) {
                    lastPcodeCmd = static_cast<std::uint32_t>(req.value & 0xffffffffu);
                    return rep;
                }
                if (reg == 0x199u) {
                    lastWrittenRatio = static_cast<int>((req.value >> 8) & 0xffu);
                }
                if (reg == 0x620u) {
                    lastWrittenRingRatio = static_cast<int>(req.value & 0x7fu);
                }
                msrs[std::make_pair(req.cpu, reg)] = req.value;
                return rep;
            }

            // MSR read
            if (reg == 0x150u) {
                rep.value = (static_cast<std::uint64_t>(lastOcmbStatus) << 32) |
                            static_cast<std::uint64_t>(lastOcmbDataLo);
                return rep;
            }
            if (reg == 0x608u) {
                const auto it = pcodeData.find(lastPcodeCmd);
                rep.value = (it == pcodeData.end()) ? 0u : it->second;
                return rep;
            }
            if (reg == 0x198u && perfStatusByRatio.count(lastWrittenRatio) != 0u) {
                rep.value = perfStatusByRatio[lastWrittenRatio];
                return rep;
            }
            if (reg == 0x196u && pll196ByRatio.count(lastWrittenRatio) != 0u) {
                rep.value = pll196ByRatio[lastWrittenRatio];
                return rep;
            }
            if (reg == 0x621u && ring621ByRatio.count(lastWrittenRingRatio) != 0u) {
                rep.value = ring621ByRatio[lastWrittenRingRatio];
                return rep;
            }
            auto it = msrs.find(std::make_pair(req.cpu, reg));
            if (it == msrs.end() && req.cpu != 0u) {
                it = msrs.find(std::make_pair(0u, reg));
            }
            rep.value = (it == msrs.end()) ? 0u : it->second;
            return rep;
        }

        rep.error = -EOPNOTSUPP;
        return rep;
    }

private:
    void handleOcmbWrite(unsigned cpu, std::uint32_t cmdHi, std::uint32_t dataLo) {
        lastOcmbDataLo = 0u;
        lastOcmbStatus = 0u;
        const std::uint8_t op = static_cast<std::uint8_t>(cmdHi & 0xffu);

        if (op == 0x01u) {
            lastOcmbStatus = ocmbCaps01Status;
            lastOcmbDataLo = ocmbCaps01;
            return;
        }
        if (op == 0x05u) {
            lastOcmbDataLo = ocmbBclkKhz;
            return;
        }
        if (op == 0x14u) {
            lastOcmbDataLo = ocmbPerCore14;
            return;
        }
        if (op == 0x15u) {
            ocmbPerCore14 = dataLo;
            lastOcmbDataLo = dataLo;
            return;
        }
        if (op == 0x18u) {
            lastOcmbDataLo = ocmbMisc18;
            return;
        }
        if (op == 0x19u) {
            ocmbMisc18 = dataLo;
            lastOcmbDataLo = dataLo;
            return;
        }
        if (op == 0x2au) {
            const std::uint32_t isEcore = (cmdHi >> 26) & 1u;
            const std::uint32_t cu = (cmdHi >> 21) & 0x7u;
            const std::uint32_t slot = (cmdHi >> 8) & 0x1fu;
            const auto it = nvlTurboLimits.find((isEcore << 16) | (cu << 8) | slot);
            lastOcmbDataLo = (it == nvlTurboLimits.end()) ? 0u : it->second;
            return;
        }
        if (op == 0x2bu) {
            ++nvlTurboSetCount;
            if ((cmdHi & (1u << 28)) != 0u) ++nvlTurboCommitSeen;
            const std::uint32_t isEcore = (cmdHi >> 26) & 1u;
            const std::uint32_t cu = (cmdHi >> 21) & 0x7u;
            const std::uint32_t slot = (cmdHi >> 8) & 0x1fu;
            nvlTurboLimits[(isEcore << 16) | (cu << 8) | slot] = dataLo;
            lastOcmbDataLo = dataLo;
            return;
        }
        if (op == 0x1cu) {
            const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
            const auto it = perCoreRatioLimits.find(std::make_pair(cpu, cid));
            lastOcmbDataLo = (it == perCoreRatioLimits.end()) ? 0u : it->second;
            return;
        }
        if (op == 0x1du) {
            const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
            perCoreRatioLimits[std::make_pair(cpu, cid)] = dataLo;
            lastOcmbDataLo = dataLo;
            return;
        }
        if (op == 0x24u) {
            if (mockIsArl && ((cmdHi & 0x00001100u) == 0x00000100u || (cmdHi & 0x00001100u) == 0x00001100u)) {
                const std::uint32_t isB = (cmdHi & 0x00001000u) ? 1u : 0u;
                const std::uint32_t id = (cmdHi >> 16) & 0xffu;
                const auto it = arlOctvb.find((1u << 24) | (isB << 16) | id);
                if (it != arlOctvb.end()) { lastOcmbDataLo = it->second; return; }
                if (cmdHi == 0x80000124u && arlOctvb.empty()) {
                    lastOcmbStatus = octvbSupported ? 0u : 1u;
                    return;
                }
                lastOcmbStatus = 1u;
                return;
            }
            if (cmdHi == 0x80000124u) {
                if (!octvbSupported) {
                    lastOcmbStatus = 1u;
                    return;
                }
                const auto it = legacyOctvb.find((0u << 8) | 1u);
                lastOcmbDataLo = (it == legacyOctvb.end()) ? 0u : it->second;
                lastOcmbStatus = 0u;
                return;
            }
            if ((cmdHi & 0x04000000u) != 0u) {
                const std::uint32_t cu = (cmdHi & 0x00200000u) ? 1u : 0u;
                const std::uint32_t isB = (cmdHi & 0x10000000u) ? 1u : 0u;
                const std::uint32_t idx = (cmdHi >> 8) & 0x1fu;
                const auto it = nvlTrlOctvb.find((cu << 16) | (isB << 8) | idx);
                if (it == nvlTrlOctvb.end()) { lastOcmbStatus = 1u; return; }
                lastOcmbDataLo = it->second;
                return;
            }
            if ((cmdHi & 0x10000000u) != 0u || nvlPcOctvb.count((cmdHi >> 13) & 0x1fffu) != 0u) {
                const std::uint32_t isB = (cmdHi & 0x10000000u) ? 1u : 0u;
                const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
                const auto it = nvlPcOctvb.find((isB << 16) | cid);
                if (it != nvlPcOctvb.end()) { lastOcmbDataLo = it->second; return; }
            }
            if (((cmdHi >> 16) & 0xffu) != 0u &&
                ((cmdHi & 0x00001100u) == 0x00000100u || (cmdHi & 0x00001100u) == 0x00001100u)) {
                const std::uint32_t isB = (cmdHi & 0x00001000u) ? 1u : 0u;
                const std::uint32_t id = (cmdHi >> 16) & 0xffu;
                const auto it = arlOctvb.find((1u << 24) | (isB << 16) | id);
                if (it != arlOctvb.end()) { lastOcmbDataLo = it->second; return; }
                if (!arlOctvb.empty()) { lastOcmbStatus = 1u; return; }
            }
            if ((cmdHi & 0x00001000u) != 0u || arlOctvb.count((cmdHi >> 16) & 0xffu) != 0u) {
                const std::uint32_t isB = (cmdHi & 0x00001000u) ? 1u : 0u;
                const std::uint32_t id = (cmdHi >> 16) & 0xffu;
                const auto it = arlOctvb.find((isB << 16) | id);
                if (it != arlOctvb.end()) { lastOcmbDataLo = it->second; return; }
            }
            const std::uint32_t core = (cmdHi >> 16) & 0xffu;
            const std::uint32_t idx = (cmdHi >> 8) & 0xffu;
            const auto it = legacyOctvb.find((core << 8) | idx);
            if (it == legacyOctvb.end()) { lastOcmbStatus = 1u; return; }
            lastOcmbDataLo = it->second;
            return;
        }
        if (op == 0x25u) {
            if (mockIsArl) {
                const std::uint32_t isTrl = (cmdHi & 0x00000100u) ? 1u : 0u;
                const std::uint32_t isB = (cmdHi & 0x00001000u) ? 1u : 0u;
                const std::uint32_t id = (cmdHi >> 16) & 0xffu;
                arlOctvb[(isTrl << 24) | (isB << 16) | id] = dataLo;
                return;
            }
            if ((cmdHi & 0x04000000u) != 0u) {
                const std::uint32_t cu = (cmdHi & 0x00200000u) ? 1u : 0u;
                const std::uint32_t isB = (cmdHi & 0x10000000u) ? 1u : 0u;
                const std::uint32_t idx = (cmdHi >> 8) & 0x1fu;
                nvlTrlOctvb[(cu << 16) | (isB << 8) | idx] = dataLo;
                return;
            }
            if ((cmdHi & 0x10000000u) != 0u ||
                ((cmdHi & 0x03ffe000u) != 0u && (cmdHi & 0x00001f00u) == 0u && !nvlPcOctvb.empty())) {
                const std::uint32_t isB = (cmdHi & 0x10000000u) ? 1u : 0u;
                const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
                nvlPcOctvb[(isB << 16) | cid] = dataLo;
                return;
            }
            if ((cmdHi & 0x00001000u) != 0u ||
                ((cmdHi & 0x00000f00u) == 0x00000100u && ((cmdHi >> 16) & 0xffu) != 0u)) {
                const std::uint32_t isTrl = (cmdHi & 0x00000100u) ? 1u : 0u;
                const std::uint32_t isB = (cmdHi & 0x00001000u) ? 1u : 0u;
                const std::uint32_t id = (cmdHi >> 16) & 0xffu;
                arlOctvb[(isTrl << 24) | (isB << 16) | id] = dataLo;
                return;
            }
            const std::uint32_t core = (cmdHi >> 16) & 0xffu;
            const std::uint32_t idx = (cmdHi >> 8) & 0xffu;
            legacyOctvb[(core << 8) | idx] = dataLo;
            return;
        }
        if (op == 0x10u) {
            const std::uint32_t pt = (cmdHi >> 16) & 0xffu;
            const std::uint32_t dom = (cmdHi >> 8) & 0xffu;
            const auto it = legacyVfPoints.find((cpu << 16) | (dom << 8) | pt);
            if (it == legacyVfPoints.end()) { lastOcmbStatus = legacyVfMissStatus; return; }
            lastOcmbDataLo = it->second;
            return;
        }
        if (op == 0x11u) {
            const std::uint32_t pt = (cmdHi >> 16) & 0xffu;
            const std::uint32_t dom = (cmdHi >> 8) & 0xffu;
            legacyVfPoints[(cpu << 16) | (dom << 8) | pt] = dataLo;
            return;
        }
        if (op == 0x32u) {
            const std::uint32_t pt = (cmdHi >> 27) & 0xfu;
            const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
            const std::uint32_t dom = (cmdHi >> 8) & 0x1fu;
            const auto it = nvlVfPoints.find((cid << 16) | (dom << 8) | pt);
            if (it == nvlVfPoints.end()) { lastOcmbStatus = 1u; return; }
            lastOcmbDataLo = it->second;
            return;
        }
        if (op == 0x33u) {
            const std::uint32_t pt = (cmdHi >> 27) & 0xfu;
            const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
            const std::uint32_t dom = (cmdHi >> 8) & 0x1fu;
            nvlVfPoints[(cid << 16) | (dom << 8) | pt] = dataLo;
            return;
        }
    }
};

class BorrowedBackend final : public HardwareBackend {
public:
    explicit BorrowedBackend(HardwareBackend &dev) : dev_(dev) {}
    Reply execute(const Request &r) override { return dev_.execute(r); }
    CpuIdReply cpuid(unsigned c, std::uint32_t l, std::uint32_t s) override { return dev_.cpuid(c, l, s); }
    Backend backend(Space s) const override { return dev_.backend(s); }
private:
    HardwareBackend &dev_;
};

struct RunOut {
    int code = -1;
    std::string raw;
    Json json;
    unsigned factoryCalls = 0u;
};

RunOut runCmd(MockD09Hardware &hw, const std::vector<std::string> &args) {
    RunOut r;
    std::ostringstream oss;
    const BackendFactory factory = [&hw, &r]() -> std::unique_ptr<HardwareBackend> {
        ++r.factoryCalls;
        return std::unique_ptr<HardwareBackend>(new BorrowedBackend(hw));
    };
    r.code = runR9D09Command(args, oss, factory);
    r.raw = oss.str();
    r.json = Parser(r.raw, 256u * 1024u, 32768u).parse();
    return r;
}

RunOut runCmdNoHw(const std::vector<std::string> &args) {
    RunOut r;
    std::ostringstream oss;
    const BackendFactory factory = [&r]() -> std::unique_ptr<HardwareBackend> {
        ++r.factoryCalls;
        return std::unique_ptr<HardwareBackend>();
    };
    r.code = runR9D09Command(args, oss, factory);
    r.raw = oss.str();
    r.json = Parser(r.raw, 256u * 1024u, 32768u).parse();
    return r;
}

void seedNvlTurboLimits(MockD09Hardware &hw, int cu, int baseP, int baseE) {
    for (std::uint32_t i = 0u; i < 8u; ++i) {
        const std::uint32_t pVal = static_cast<std::uint32_t>(baseP - static_cast<int>(i / 2u)) | ((i + 1u) << 8);
        const std::uint32_t eVal = static_cast<std::uint32_t>(baseE) | ((i + 1u) << 8);
        hw.nvlTurboLimits[(0u << 16) | (static_cast<std::uint32_t>(cu) << 8) | i] = pVal;
        hw.nvlTurboLimits[(1u << 16) | (static_cast<std::uint32_t>(cu) << 8) | i] = eVal;
    }
}

// ---------------------------------------------------------------------------
// Test 1: Parity Catalog Alignment, Help Appendix & Pre-Open Validation
// ---------------------------------------------------------------------------
void testCatalogAndValidation() {
    assert(isR9D09Command("r9-octvb-vf"));
    assert(!isR9D09Command("r9-parity"));
    assert(!isR9D09Command(""));

    const R9ParityEntry *entry = findR9ParityByCliCommand("r9-octvb-vf");
    assert(entry != nullptr);
    assert(entry->domain == "D09");
    assert(entry->safety == R9WriteSafety::ExplicitApplyConfirm);
    assert(entry->cliSubcommands.size() == 9u);

    const std::string help = r9D09HelpAppendix();
    assert(help.find("r9-octvb-vf") != std::string::npos);
    for (std::size_t i = 0; i < entry->cliSubcommands.size(); ++i) {
        assert(help.find(entry->cliSubcommands[i]) != std::string::npos);
    }

    MockD09Hardware hw;
    // Missing subcommand / unknown subcommand / unknown flag / positional -> code 2, 0 hw calls
    const RunOut rEmpty = runCmd(hw, {"r9-octvb-vf"});
    assert(rEmpty.code == 2 && rEmpty.factoryCalls == 0u && rEmpty.json.at("ok").text == "false");

    const RunOut rUnknown = runCmd(hw, {"r9-octvb-vf", "bogus-sub"});
    assert(rUnknown.code == 2 && rUnknown.factoryCalls == 0u);

    const RunOut rBadFlag = runCmd(hw, {"r9-octvb-vf", "octvb-read", "--nope"});
    assert(rBadFlag.code == 2 && rBadFlag.factoryCalls == 0u);

    const RunOut rPos = runCmd(hw, {"r9-octvb-vf", "oc-gate", "extra-pos"});
    assert(rPos.code == 2 && rPos.factoryCalls == 0u);

    const RunOut rBadGen = runCmd(hw, {"r9-octvb-vf", "vf-read", "--gen", "zen5"});
    assert(rBadGen.code == 2 && rBadGen.factoryCalls == 0u);

    // Null hardware backend returns code 3 / -ENODEV
    const RunOut rNoHw = runCmdNoHw({"r9-octvb-vf", "oc-gate", "--gen", "nvl"});
    assert(rNoHw.code == 3 && rNoHw.factoryCalls == 1u);
    assert(rNoHw.json.at("error").text == std::to_string(-ENODEV));
}

// ---------------------------------------------------------------------------
// Test 2: Strict --apply Safety Gate (Zero Hardware Opens Without --apply)
// ---------------------------------------------------------------------------
void testApplyGates() {
    MockD09Hardware hw;

    // 1. octvb-write without --apply
    const RunOut w1 = runCmd(hw, {"r9-octvb-vf", "octvb-write", "--gen", "adl", "--rows", "70:1:85:1"});
    assert(w1.code == 2 && w1.factoryCalls == 0u && hw.writeCount == 0u);
    assert(w1.json.at("error_message").text.find("--apply") != std::string::npos);

    // 2. octvb-boost without --apply
    const RunOut w2 = runCmd(hw, {"r9-octvb-vf", "octvb-boost", "--gen", "adl", "--kind", "plus1"});
    assert(w2.code == 2 && w2.factoryCalls == 0u && hw.writeCount == 0u);
    assert(w2.json.at("error_message").text.find("--apply") != std::string::npos);

    // 3. vf-write without --apply
    const RunOut w3 = runCmd(hw, {"r9-octvb-vf", "vf-write", "--gen", "adl", "--row", "0", "--offset-mv", "-25"});
    assert(w3.code == 2 && w3.factoryCalls == 0u && hw.writeCount == 0u);
    assert(w3.json.at("error_message").text.find("--apply") != std::string::npos);

    // 4. live vf-curve sweep without --apply
    const RunOut w4 = runCmd(hw, {"r9-octvb-vf", "vf-curve", "--gen", "adl", "--ratios", "45,50"});
    assert(w4.code == 2 && w4.factoryCalls == 0u && hw.writeCount == 0u);
    assert(w4.json.at("error_message").text.find("--apply") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Test 3: Subcommands 1-3 (octvb-read, octvb-write, octvb-boost) Live & Offline
// ---------------------------------------------------------------------------
void testOctvbReadWriteBoost() {
    MockD09Hardware hw;
    hw.msrs[std::make_pair(0u, 0x1ADu)] = 0x3333343435353737ULL; // 55,55,53,53,52,52,51,51
    hw.mmio[0xfed15f60ULL] = 100500u; // 100.5 MHz SoC BCLK

    // 1. octvb-write ADL + octvb-read round-trip + BCLK
    {
        const RunOut wr = runCmd(hw, {
            "r9-octvb-vf", "octvb-write", "--apply", "--gen", "adl",
            "--rows", "70:1:85:1;72:1:87:2",
            "--tvb-clip-disable", "--ring-downbin-disable", "--volt-opt-disable"
        });
        assert(wr.code == 0 && wr.factoryCalls == 1u);
        assert(wr.json.at("data").at("applied").text == "true");
        assert(wr.json.at("data").at("written_rows").text == "2");
        assert(hw.ocmbMisc18 == (2u | 4u | 8u));

        const RunOut rd = runCmd(hw, {
            "r9-octvb-vf", "octvb-read", "--gen", "adl",
            "--read-bclk", "--mmio-base", "0xfed10000"
        });
        assert(rd.code == 0 && rd.factoryCalls == 1u);
        const Json &data = rd.json.at("data");
        assert(data.at("octvb_supported").text == "true");
        assert(data.at("launch").at("primary_window").text == "octvb3");
        assert(data.at("entries").items.size() == 2u);
        assert(data.at("entries").items[0].at("temp_a").text == "70");
        assert(data.at("entries").items[0].at("bins_b").text == "1");
        assert(data.at("entries").items[1].at("temp_b").text == "87");
        assert(data.at("entries").items[1].at("bins_b").text == "2");
        assert(std::fabs(std::strtod(data.at("bclk_ocmb_mhz").text.c_str(), nullptr) - 100.25) < 0.01);
        assert(std::fabs(std::strtod(data.at("bclk_soc_mhz").text.c_str(), nullptr) - 100.5) < 0.01);
    }

    // 2. ARL Global2 write (Safe clamps tempB at 105) + ARL readback
    {
        const RunOut wr = runCmd(hw, {
            "r9-octvb-vf", "octvb-write", "--apply", "--gen", "arl",
            "--arl-global2", "--is-trl", "--ids", "1,2",
            "--temp-a", "75", "--temp-b", "105", "--bins-a", "1,1", "--bins-b", "1,2"
        });
        assert(wr.code == 0);
        const RunOut rd = runCmd(hw, {"r9-octvb-vf", "octvb-read", "--gen", "arl", "--core-ids", "1,2"});
        assert(rd.code == 0);
        const Json &entries = rd.json.at("data").at("entries");
        assert(entries.items.size() == 2u);
        assert(entries.items[0].at("temp_a").text == "75");
        assert(entries.items[0].at("temp_b").text == "105");
        assert(entries.items[1].at("bins_b").text == "2");
    }

    // 3. NVL CU1 write & read + NVL TRL read
    {
        seedNvlTurboLimits(hw, 1, 56, 46);
        const RunOut wr = runCmd(hw, {
            "r9-octvb-vf", "octvb-write", "--apply", "--gen", "nvl", "--cu", "1",
            "--rows", "68:1:82:1;70:1:84:1"
        });
        assert(wr.code == 0);
        const RunOut rd = runCmd(hw, {
            "r9-octvb-vf", "octvb-read", "--gen", "nvl", "--cu", "1", "--read-nvl-trl"
        });
        assert(rd.code == 0);
        const Json &data = rd.json.at("data");
        assert(data.at("octvb_support_queried").text == "false"); // R8 Delta #1/#2
        assert(data.at("launch").at("primary_window").text == "octvb5");
        assert(data.at("entries").items.size() == 2u);
        assert(data.at("entries").items[0].at("temp_a").text == "68");
        assert(data.at("nvl_trl_ratios").items.size() == 8u);
        assert(data.at("nvl_trl_ratios").items[0].text == "56");
    }

    // 4. octvb-boost: ARL +1 (Safe fixes +2 bug), NVL +2 CU1 (Safe updates CU TRL + commit bit),
    //    NVL until_mhz, No Need (-EALREADY), and CML unsupported (-ENOTSUP)
    {
        const RunOut arlBoost = runCmd(hw, {
            "r9-octvb-vf", "octvb-boost", "--apply", "--gen", "arl",
            "--kind", "plus1", "--bclk-mhz", "100", "--trl-ratios", "55,54"
        });
        assert(arlBoost.code == 0);
        assert(arlBoost.json.at("data").at("new_trl_ratios").items[0].text == "56"); // Safe +1 (not +2!)
        assert(arlBoost.json.at("data").at("dialog_message").text == "Applied");

        hw.nvlTurboSetCount = 0u;
        hw.nvlTurboCommitSeen = 0u;
        const RunOut nvlBoost = runCmd(hw, {
            "r9-octvb-vf", "octvb-boost", "--apply", "--gen", "nvl",
            "--kind", "plus2", "--cu", "1", "--bclk-mhz", "100"
        });
        assert(nvlBoost.code == 0);
        assert(nvlBoost.json.at("data").at("new_trl_ratios").items[0].text == "58"); // 56 + 2!
        assert(hw.nvlTurboSetCount == 8u && hw.nvlTurboCommitSeen == 1u);

        const RunOut nvlUntil = runCmd(hw, {
            "r9-octvb-vf", "octvb-boost", "--apply", "--gen", "nvl",
            "--kind", "until_mhz", "--cu", "1", "--target-mhz", "6200", "--bclk-mhz", "100"
        });
        assert(nvlUntil.code == 0);
        assert(nvlUntil.json.at("data").at("dialog_message").text == "Applied");

        const RunOut noNeed = runCmd(hw, {
            "r9-octvb-vf", "octvb-boost", "--apply", "--gen", "adl",
            "--kind", "until_mhz", "--target-mhz", "4000", "--bclk-mhz", "100", "--trl-ratios", "55,54"
        });
        assert(noNeed.code == 3 && noNeed.json.at("error").text == std::to_string(-EALREADY));
        assert(noNeed.json.at("error_message").text == "No Need!");

        const RunOut cmlNo = runCmd(hw, {
            "r9-octvb-vf", "octvb-boost", "--apply", "--gen", "cml",
            "--kind", "plus1", "--bclk-mhz", "100", "--trl-ratios", "50,50"
        });
        assert(cmlNo.code == 3 && cmlNo.json.at("error").text == std::to_string(-ENOTSUP));

        // R10 Regressions: D09-R10-01 (ARL 0-based slot 0), D09-R10-02 (ADL Core 0 read),
        // D09-R10-05 (NVL boost preserves live coreCounts + writes newPerCoreRatios!)
        {
            MockD09Hardware arlHw;
            arlHw.mockIsArl = true;
            const RunOut arlWr = runCmd(arlHw, {
                "r9-octvb-vf", "octvb-write", "--apply", "--gen", "arl",
                "--rows", "70:1:90:1;72:1:92:2"
            });
            assert(arlWr.code == 0);
            assert(arlHw.arlOctvb.count((1u << 24) | (0u << 16) | 0u) == 1u); // Slot 0 written!
            assert(arlHw.arlOctvb.count((1u << 24) | (0u << 16) | 1u) == 1u); // Slot 1 written!
            const RunOut arlRd = runCmd(arlHw, {"r9-octvb-vf", "octvb-read", "--gen", "arl"});
            assert(arlRd.code == 0);
            const Json &arlEnts = arlRd.json.at("data").at("entries");
            assert(arlEnts.items.size() == 2u);
            assert(arlEnts.items[0].at("index").text == "0" && arlEnts.items[0].at("temp_a").text == "70");
            assert(arlEnts.items[1].at("index").text == "1" && arlEnts.items[1].at("bins_b").text == "2");

            // D09-R10-02: ADL Core 0 (--selector 1) reads 0x80000024, distinct from TRL 1C (0x80000124)
            hw.legacyOctvb[(0u << 8) | 1u] = (2u << 24) | (99u << 16) | (88u << 8) | 2u; // TRL 1C
            hw.legacyOctvb[(0u << 8) | 0u] = (1u << 24) | (91u << 16) | (73u << 8) | 1u; // Core 0
            const RunOut adlC0 = runCmd(hw, {"r9-octvb-vf", "octvb-read", "--gen", "adl", "--selector", "1"});
            assert(adlC0.code == 0);
            assert(adlC0.json.at("data").at("entries").items.size() == 1u);
            assert(adlC0.json.at("data").at("entries").items[0].at("index").text == "0");
            assert(adlC0.json.at("data").at("entries").items[0].at("temp_a").text == "73");

            // D09-R10-05: NVL octvb-boost preserves live non-sequential coreCounts even with --trl-ratios
            // AND writes plan.newPerCoreRatios to per-core ratio limits!
            static const std::uint32_t kNonSeq[8] = {1u, 2u, 4u, 6u, 8u, 10u, 12u, 16u};
            for (std::uint32_t s = 0u; s < 8u; ++s) {
                hw.nvlTurboLimits[(0u << 16) | (1u << 8) | s] = (kNonSeq[s] << 8) | (56u - (s / 2u));
            }
            hw.perCoreRatioLimits.clear();
            const RunOut nvlB = runCmd(hw, {
                "r9-octvb-vf", "octvb-boost", "--apply", "--gen", "nvl", "--cu", "1",
                "--kind", "plus2", "--bclk-mhz", "100",
                "--trl-ratios", "56,56,54,54", "--percore-ratios", "56,55,54,53",
                "--nvl-core-ids", "0x10,0x11,0x12,0x13"
            });
            assert(nvlB.code == 0);
            for (std::uint32_t s = 0u; s < 8u; ++s) {
                assert(((hw.nvlTurboLimits[(0u << 16) | (1u << 8) | s] >> 8) & 0xffu) == kNonSeq[s]);
            }
            assert((hw.perCoreRatioLimits[std::make_pair(0u, 0x10u)] & 0xffu) == 58u);
            assert((hw.perCoreRatioLimits[std::make_pair(0u, 0x13u)] & 0xffu) == 55u);
        }
    }

    // 5. Offline --capture FILE for octvb-read, octvb-write, octvb-boost (zero hardware access!)
    {
        TempCaptureFile cmlCap(
            "{\"schema\":1,\"board\":\"z790\",\"action\":\"s05-octvb-cml-apply\",\"pci_vendor\":32902,"
            "\"inputs\":{\"rows\":[{\"tempA\":70,\"binsA\":1,\"tempB\":90},{\"tempA\":72,\"binsA\":1,\"tempB\":92}]}}");
        const RunOut rRead = runCmd(hw, {"r9-octvb-vf", "octvb-read", "--capture", cmlCap.path()});
        assert(rRead.code == 0 && rRead.factoryCalls == 0u);
        assert(rRead.json.at("data").at("offline").text == "true");
        assert(rRead.json.at("data").at("panel").text == "octvb");

        const RunOut rWrite = runCmd(hw, {
            "r9-octvb-vf", "octvb-write", "--capture", cmlCap.path(), "--row0-temp-a", "66"
        });
        assert(rWrite.code == 0 && rWrite.factoryCalls == 0u);
        assert(rWrite.json.at("data").at("offline").text == "true");

        TempCaptureFile arlCap(
            "{\"schema\":1,\"board\":\"arl\",\"action\":\"s05-octvb4-apply\",\"pci_vendor\":32902,"
            "\"inputs\":{\"selector_idx\":0,\"bclk_mhz\":100.0,\"boost_action\":\"+1\","
            "\"trl_ratios\":[55,54],\"percore_ratios\":[55,54]}}");
        const RunOut rBoost = runCmd(hw, {
            "r9-octvb-vf", "octvb-boost", "--capture", arlCap.path(), "--mode", "faithful"
        });
        assert(rBoost.code == 0 && rBoost.factoryCalls == 0u);
        assert(rBoost.json.at("data").at("panel").text == "octvb4");
    }
}

// ---------------------------------------------------------------------------
// Test 4: Subcommands 4-6 (vf-read, vf-write, diesense-propose) Live & Offline
// ---------------------------------------------------------------------------
void testVfAndDieSense() {
    MockD09Hardware hw;
    // Seed ADL core VF points 1..2 (ratios 45, 55, offset 0)
    hw.legacyVfPoints[(0u << 16) | (0u << 8) | 1u] = 45u;
    hw.legacyVfPoints[(0u << 16) | (0u << 8) | 2u] = 55u;
    // Seed NVL Ring (domain 2, cid 0x10) points 0..15
    for (std::uint32_t pt = 0u; pt < 16u; ++pt) {
        hw.nvlVfPoints[(0x10u << 16) | (2u << 8) | pt] = 30u + pt;
    }
    // Seed MSR 0x196 for NVL telemetry (300 * 16.67 = 5001 MHz, 480 * 2.5 = 1200 mV)
    hw.msrs[std::make_pair(0u, 0x196u)] = (480ULL << 16) | 300ULL;
    // Seed PCode AC/DC loadline (0x80000118): ac = 524 (~0.5 mOhm), dc = 1028 (~0.98 mOhm)
    hw.pcodeData[0x80000118u] = (1028u << 16) | 524u;

    // 1. Live ADL vf-write (-1000 mV -> Safe 0x80000000, preserving ratio=45!) + vf-read
    {
        const RunOut wr = runCmd(hw, {
            "r9-octvb-vf", "vf-write", "--apply", "--gen", "adl",
            "--domain", "0", "--row", "0", "--offset-mv", "-1000"
        });
        assert(wr.code == 0 && wr.factoryCalls == 1u);
        assert(wr.json.at("data").at("encoded_lo32").text == "0x80000000");

        const RunOut rd = runCmd(hw, {"r9-octvb-vf", "vf-read", "--gen", "adl", "--domain", "0"});
        assert(rd.code == 0);
        const Json &pts = rd.json.at("data").at("points");
        assert(pts.items.size() == 2u);
        assert(pts.items[0].at("ratio").text == "45");
        assert(pts.items[0].at("offset_mv").text == "-1000");
        assert(pts.items[1].at("ratio").text == "55");
    }

    // 2. Live NVL Ring vf-write at row 15 (Safe 0-based pt 15, domain 2!) + legacy-ring-writer + vf-read + MSR 0x196 telemetry
    {
        const RunOut wr = runCmd(hw, {
            "r9-octvb-vf", "vf-write", "--apply", "--gen", "nvl",
            "--domain", "2", "--tile", "0", "--nvl-core-ids", "0x10,0x11",
            "--row", "15", "--offset-mv", "-25"
        });
        assert(wr.code == 0);

        const RunOut wrLeg = runCmd(hw, {
            "r9-octvb-vf", "vf-write", "--apply", "--gen", "nvl",
            "--legacy-ring-writer", "--nvl-cid0", "16",
            "--row", "14", "--offset-mv", "-10"
        });
        assert(wrLeg.code == 0 && wrLeg.json.at("data").at("domain").text == "2");

        const RunOut rd = runCmd(hw, {
            "r9-octvb-vf", "vf-read", "--gen", "nvl",
            "--domain", "2", "--tile", "0", "--nvl-core-ids", "0x10,0x11", "--read-telemetry"
        });
        assert(rd.code == 0);
        const Json &data = rd.json.at("data");
        assert(data.at("points").items.size() == 16u);
        assert(data.at("points").items[15].at("point_index").text == "15");
        assert(data.at("points").items[15].at("offset_mv").text == "-25");
        assert(data.at("points").items[14].at("offset_mv").text == "-10");
        assert(data.at("telemetry").at("used_msr196").text == "true");
        assert(data.at("telemetry").at("volt_mv").text == "1200");
    }

    // 3. diesense-propose: Offline direct math, Live hardware read, and Offline --capture
    {
        // Offline direct --vf-points (zero hardware calls!)
        // D09-BUG-1 regression: verifies exact ELF target_diesense::get_load_current (0x9db1c0)
        // weighted dot product * 187/210 (row 0 @ 15x hits 25.0 A floor; row 1 @ 55x ~174.165 A).
        const RunOut off = runCmd(hw, {
            "r9-octvb-vf", "diesense-propose",
            "--vf-points", "1:15:0;2:55:0",
            "--llc-level", "4", "--ac-ll-mohm", "0.5", "--dc-ll-mohm", "0.98",
            "--row", "1", "--target-mv", "1280"
        });
        assert(off.code == 0 && off.factoryCalls == 0u);
        assert(off.json.at("data").at("offline").text == "true");
        assert(std::fabs(std::strtod(off.json.at("data").at("vrm_ll_mohm").text.c_str(), nullptr) - 0.98) < 1e-6);
        assert(off.json.at("data").at("rows").items.size() == 2u);
        const double iRow0 = std::strtod(off.json.at("data").at("rows").items[0].at("load_current_a").text.c_str(), nullptr);
        const double iRow1 = std::strtod(off.json.at("data").at("rows").items[1].at("load_current_a").text.c_str(), nullptr);
        const double expRow1 = s05ComputeDieSenseLoadCurrentA({5500.0, 4300.0, 8.0, 16.0, 1.0, 125.0});
        assert(std::fabs(iRow0 - 25.0) < 1e-6);
        assert(std::fabs(iRow1 - expRow1) < 1e-3);
        assert(off.json.at("data").at("formatted_table").text.find("VF Point 2") != std::string::npos);

        // Live read from mock OCMB + PCode 0x607/0x608
        const RunOut live = runCmd(hw, {
            "r9-octvb-vf", "diesense-propose", "--gen", "adl",
            "--llc-level", "4", "--row", "1", "--target-mv", "1280"
        });
        assert(live.code == 0 && live.factoryCalls == 1u);
        assert(live.json.at("data").at("hardware_accessed").text == "true");
        assert(live.json.at("data").at("rows").items.size() == 2u);

        // Offline --capture
        TempCaptureFile dsCap(
            "{\"schema\":1,\"board\":\"z790\",\"action\":\"s05-target-diesense-propose\",\"pci_vendor\":32902,"
            "\"inputs\":{\"vf_points\":[{\"point_index\":1,\"ratio\":45,\"offset_mv\":0},"
            "{\"point_index\":2,\"ratio\":55,\"offset_mv\":0}],"
            "\"llc_level\":4,\"ac_ll_mohm\":0.5,\"dc_ll_mohm\":0.98,"
            "\"selected_row\":1,\"target_diesense_mv\":1280}}");
        const RunOut cap = runCmd(hw, {
            "r9-octvb-vf", "diesense-propose", "--capture", dsCap.path(), "--target-mv", "1300"
        });
        assert(cap.code == 0 && cap.factoryCalls == 0u);
        assert(cap.json.at("data").at("panel").text == "target_diesense");
    }

    // 4. Offline --capture for vf-read & vf-write
    {
        TempCaptureFile nvlVfCap(
            "{\"schema\":1,\"board\":\"nvl\",\"action\":\"s05-vfpoints-nvl-apply\",\"pci_vendor\":32902,"
            "\"inputs\":{\"oc_lock\":false,\"oc_enable\":true,\"oc_optin\":true,"
            "\"domain\":0,\"tile\":0,\"per_core\":true,\"core_idx\":3,"
            "\"point_idx\":5,\"offset_mv\":-20,\"msr196_ratio\":56.0,\"msr196_mv\":1240}}");
        const RunOut cr = runCmd(hw, {"r9-octvb-vf", "vf-read", "--capture", nvlVfCap.path()});
        assert(cr.code == 0 && cr.factoryCalls == 0u && cr.json.at("data").at("panel").text == "vf_points_nvl");

        const RunOut cw = runCmd(hw, {
            "r9-octvb-vf", "vf-write", "--capture", nvlVfCap.path(), "--point-idx", "6", "--offset-mv", "-30"
        });
        assert(cw.code == 0 && cw.factoryCalls == 0u);
    }
}

// ---------------------------------------------------------------------------
// Test 5: Subcommands 7-9 (vf-curve, vf-trace, oc-gate) Live & Offline
// ---------------------------------------------------------------------------
void testVfCurveTraceAndOcGate() {
    MockD09Hardware hw;
    const std::uint64_t orig1AD = 0x3232323234343636ULL;
    const std::uint64_t orig650 = 0x2a2a2a2a2a2a2a2aULL;
    hw.msrs[std::make_pair(0u, 0x1ADu)] = orig1AD;
    hw.msrs[std::make_pair(0u, 0x650u)] = orig650;
    hw.msrs[std::make_pair(0u, 0x194u)] = 0u;    // Unlocked
    hw.msrs[std::make_pair(0u, 0x195u)] = 0x18u; // OptIn supported & enabled
    hw.pciHost[0xe8u] = (1u << 29);              // CAPID0_B OC Enable
    hw.mmio[0xfed15f60ULL] = 100000u;
    hw.pcodeData[0x80000118u] = (1028u << 16) | 524u;
    seedNvlTurboLimits(hw, 0, 55, 45);

    // MSR 0x198 responses: ratio in bits [15:8], vid in bits [47:32] (vid * 1000 >> 13 = mV)
    hw.perfStatusByRatio[45] = (static_cast<std::uint64_t>(9830u) << 32) | (45u << 8); // ~1200 mV
    hw.perfStatusByRatio[50] = (static_cast<std::uint64_t>(10650u) << 32) | (50u << 8); // ~1300 mV
    hw.ring621ByRatio[45] = (static_cast<std::uint64_t>(9011u) << 16) | 45u;
    hw.ring621ByRatio[50] = (static_cast<std::uint64_t>(9830u) << 16) | 50u;
    hw.pll196ByRatio[48] = (460ULL << 16) | 288ULL; // 4800.96 MHz, 1150 mV
    hw.pll196ByRatio[52] = (500ULL << 16) | 312ULL; // 5201.04 MHz, 1250 mV
    hw.msrs[std::make_pair(0u, 0x196u)] = (480ULL << 16) | 300ULL; // 5001 MHz, 1200 mV

    // 1. Live ADL vf-curve sweep (Big + Ring + Atom) with paired sort & RAII restore
    {
        const RunOut r = runCmd(hw, {
            "r9-octvb-vf", "vf-curve", "--apply", "--gen", "adl",
            "--ratios", "50,45", "--include-atom", "--bclk-mhz", "100"
        });
        assert(r.code == 0 && r.factoryCalls == 1u);
        const Json &d = r.json.at("data");
        assert(d.at("turbo_limits_restored").text == "true");
        assert(d.at("csv_filename").text == "VF_Curve.csv");
        assert(d.at("big_samples").items.size() == 2u);
        assert(d.at("big_samples").items[0].at("freq_mhz").text == "4500");
        assert(d.at("big_samples").items[1].at("freq_mhz").text == "5000");
        assert(d.at("ring_samples").items.size() == 2u);
        assert(d.at("atom_samples").items.size() == 2u);
        assert(hw.msrs[std::make_pair(0u, 0x1ADu)] == orig1AD);
        assert(hw.msrs[std::make_pair(0u, 0x650u)] == orig650);
    }

    // 2. Live NVL vf-curve sweep (restores P & E turbo limits via 2x Set_OcTurboRatioLimits)
    {
        const RunOut r = runCmd(hw, {
            "r9-octvb-vf", "vf-curve", "--apply", "--gen", "nvl",
            "--ratios", "52,48", "--no-ring", "--bclk-mhz", "100"
        });
        assert(r.code == 0);
        const Json &d = r.json.at("data");
        assert(d.at("turbo_limits_restored").text == "true");
        assert(d.at("nvl_turbo_set_calls_in_finish").text == "2");
        assert(d.at("big_samples").items.size() == 2u);
    }

    // 3. Live ARL per-core vf-curve sweep (Safe preserves PC_VF_Curve.csv!)
    {
        const RunOut r = runCmd(hw, {
            "r9-octvb-vf", "vf-curve", "--apply", "--gen", "arl",
            "--per-core", "--core-ids", "0,1", "--ratios", "48,52"
        });
        assert(r.code == 0);
        assert(r.json.at("data").at("csv_filename").text == "PC_VF_Curve.csv");
        assert(r.json.at("data").at("per_core_samples").items.size() == 4u);
    }

    // 4. vf-curve --launch-check (AMD rejected offline with 0 hw calls) + offline --capture
    {
        const RunOut amd = runCmd(hw, {"r9-octvb-vf", "vf-curve", "--launch-check", "--is-amd"});
        assert(amd.code == 3 && amd.factoryCalls == 0u);
        assert(amd.json.at("error").text == std::to_string(-ENOTSUP));

        TempCaptureFile curveCap(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"s05-vf-curve-sweep\",\"pci_vendor\":32902,"
            "\"inputs\":{\"gen\":\"nvl\",\"per_core\":false,"
            "\"oc_gate\":{\"oc_lock\":false,\"oc_enable\":true,\"oc_optin\":true},"
            "\"sweep_samples\":[{\"freq_mhz\":5200,\"volt_mv\":1250},{\"freq_mhz\":4800,\"volt_mv\":1300}]}}");
        const RunOut cap = runCmd(hw, {"r9-octvb-vf", "vf-curve", "--capture", curveCap.path()});
        assert(cap.code == 0 && cap.factoryCalls == 0u);
        assert(cap.json.at("data").at("panel").text == "intel_vf_curve");
    }

    // 5. vf-trace: Live ADL (MSR 0x198), Live NVL (MSR 0x196), Safe --not-ready (-EAGAIN), & Offline --capture
    {
        hw.lastWrittenRatio = 50;
        const RunOut trAdl = runCmd(hw, {
            "r9-octvb-vf", "vf-trace", "--gen", "adl", "--cpu", "0", "--samples", "2"
        });
        assert(trAdl.code == 0 && trAdl.json.at("data").at("samples").items.size() == 2u);
        assert(trAdl.json.at("data").at("samples").items[0].at("freq_mhz").text == "5000");

        hw.lastWrittenRatio = 999; // fall through to direct msr 0x196
        const RunOut trNvl = runCmd(hw, {
            "r9-octvb-vf", "vf-trace", "--gen", "nvl", "--cpu", "0", "--samples", "1"
        });
        assert(trNvl.code == 0);
        assert(trNvl.json.at("data").at("samples").items[0].at("freq_mhz").text == "5001");
        assert(trNvl.json.at("data").at("samples").items[0].at("volt_mv").text == "1200");

        const RunOut trIdle = runCmd(hw, {
            "r9-octvb-vf", "vf-trace", "--gen", "nvl", "--not-ready"
        });
        assert(trIdle.code == 3 && trIdle.json.at("error").text == std::to_string(-EAGAIN));
        assert(trIdle.json.at("data").at("ready").text == "false");

        TempCaptureFile traceCap(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"s05-vf-trace-poll\",\"pci_vendor\":32902,"
            "\"inputs\":{\"gen\":\"nvl\",\"bclk_mhz\":100.0,\"can_start\":true,"
            "\"samples\":[{\"msr196\":\"0x01e0012c\"}]}}");
        const RunOut cap = runCmd(hw, {"r9-octvb-vf", "vf-trace", "--capture", traceCap.path()});
        assert(cap.code == 0 && cap.factoryCalls == 0u);
        assert(cap.json.at("data").at("panel").text == "intel_vf_Trace_Thread");
    }

    // 6. oc-gate: Live unlocked NVL (R8 Delta #3 ADC contrast + telemetry), Live locked NVL, & Offline captures
    {
        const RunOut gOk = runCmd(hw, {
            "r9-octvb-vf", "oc-gate", "--gen", "nvl",
            "--ec-present", "--ring-non-empty", "--core-non-empty",
            "--read-octvb-support", "--read-bclk", "--mmio-base", "0xfed10000", "--read-acdc-ll"
        });
        assert(gOk.code == 0 && gOk.factoryCalls == 1u);
        const Json &d = gOk.json.at("data");
        assert(d.at("ok").text == "true");
        assert(d.at("oc_lock").text == "false");
        assert(d.at("oc_enable").text == "true");
        assert(d.at("oc_optin").text == "true");
        assert(d.at("octvb_launch").at("primary_window").text == "octvb5");
        assert(d.at("vf_points_launch").at("primary_window").text == "vf_points_nvl");
        assert(d.at("vf_points_launch").at("opened_secondary_ring").text == "true");
        assert(d.at("vf_points_launch").at("uses_nvl_adc").text == "false"); // R8 Delta #3!
        assert(d.at("vf_curve_launch").at("uses_nvl_adc").text == "true");   // R8 contrast!
        assert(d.at("scroll_audit").at("uses_safe_scroll_area").text == "true");
        assert(d.at("octvb_supported").text == "true");

        // Lock OC via MSR 0x194 bit 20 -> oc-gate reports ok=false & vf-curve returns -EACCES
        hw.msrs[std::make_pair(0u, 0x194u)] = (1ULL << 20);
        const RunOut gLock = runCmd(hw, {"r9-octvb-vf", "oc-gate", "--gen", "nvl"});
        assert(gLock.code == 0);
        assert(gLock.json.at("data").at("oc_lock").text == "true");
        assert(gLock.json.at("data").at("ok").text == "false");
        assert(gLock.json.at("data").at("vf_points_launch").at("opened").text == "false");
        assert(gLock.json.at("data").at("vf_curve_launch").at("opened").text == "false");

        const RunOut lockedSweep = runCmd(hw, {
            "r9-octvb-vf", "vf-curve", "--apply", "--gen", "nvl", "--ratios", "48,50", "--no-ring"
        });
        assert(lockedSweep.code == 3 && lockedSweep.json.at("error").text == std::to_string(-EACCES));

        // Direct offline register capture JSON for oc-gate (zero hardware calls!)
        TempCaptureFile gateCap(
            "{\"capid0b\":\"0x20000000\",\"msr_194\":\"0x00000000\",\"msr_195\":\"0x00000018\","
            "\"octvb_supported\":true,\"oc_misc_config\":\"0x00000000\"}");
        const RunOut gOff = runCmd(hw, {
            "r9-octvb-vf", "oc-gate", "--gen", "nvl", "--ec-present", "--capture", gateCap.path()
        });
        assert(gOff.code == 0 && gOff.factoryCalls == 0u);
        assert(gOff.json.at("data").at("offline").text == "true");
        assert(gOff.json.at("data").at("ok").text == "true");
        assert(gOff.json.at("data").at("vf_points_launch").at("uses_nvl_adc").text == "false");
        assert(gOff.json.at("data").at("vf_curve_launch").at("uses_nvl_adc").text == "true");
    }
}

// ---------------------------------------------------------------------------
// Test 6: AuthenticAMD Live Host Refusal (-ENODEV + 0 MSR/PCI/MMIO Ops)
// ---------------------------------------------------------------------------
void testAuthenticAmdEnodevGuards() {
    MockD09Hardware amdHw;
    amdHw.setAuthenticAmd();
    // Simulate physical AMD host: PCI 0:0:0+0xE8 == 0x00000000 (previously caused
    // silent-bogus rc=0 on default `oc-gate` NVL!).
    amdHw.pciHost[0xe8u] = 0u;

    auto assertAmdEnodev = [&](const std::vector<std::string> &argv) {
        const std::size_t opsBefore = amdHw.totalHwOps;
        const std::size_t pciBefore = amdHw.pciOpCount;
        const std::size_t msrBefore = amdHw.msrOpCount;
        const std::size_t mmioBefore = amdHw.mmioOpCount;
        const std::size_t wrBefore = amdHw.writeCount;
        const RunOut r = runCmd(amdHw, argv);
        assert(r.code == 3);
        assert(r.json.at("error").text == std::to_string(-ENODEV));
        assert(r.json.at("error_message").text.find("AuthenticAMD") != std::string::npos);
        assert(r.json.at("data").at("cpu_vendor").text == "AuthenticAMD");
        assert(r.json.at("data").at("hardware_accessed").text == "false");
        assert(amdHw.totalHwOps == opsBefore);
        assert(amdHw.pciOpCount == pciBefore);
        assert(amdHw.msrOpCount == msrBefore);
        assert(amdHw.mmioOpCount == mmioBefore);
        assert(amdHw.writeCount == wrBefore);
    };

    // 1. Regression for silent-bogus `oc-gate` (default nvl) AND `--gen arl --read-octvb-support`
    assertAmdEnodev({"r9-octvb-vf", "oc-gate"});
    assertAmdEnodev({"r9-octvb-vf", "oc-gate", "--gen", "arl", "--read-octvb-support"});
    assertAmdEnodev({"r9-octvb-vf", "oc-gate", "--capid0b", "0x20000000", "--read-bclk", "--read-acdc-ll"});

    // 2. All remaining 8 live subcommands (including vf-curve --launch-check --gen nvl)
    assertAmdEnodev({"r9-octvb-vf", "octvb-read"});
    assertAmdEnodev({"r9-octvb-vf", "octvb-read", "--gen", "nvl", "--read-bclk", "--read-nvl-trl"});
    assertAmdEnodev({"r9-octvb-vf", "octvb-write", "--apply", "--gen", "adl", "--rows", "70:1:90:1"});
    assertAmdEnodev({"r9-octvb-vf", "octvb-boost", "--apply", "--gen", "adl", "--kind", "plus1"});
    assertAmdEnodev({"r9-octvb-vf", "vf-read", "--gen", "adl", "--domain", "0", "--read-telemetry"});
    assertAmdEnodev({"r9-octvb-vf", "vf-read", "--gen", "nvl", "--domain", "2", "--tile", "0"});
    assertAmdEnodev({"r9-octvb-vf", "vf-write", "--apply", "--gen", "adl", "--domain", "0", "--row", "0", "--offset-mv", "-25"});
    assertAmdEnodev({"r9-octvb-vf", "diesense-propose", "--gen", "adl", "--llc-level", "4", "--row", "0", "--target-mv", "1280"});
    assertAmdEnodev({"r9-octvb-vf", "vf-curve", "--launch-check", "--gen", "nvl"});
    assertAmdEnodev({"r9-octvb-vf", "vf-curve", "--apply", "--gen", "adl", "--ratios", "48,50"});
    assertAmdEnodev({"r9-octvb-vf", "vf-curve", "--apply", "--gen", "nvl", "--ratios", "48,50"});
    assertAmdEnodev({"r9-octvb-vf", "vf-trace", "--gen", "adl", "--cpu", "0", "--samples", "1"});
    assertAmdEnodev({"r9-octvb-vf", "vf-trace", "--gen", "nvl", "--cpu", "0", "--samples", "1"});
    assert(amdHw.totalHwOps == 0u && amdHw.pciOpCount == 0u && amdHw.msrOpCount == 0u && amdHw.mmioOpCount == 0u);
    assert(amdHw.cpuidCount > 0u);

    // 3. Offline paths & --apply gates still execute BEFORE hw.acquire() (0 factory calls!)
    const RunOut noApply = runCmd(amdHw, {"r9-octvb-vf", "vf-write", "--row", "0", "--offset-mv", "-25"});
    assert(noApply.code == 2 && noApply.factoryCalls == 0u);

    const RunOut offDs = runCmd(amdHw, {
        "r9-octvb-vf", "diesense-propose",
        "--vf-points", "1:45:0;2:55:0",
        "--llc-level", "4", "--ac-ll-mohm", "0.5", "--dc-ll-mohm", "0.98",
        "--row", "1", "--target-mv", "1280"
    });
    assert(offDs.code == 0 && offDs.factoryCalls == 0u && amdHw.totalHwOps == 0u);

    TempCaptureFile gateCap(
        "{\"capid0b\":\"0x20000000\",\"msr_194\":\"0x00000000\",\"msr_195\":\"0x00000018\","
        "\"octvb_supported\":true,\"oc_misc_config\":\"0x00000000\"}");
    const RunOut offGate = runCmd(amdHw, {"r9-octvb-vf", "oc-gate", "--capture", gateCap.path()});
    assert(offGate.code == 0 && offGate.factoryCalls == 0u && amdHw.totalHwOps == 0u);

    // 4. Positive control: GenuineIntel CPUID works cleanly on oc-gate & vf-trace
    MockD09Hardware intelHw;
    intelHw.setGenuineIntel();
    intelHw.pciHost[0xe8u] = (1u << 29);
    intelHw.msrs[std::make_pair(0u, 0x194u)] = 0u;
    intelHw.msrs[std::make_pair(0u, 0x195u)] = 0x18u;
    intelHw.msrs[std::make_pair(0u, 0x196u)] = (480ULL << 16) | 300ULL;
    const RunOut okGate = runCmd(intelHw, {"r9-octvb-vf", "oc-gate", "--gen", "nvl", "--read-octvb-support"});
    assert(okGate.code == 0 && okGate.json.at("data").at("ok").text == "true");
    assert(intelHw.pciOpCount == 1u && intelHw.msrOpCount > 0u);
    const RunOut okTrace = runCmd(intelHw, {"r9-octvb-vf", "vf-trace", "--gen", "nvl", "--cpu", "0"});
    assert(okTrace.code == 0 && okTrace.json.at("data").at("samples").items[0].at("volt_mv").text == "1200");
}

// ---------------------------------------------------------------------------
// Test 7: SPR-WS (06_8F) Auto-Detection, oc-gate OCMB 0x01 & vf-read -ENOTSUP
// ---------------------------------------------------------------------------
void testSprWsOcGateAndVfRead() {
    MockD09Hardware sprHw;
    sprHw.setIntelSprWs();
    sprHw.pciHost[0xe8u] = 0u; // Non-client VT-d 00:00.0 (NOT CAPID0_B!)
    sprHw.msrs[std::make_pair(0u, 0x194u)] = 0x00000000000e0000ULL; // OC_LOCK=0, OC_BINS=7
    sprHw.msrs[std::make_pair(0u, 0x195u)] = 0ULL;
    sprHw.ocmbCaps01 = 0x000007a0u; // Ratio OC enabled (bit 8=1), max ratio=0xA0
    sprHw.legacyVfMissStatus = 0x05u; // OC_NOT_SUPPORTED on per-point VF curve
    sprHw.legacyVfPoints[(0u << 16) | (0u << 8) | 0u] = 0x00149730u; // 48x, override, 1148 mV
    sprHw.legacyVfPoints[(0u << 16) | (2u << 8) | 0u] = 0x00149e20u; // 32x, override, 1154 mV

    // 1. Bare oc-gate auto-detects SPR-WS -> uses OCMB 0x01 (ZERO PCI ops!), ok=true
    {
        const RunOut g = runCmd(sprHw, {"r9-octvb-vf", "oc-gate"});
        assert(g.code == 0 && g.factoryCalls == 1u);
        const Json &d = g.json.at("data");
        assert(d.at("gen").text == "spr");
        assert(d.at("gen_auto_detected").text == "true");
        assert(d.at("platform").text == "spr-ws");
        assert(d.at("oc_lock").text == "false");
        assert(d.at("oc_enable").text == "true");
        assert(d.at("oc_enable_source").text == "ocmb_0x01");
        assert(d.at("capid0b_valid").text == "false");
        assert(d.at("oc_bins").text == "7");
        assert(d.at("ocmb_caps").text == "0x000007a0");
        assert(d.at("oc_optin").text == "true");
        assert(d.at("ok").text == "true");
        assert(d.at("warning_text").text.empty());
        assert(sprHw.pciOpCount == 0u);
    }

    // 2. Explicit --gen aliases ("spr", "spr-ws", "hedt") accepted
    {
        const RunOut g1 = runCmd(sprHw, {"r9-octvb-vf", "oc-gate", "--gen", "spr"});
        assert(g1.code == 0 && g1.json.at("data").at("gen").text == "spr" &&
               g1.json.at("data").at("gen_auto_detected").text == "false");
        const RunOut g2 = runCmd(sprHw, {"r9-octvb-vf", "oc-gate", "--gen", "spr-ws"});
        assert(g2.code == 0 && g2.json.at("data").at("gen").text == "spr");
        const RunOut g3 = runCmd(sprHw, {"r9-octvb-vf", "oc-gate", "--gen", "hedt"});
        assert(g3.code == 0 && g3.json.at("data").at("gen").text == "spr");
    }

    // 3. Locked MSR 0x194 = 0x1e0000 -> ok=false, oc_lock=true
    {
        sprHw.msrs[std::make_pair(0u, 0x194u)] = 0x00000000001e0000ULL;
        const RunOut gLock = runCmd(sprHw, {"r9-octvb-vf", "oc-gate"});
        assert(gLock.code == 0);
        assert(gLock.json.at("data").at("ok").text == "false");
        assert(gLock.json.at("data").at("oc_lock").text == "true");
        sprHw.msrs[std::make_pair(0u, 0x194u)] = 0x00000000000e0000ULL;
    }

    // 4. OCMB 0x01 = 0x0 -> ok=false, oc_enable=false
    {
        sprHw.ocmbCaps01 = 0u;
        const RunOut gDis = runCmd(sprHw, {"r9-octvb-vf", "oc-gate"});
        assert(gDis.code == 0);
        assert(gDis.json.at("data").at("ok").text == "false");
        assert(gDis.json.at("data").at("oc_enable").text == "false");
        assert(gDis.json.at("data").at("oc_enable_source").text == "ocmb_0x01");
        // OCMB 0x01 error -> falls back to msr_194_bins (oc_bins=7 -> ok=true)
        sprHw.ocmbCaps01Status = 0x1fu;
        const RunOut gFb = runCmd(sprHw, {"r9-octvb-vf", "oc-gate"});
        assert(gFb.code == 0);
        assert(gFb.json.at("data").at("ok").text == "true");
        assert(gFb.json.at("data").at("oc_enable_source").text == "msr_194_bins");
        sprHw.ocmbCaps01Status = 0u;
        sprHw.ocmbCaps01 = 0x000007a0u;
    }

    // 5. Bare vf-read on SPR-WS -> exit 3 / -ENOTSUP with full diagnostic JSON & domain_target!
    {
        const RunOut vf0 = runCmd(sprHw, {"r9-octvb-vf", "vf-read"});
        assert(vf0.code == 3 && vf0.factoryCalls == 1u);
        assert(vf0.json.at("ok").text == "false");
        assert(vf0.json.at("error").text == std::to_string(-ENOTSUP));
        const Json &d = vf0.json.at("data");
        assert(d.at("gen").text == "spr");
        assert(d.at("gen_auto_detected").text == "true");
        assert(d.at("platform").text == "spr-ws");
        assert(d.at("points").items.empty());
        assert(d.at("vf_points_supported").text == "false");
        assert(d.at("stop_ocmb_status").text == "0x05");
        assert(d.at("stop_ocmb_status_name").text == "OC_NOT_SUPPORTED");
        assert(d.at("domain_target").at("ratio").text == "48");
        assert(d.at("domain_target").at("override_mode").text == "true");
        assert(d.at("domain_target").at("volt_mv").text == "1148");
        assert(d.at("domain_target").at("raw_lo32").text == "0x00149730");
        assert(!d.at("note").text.empty());

        // Domain 2 Ring target fallback
        const RunOut vf2 = runCmd(sprHw, {"r9-octvb-vf", "vf-read", "--domain", "2"});
        assert(vf2.code == 3 && vf2.json.at("error").text == std::to_string(-ENOTSUP));
        assert(vf2.json.at("data").at("domain_target").at("ratio").text == "32");
        assert(vf2.json.at("data").at("domain_target").at("volt_mv").text == "1154");
    }
}

} // namespace

int main() {
    testCatalogAndValidation();
    testApplyGates();
    testOctvbReadWriteBoost();
    testVfAndDieSense();
    testVfCurveTraceAndOcGate();
    testAuthenticAmdEnodevGuards();
    testSprWsOcGateAndVfRead();
    std::cout << "r9_d09_cli_test: all 9 subcommands, --apply gates, live mock, offline captures, AMD -ENODEV guards & SPR-WS oc-gate/vf-read passed\n";
    return 0;
}
