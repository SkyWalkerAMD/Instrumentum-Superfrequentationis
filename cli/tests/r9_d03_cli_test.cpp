// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d03_cmd.h"

#include "core/bounded_json.h"
#include "core/hardware.h"
#include "core/r9_parity_catalog.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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

int gTestsPassed = 0;

struct MockHardwareBackend final : public HardwareBackend {
    struct RecordedReq {
        Request req;
    };

    enum class EcState {
        Idle,
        ExpectReadAddr,
        ExpectWriteAddr,
        ExpectWriteData
    };

    std::map<std::uint64_t, std::uint64_t> msrs;
    std::map<std::uint16_t, std::uint32_t> ioPorts;
    std::map<std::uint64_t, std::uint32_t> pciDwords;
    std::map<std::uint64_t, std::uint64_t> memWords;
    std::map<std::uint16_t, std::uint8_t> ecRam;

    // ACPI EC 0x66/0x62 simulation state
    EcState ecState = EcState::Idle;
    std::uint8_t ecBank = 0;
    std::uint8_t ecOffset = 0;
    std::uint8_t ecObfData = 0;
    bool ecObfReady = false;
    unsigned ecStopCount = 0;
    unsigned ecStartCount = 0;
    int failOnStartEc = 0;

    // Mailbox responses (OCMB MSR 0x150 and BIOSMB MSR 0x607/0x608)
    std::uint32_t ocmbCompletion = 0u;
    std::uint32_t ocmbRespData = 0x12345678u;
    std::uint64_t lastOcmbRequest = 0u;

    std::uint32_t biosMbCompletion = 0u;
    std::uint32_t biosMbRespData = 0x55AA33CCu;
    std::uint32_t lastBiosMbInterface = 0u;
    std::uint32_t lastBiosMbDataIn = 0u;

    // Optional SPR PCU CR1 PCI (0x8C / 0x90) mailbox emulation
    bool emulateSprBiosMb = false;
    bool sprBiosMbKeepBusy = false;
    unsigned sprBiosMbBusyRemaining = 0u;
    std::uint32_t sprBiosMbCompletion = 0u;
    std::uint32_t sprBiosMbRespData = 0xDEADC0DEu;
    std::uint32_t lastSprBiosMbInterface = 0u;
    std::uint32_t lastSprBiosMbDataIn = 0u;
    unsigned lastSprBiosMbBus = 0u;
    unsigned lastSprBiosMbDev = 0u;
    unsigned lastSprBiosMbFn = 0u;

    // Error injection
    int forceMsrReadErr = 0;
    int forceMsrWriteErr = 0;
    int forceIoReadErr = 0;
    int forceIoWriteErr = 0;
    int forcePciReadErr = 0;
    int forcePciWriteErr = 0;
    int forceMemReadErr = 0;
    int forceMemWriteErr = 0;

    std::vector<RecordedReq> log;

    static std::uint64_t msrKey(unsigned cpu, std::uint32_t reg) {
        return (static_cast<std::uint64_t>(cpu) << 32u) | static_cast<std::uint64_t>(reg);
    }

    static std::uint64_t pciKey(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off) {
        return (static_cast<std::uint64_t>(bus & 0xFFu) << 32u) |
               (static_cast<std::uint64_t>(dev & 0x1Fu) << 24u) |
               (static_cast<std::uint64_t>(fn & 0x07u) << 16u) |
               static_cast<std::uint64_t>(off);
    }

    static std::uint16_t ecKey(std::uint8_t bank, std::uint8_t offset) {
        return static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | offset);
    }

    Reply execute(const Request &r) override {
        log.push_back(RecordedReq{r});
        Reply rep;

        if (r.space == Space::Msr) {
            const std::uint32_t reg = static_cast<std::uint32_t>(r.address);
            const std::uint64_t key = msrKey(r.cpu, reg);
            if (r.write) {
                if (forceMsrWriteErr != 0) {
                    rep.error = forceMsrWriteErr;
                    return rep;
                }
                msrs[key] = r.value;
                if (reg == 0x150u) {
                    lastOcmbRequest = r.value;
                    // Clear RUN_BUSY and publish completion + data
                    msrs[key] = (static_cast<std::uint64_t>(ocmbCompletion) << 32u) |
                                static_cast<std::uint64_t>(ocmbRespData);
                } else if (reg == 0x608u) {
                    lastBiosMbDataIn = static_cast<std::uint32_t>(r.value & 0xFFFFFFFFu);
                } else if (reg == 0x607u) {
                    lastBiosMbInterface = static_cast<std::uint32_t>(r.value & 0xFFFFFFFFu);
                    msrs[msrKey(r.cpu, 0x607u)] = static_cast<std::uint64_t>(biosMbCompletion);
                    msrs[msrKey(r.cpu, 0x608u)] = static_cast<std::uint64_t>(biosMbRespData);
                }
                rep.value = r.value;
                return rep;
            }
            if (forceMsrReadErr != 0) {
                rep.error = forceMsrReadErr;
                return rep;
            }
            const auto it = msrs.find(key);
            rep.value = (it != msrs.end()) ? it->second : 0u;
            return rep;
        }

        if (r.space == Space::Io) {
            const std::uint16_t port = static_cast<std::uint16_t>(r.address);
            if (r.write) {
                if (forceIoWriteErr != 0) {
                    rep.error = forceIoWriteErr;
                    return rep;
                }
                if (port == 0x66u && r.width == 1) {
                    const std::uint8_t cmd = static_cast<std::uint8_t>(r.value & 0xFFu);
                    if (cmd == 0x80u) {
                        ecState = EcState::ExpectReadAddr;
                        ecObfReady = false;
                    } else if (cmd == 0x81u) {
                        ecState = EcState::ExpectWriteAddr;
                        ecObfReady = false;
                    }
                    rep.value = cmd;
                    return rep;
                }
                if (port == 0x62u && r.width == 1) {
                    const std::uint8_t b = static_cast<std::uint8_t>(r.value & 0xFFu);
                    if (ecState == EcState::ExpectReadAddr) {
                        ecOffset = b;
                        const auto it = ecRam.find(ecKey(ecBank, ecOffset));
                        ecObfData = (it != ecRam.end()) ? it->second : 0u;
                        ecObfReady = true;
                        ecState = EcState::Idle;
                    } else if (ecState == EcState::ExpectWriteAddr) {
                        ecOffset = b;
                        ecState = EcState::ExpectWriteData;
                    } else if (ecState == EcState::ExpectWriteData) {
                        if (ecOffset == 0xFFu) {
                            ecBank = b;
                        } else {
                            if (ecBank == 4u && ecOffset == 0x00u) {
                                if (b == 0x00u) {
                                    ++ecStopCount;
                                } else if (b == 0x02u) {
                                    if (failOnStartEc != 0) {
                                        ecState = EcState::Idle;
                                        rep.error = failOnStartEc;
                                        return rep;
                                    }
                                    ++ecStartCount;
                                }
                            }
                            ecRam[ecKey(ecBank, ecOffset)] = b;
                        }
                        ecState = EcState::Idle;
                    }
                    rep.value = b;
                    return rep;
                }
                ioPorts[port] = static_cast<std::uint32_t>(r.value);
                rep.value = r.value;
                return rep;
            }
            if (forceIoReadErr != 0) {
                rep.error = forceIoReadErr;
                return rep;
            }
            if (port == 0x66u && r.width == 1) {
                rep.value = ecObfReady ? 0x01u : 0x00u; // IBF always clear
                return rep;
            }
            if (port == 0x62u && r.width == 1) {
                rep.value = ecObfData;
                ecObfReady = false;
                return rep;
            }
            const auto it = ioPorts.find(port);
            rep.value = (it != ioPorts.end()) ? it->second : 0u;
            return rep;
        }

        if (r.space == Space::Pci) {
            const std::uint16_t off = static_cast<std::uint16_t>(r.address);
            const std::uint16_t aligned = static_cast<std::uint16_t>(off & ~3u);
            const unsigned shift = static_cast<unsigned>((off & 3u) * 8u);
            const std::uint64_t key = pciKey(r.bus, r.device, r.function, aligned);
            if (r.write) {
                if (forcePciWriteErr != 0) {
                    rep.error = forcePciWriteErr;
                    return rep;
                }
                std::uint32_t cur = pciDwords.count(key) ? pciDwords[key] : 0u;
                const std::uint32_t mask = (r.width == 4) ? 0xFFFFFFFFu
                                         : (r.width == 2) ? 0xFFFFu : 0xFFu;
                cur = (cur & ~(mask << shift)) |
                      ((static_cast<std::uint32_t>(r.value) & mask) << shift);
                pciDwords[key] = cur;
                if (emulateSprBiosMb && r.width == 4) {
                    if (aligned == 0x8Cu) {
                        lastSprBiosMbDataIn = static_cast<std::uint32_t>(r.value);
                    } else if (aligned == 0x90u) {
                        lastSprBiosMbInterface = static_cast<std::uint32_t>(r.value);
                        lastSprBiosMbBus = r.bus;
                        lastSprBiosMbDev = r.device;
                        lastSprBiosMbFn = r.function;
                        if (sprBiosMbKeepBusy || sprBiosMbBusyRemaining > 0u) {
                            pciDwords[key] = 0x80000000u | sprBiosMbCompletion;
                        } else {
                            pciDwords[key] = sprBiosMbCompletion;
                            pciDwords[pciKey(r.bus, r.device, r.function, 0x8Cu)] = sprBiosMbRespData;
                        }
                    }
                }
                rep.value = r.value;
                return rep;
            }
            if (forcePciReadErr != 0) {
                rep.error = forcePciReadErr;
                return rep;
            }
            if (emulateSprBiosMb && r.width == 4 && aligned == 0x90u && !sprBiosMbKeepBusy) {
                if (sprBiosMbBusyRemaining > 0u) {
                    --sprBiosMbBusyRemaining;
                    rep.value = 0x80000000u | sprBiosMbCompletion;
                    return rep;
                }
                pciDwords[key] = sprBiosMbCompletion;
                pciDwords[pciKey(r.bus, r.device, r.function, 0x8Cu)] = sprBiosMbRespData;
            }
            const std::uint32_t cur = pciDwords.count(key) ? pciDwords[key] : 0u;
            const std::uint32_t mask = (r.width == 4) ? 0xFFFFFFFFu
                                     : (r.width == 2) ? 0xFFFFu : 0xFFu;
            rep.value = (cur >> shift) & mask;
            return rep;
        }

        if (r.space == Space::Memory) {
            if (r.write) {
                if (forceMemWriteErr != 0) {
                    rep.error = forceMemWriteErr;
                    return rep;
                }
                memWords[r.address] = r.value;
                rep.value = r.value;
                return rep;
            }
            if (forceMemReadErr != 0) {
                rep.error = forceMemReadErr;
                return rep;
            }
            const auto it = memWords.find(r.address);
            rep.value = (it != memWords.end()) ? it->second : 0u;
            return rep;
        }

        rep.error = -ENODEV;
        return rep;
    }

    bool mockAmdCpu = false;
    bool mockIntelCpu = false;
    unsigned cpuidCalls = 0u;

    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        ++cpuidCalls;
        CpuIdReply r;
        r.error = 0;
        if (leaf == 0u) {
            if (mockAmdCpu) {
                r.words[0] = 0x10u;
                r.words[1] = 0x68747541u; // "Auth"
                r.words[3] = 0x69746e65u; // "enti"
                r.words[2] = 0x444d4163u; // "cAMD"
            } else if (mockIntelCpu) {
                r.words[0] = 0x20u;
                r.words[1] = 0x756e6547u; // "Genu"
                r.words[3] = 0x49656e69u; // "ineI"
                r.words[2] = 0x6c65746eu; // "ntel"
            }
        }
        return r;
    }

    Backend backend(Space) const override {
        return Backend::Module;
    }
};

struct BorrowedBackend final : public HardwareBackend {
    HardwareBackend &inner;
    explicit BorrowedBackend(HardwareBackend &b) : inner(b) {}
    Reply execute(const Request &r) override { return inner.execute(r); }
    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t sub) override {
        return inner.cpuid(cpu, leaf, sub);
    }
    Backend backend(Space s) const override { return inner.backend(s); }
};

struct RunOutcome {
    int code = -1;
    unsigned factoryCalls = 0;
    std::string rawOut;
    capture_json::Json json;
};

RunOutcome invoke(MockHardwareBackend &mock, const std::vector<std::string> &args) {
    RunOutcome res;
    std::ostringstream oss;
    const BackendFactory factory = [&]() -> std::unique_ptr<HardwareBackend> {
        ++res.factoryCalls;
        return std::unique_ptr<HardwareBackend>(new BorrowedBackend(mock));
    };
    res.code = runR9D03Command(args, oss, factory);
    res.rawOut = oss.str();
    res.json = capture_json::Parser(res.rawOut, 262144u, 32768u).parse();
    assert(res.json.kind == capture_json::Json::Object);
    assert(res.json.at("schema_version").text == "1");
    return res;
}

std::string tempDirPath() {
    const char *envKeys[3] = {"TMPDIR", "TEMP", "TMP"};
    for (std::size_t i = 0; i < 3u; ++i) {
        const char *val = std::getenv(envKeys[i]);
        if (val && val[0] != '\0') return std::string(val);
    }
    return ".";
}

std::string writeTempCapture(const std::string &name, const std::string &content) {
    const std::string dir = tempDirPath();
    std::string sep = "/";
    if (!dir.empty() && (dir[dir.size() - 1u] == '/' || dir[dir.size() - 1u] == '\\')) {
        sep.clear();
    }
    const std::string path = dir + sep + name;
    std::ofstream ofs(path.c_str(), std::ios::binary | std::ios::trunc);
    assert(ofs.good());
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.close();
    assert(ofs.good());
    return path;
}

// ---------------------------------------------------------------------------
// Test 1: Exported API & exact catalog parity (14 subcommands)
// ---------------------------------------------------------------------------
void testCatalogParityAndHelp() {
    assert(isR9D03Command("r9-rw-debug"));
    assert(!isR9D03Command("r9-parity"));
    assert(!isR9D03Command("r9-vrm-monitor"));
    assert(!isR9D03Command(""));

    const R9ParityEntry *entry = findR9ParityByCliCommand("r9-rw-debug");
    assert(entry != nullptr);
    assert(entry->domain == "D03");
    assert(entry->featureId == "r9.d03.rw_debug");
    assert(entry->safety == R9WriteSafety::ExplicitApplyConfirm);
    assert(entry->cliSubcommands.size() == 14u);

    const char *help = r9D03HelpAppendix();
    assert(help != nullptr);
    const std::string helpStr(help);
    assert(helpStr.find("r9-rw-debug") != std::string::npos);
    for (std::size_t i = 0; i < entry->cliSubcommands.size(); ++i) {
        assert(helpStr.find(entry->cliSubcommands[i]) != std::string::npos);
    }
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 2: Invalid args & missing --apply gate -> exit 2, ZERO factory() calls
// ---------------------------------------------------------------------------
void testValidationAndApplyGate() {
    MockHardwareBackend mock;

    const std::vector<std::vector<std::string>> badCases = {
        {},
        {"wrong-cmd"},
        {"r9-rw-debug"},
        {"r9-rw-debug", "--json"},
        {"r9-rw-debug", "unknown-sub"},
        // Missing --apply on ALL 7 write subcommands
        {"r9-rw-debug", "msr-write", "--reg", "0x1A0", "--value", "0x1"},
        {"r9-rw-debug", "io-write", "--port", "0x80", "--value", "0x12"},
        {"r9-rw-debug", "pci-write", "--bus", "0", "--device", "0", "--function", "0", "--offset", "0x04", "--value", "0x7"},
        {"r9-rw-debug", "mem-write", "--addr", "0xFED10000", "--value", "0x1234"},
        {"r9-rw-debug", "ecram-write", "--bank", "0", "--offset", "0x10", "--value", "0xAB"},
        {"r9-rw-debug", "ocmb-write", "--cmd", "0x11", "--data", "0x1234"},
        {"r9-rw-debug", "biosmb-write", "--cmd", "0x37", "--data", "0x1234"},
        // --apply rejected on read-only subcommands
        {"r9-rw-debug", "msr-read", "--reg", "0x1A0", "--apply"},
        {"r9-rw-debug", "io-read", "--port", "0x80", "--apply"},
        {"r9-rw-debug", "pci-read", "--bus", "0", "--device", "0", "--function", "0", "--apply"},
        {"r9-rw-debug", "mem-read", "--addr", "0xFED10000", "--apply"},
        {"r9-rw-debug", "ecram-read", "--bank", "0", "--apply"},
        {"r9-rw-debug", "ocmb-read", "--cmd", "0x10", "--apply"},
        {"r9-rw-debug", "biosmb-read", "--cmd", "0x37", "--apply"},
        // MSR validation errors
        {"r9-rw-debug", "msr-read"},
        {"r9-rw-debug", "msr-read", "--reg", "0x100000000"},
        {"r9-rw-debug", "msr-read", "--reg", "0x1A0", "--cpu", "-1"},
        {"r9-rw-debug", "msr-write", "--reg", "0x1A0", "--apply"},
        {"r9-rw-debug", "msr-write", "--reg", "0x1A0", "--value", "0x1", "--edx", "0x0", "--eax", "0x1", "--apply"},
        {"r9-rw-debug", "msr-write", "--reg", "0x1A0", "--edx", "0x0", "--apply"},
        // IO validation errors
        {"r9-rw-debug", "io-read"},
        {"r9-rw-debug", "io-read", "--port", "0x10000"},
        {"r9-rw-debug", "io-read", "--port", "0xFFFF", "--width", "2"},
        {"r9-rw-debug", "io-read", "--port", "0xFFFE", "--width", "4"},
        {"r9-rw-debug", "io-read", "--port", "0x80", "--width", "8"},
        {"r9-rw-debug", "io-read", "--port", "0xFF01", "--range-scan-256"},
        {"r9-rw-debug", "io-read", "--port", "0x80", "--width", "4", "--range-scan-256"},
        {"r9-rw-debug", "io-write", "--port", "0x80", "--width", "1", "--value", "0x100", "--apply"},
        // PCI validation errors
        {"r9-rw-debug", "pci-read", "--bus", "0", "--device", "0"},
        {"r9-rw-debug", "pci-read", "--bus", "256", "--device", "0", "--function", "0"},
        {"r9-rw-debug", "pci-read", "--bus", "0", "--device", "32", "--function", "0"},
        {"r9-rw-debug", "pci-read", "--bus", "0", "--device", "0", "--function", "8"},
        {"r9-rw-debug", "pci-read", "--bus", "0", "--device", "0", "--function", "0", "--offset", "0x02", "--width", "4"},
        {"r9-rw-debug", "pci-read", "--bus", "0", "--device", "0", "--function", "0", "--offset", "0x100"},
        {"r9-rw-debug", "pci-read", "--bus", "0", "--device", "0", "--function", "0", "--width", "8"},
        {"r9-rw-debug", "pci-write", "--bus", "0", "--device", "0", "--function", "0", "--value", "0x1", "--apply"},
        {"r9-rw-debug", "pci-write", "--bus", "0", "--device", "0", "--function", "0", "--offset", "0x04", "--width", "1", "--value", "0x100", "--apply"},
        // Memory validation errors
        {"r9-rw-debug", "mem-read"},
        {"r9-rw-debug", "mem-read", "--addr", "0xFED10002", "--width", "4"},
        {"r9-rw-debug", "mem-read", "--addr", "0xFED10000", "--width", "3"},
        {"r9-rw-debug", "mem-read", "--addr", "0xFFFFFFFFFFFFFFFC", "--offset", "0x10"},
        {"r9-rw-debug", "mem-write", "--addr", "0xFED10000", "--width", "4", "--value", "0x100000000", "--apply"},
        {"r9-rw-debug", "mem-write", "--addr", "0xFED10004", "--value", "0x100000000", "--apply"},
        // EC RAM validation errors
        {"r9-rw-debug", "ecram-read", "--bank", "256"},
        {"r9-rw-debug", "ecram-write", "--bank", "0", "--value", "0x55", "--apply"},
        {"r9-rw-debug", "ecram-write", "--bank", "0", "--offset", "0x10", "--value", "0x100", "--apply"},
        // OCMB validation errors
        {"r9-rw-debug", "ocmb-read"},
        {"r9-rw-debug", "ocmb-read", "--cmd", "0x100"},
        {"r9-rw-debug", "ocmb-read", "--cmd", "0x10", "--gnr", "--spr"},
        {"r9-rw-debug", "ocmb-read", "--cmd", "0x10", "--gnr", "--param", "0x20"},
        {"r9-rw-debug", "ocmb-read", "--cmd", "0x10", "--gnr", "--param2", "0x2000"},
        {"r9-rw-debug", "ocmb-read", "--cmd", "0x10", "--param", "0x0", "--param1", "0x0"},
        {"r9-rw-debug", "ocmb-write", "--cmd", "0x11", "--data", "0x1", "--value", "0x1", "--apply"},
        {"r9-rw-debug", "ocmb-write", "--cmd", "0x11", "--apply"},
        // BIOSMB validation errors
        {"r9-rw-debug", "biosmb-read"},
        {"r9-rw-debug", "biosmb-read", "--cmd", "0x100"},
        {"r9-rw-debug", "biosmb-read", "--gnr", "--spr", "--cmd", "0x37"},
        {"r9-rw-debug", "biosmb-read", "--cmd", "0x37", "--param", "0x0", "--param1", "0x1"},
        {"r9-rw-debug", "biosmb-write", "--gnr", "--spr", "--cmd", "0x37", "--data", "0x1", "--apply"},
        {"r9-rw-debug", "biosmb-write", "--cmd", "0x37", "--data", "0x1", "--value", "0x2", "--apply"},
        {"r9-rw-debug", "biosmb-write", "--cmd", "0x37", "--apply"},
        // Extra positional / unknown option
        {"r9-rw-debug", "msr-read", "--reg", "0x1A0", "extra"},
        {"r9-rw-debug", "msr-read", "--reg", "0x1A0", "--bogus"}
    };

    for (std::size_t i = 0; i < badCases.size(); ++i) {
        const RunOutcome r = invoke(mock, badCases[i]);
        if (r.code != 2 || r.factoryCalls != 0u) {
            std::cerr << "Case " << i << " unexpected code=" << r.code
                      << " factoryCalls=" << r.factoryCalls << " out=" << r.rawOut;
        }
        assert(r.code == 2);
        assert(r.factoryCalls == 0u);
        assert(r.json.at("ok").text == "false");
        assert(r.json.at("error").text == std::to_string(-EINVAL));
    }
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 3: msr-read & msr-write (live mock + error propagation)
// ---------------------------------------------------------------------------
void testMsrLive() {
    MockHardwareBackend mock;
    mock.msrs[MockHardwareBackend::msrKey(3u, 0x1A0u)] = 0x0000000A12345678ULL;

    const RunOutcome rd = invoke(mock, {"r9-rw-debug", "msr-read", "--cpu", "3", "--reg", "0x1A0"});
    assert(rd.code == 0 && rd.factoryCalls == 1u);
    assert(rd.json.at("ok").text == "true");
    const auto &rdData = rd.json.at("data");
    assert(rdData.at("subcommand").text == "msr-read");
    assert(rdData.at("hardware_accessed").text == "true");
    assert(rdData.at("value").text == "0x0000000a12345678");
    assert(rdData.at("edx").text == "0x0000000a");
    assert(rdData.at("eax").text == "0x12345678");

    const RunOutcome wr1 = invoke(mock, {
        "r9-rw-debug", "msr-write", "--cpu", "3", "--reg", "0x1A0",
        "--value", "0x0000000BBEEF0001", "--apply"
    });
    assert(wr1.code == 0 && wr1.factoryCalls == 1u);
    assert(wr1.json.at("data").at("applied").text == "true");
    assert(mock.msrs[MockHardwareBackend::msrKey(3u, 0x1A0u)] == 0x0000000BBEEF0001ULL);

    const RunOutcome wr2 = invoke(mock, {
        "r9-rw-debug", "msr-write", "--cpu", "3", "--reg", "0x1A0",
        "--edx", "0x11223344", "--eax", "0x55667788", "--apply"
    });
    assert(wr2.code == 0 && wr2.factoryCalls == 1u);
    assert(mock.msrs[MockHardwareBackend::msrKey(3u, 0x1A0u)] == 0x1122334455667788ULL);

    mock.forceMsrReadErr = -EIO;
    const RunOutcome rdErr = invoke(mock, {"r9-rw-debug", "msr-read", "--cpu", "3", "--reg", "0x1A0"});
    assert(rdErr.code == 3 && rdErr.json.at("error").text == std::to_string(-EIO));
    mock.forceMsrReadErr = 0;

    mock.forceMsrWriteErr = -EPERM;
    const RunOutcome wrErr = invoke(mock, {
        "r9-rw-debug", "msr-write", "--cpu", "3", "--reg", "0x1A0", "--value", "0x1", "--apply"
    });
    assert(wrErr.code == 3 && wrErr.json.at("error").text == std::to_string(-EPERM));
    mock.forceMsrWriteErr = 0;
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 4: io-read & io-write (1/2/4B + single-port default + opt-in scan)
// ---------------------------------------------------------------------------
void testIoLive() {
    MockHardwareBackend mock;
    mock.ioPorts[0x80u] = 0x12345678u;
    mock.ioPorts[0x82u] = 0xABCDu;

    // Default safe single-port word read (NO speculative 256-port scan)
    mock.log.clear();
    const RunOutcome rdW = invoke(mock, {"r9-rw-debug", "io-read", "--port", "0x80"});
    assert(rdW.code == 0 && rdW.factoryCalls == 1u);
    assert(rdW.json.at("data").at("value").text == "0x5678");
    assert(rdW.json.at("data").at("ports_read").text == "1");
    assert(mock.log.size() == 1u);

    // Byte read & 32-bit DWORD read
    const RunOutcome rdB = invoke(mock, {"r9-rw-debug", "io-read", "--port", "0x80", "--width", "1"});
    assert(rdB.code == 0 && rdB.json.at("data").at("value").text == "0x78");

    const RunOutcome rdD = invoke(mock, {"r9-rw-debug", "io-read", "--port", "0x80", "--width", "4"});
    assert(rdD.code == 0 && rdD.json.at("data").at("value").text == "0x12345678");

    // Opt-in 256-byte range scan
    const RunOutcome rdScan = invoke(mock, {"r9-rw-debug", "io-read", "--port", "0x80", "--width", "2", "--range-scan-256"});
    assert(rdScan.code == 0 && rdScan.json.at("data").at("ports_read").text == "128");

    // Writes (1, 2, 4 bytes)
    const RunOutcome wrB = invoke(mock, {"r9-rw-debug", "io-write", "--port", "0x80", "--width", "1", "--value", "0xAB", "--apply"});
    assert(wrB.code == 0 && mock.ioPorts[0x80u] == 0xABu);

    const RunOutcome wrW = invoke(mock, {"r9-rw-debug", "io-write", "--port", "0x80", "--width", "2", "--value", "0xBEEF", "--apply"});
    assert(wrW.code == 0 && mock.ioPorts[0x80u] == 0xBEEFu);

    const RunOutcome wrD = invoke(mock, {"r9-rw-debug", "io-write", "--port", "0x80", "--width", "4", "--value", "0xDEADBEEF", "--apply"});
    assert(wrD.code == 0 && mock.ioPorts[0x80u] == 0xDEADBEEFu);

    mock.forceIoWriteErr = -EACCES;
    const RunOutcome wrErr = invoke(mock, {"r9-rw-debug", "io-write", "--port", "0x80", "--value", "0x1", "--apply"});
    assert(wrErr.code == 3 && wrErr.json.at("error").text == std::to_string(-EACCES));
    mock.forceIoWriteErr = 0;
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 5: pci-read & pci-write (4B via R84RwPciController + 1B/2B)
// ---------------------------------------------------------------------------
void testPciLive() {
    MockHardwareBackend mock;
    mock.pciDwords[MockHardwareBackend::pciKey(0u, 2u, 0u, 0x00u)] = 0x56A08086u;
    mock.pciDwords[MockHardwareBackend::pciKey(0u, 2u, 0u, 0x48u)] = 0xFED10001u;

    const RunOutcome rd4 = invoke(mock, {
        "r9-rw-debug", "pci-read", "--bus", "0", "--device", "2", "--function", "0", "--offset", "0x48"
    });
    assert(rd4.code == 0 && rd4.factoryCalls == 1u);
    assert(rd4.json.at("data").at("value").text == "0xfed10001");
    assert(rd4.json.at("data").at("dwords_read").text == "64");

    const RunOutcome rd2 = invoke(mock, {
        "r9-rw-debug", "pci-read", "--bus", "0", "--device", "2", "--function", "0",
        "--offset", "0x02", "--width", "2"
    });
    assert(rd2.code == 0 && rd2.json.at("data").at("value").text == "0x56a0");

    const RunOutcome rd1 = invoke(mock, {
        "r9-rw-debug", "pci-read", "--bus", "0", "--device", "2", "--function", "0",
        "--offset", "0x01", "--width", "1"
    });
    assert(rd1.code == 0 && rd1.json.at("data").at("value").text == "0x80");

    const RunOutcome wr4 = invoke(mock, {
        "r9-rw-debug", "pci-write", "--bus", "0", "--device", "2", "--function", "0",
        "--offset", "0x04", "--value", "0x00100007", "--apply"
    });
    assert(wr4.code == 0 && mock.pciDwords[MockHardwareBackend::pciKey(0u, 2u, 0u, 0x04u)] == 0x00100007u);

    const RunOutcome wr2 = invoke(mock, {
        "r9-rw-debug", "pci-write", "--bus", "0", "--device", "2", "--function", "0",
        "--offset", "0x06", "--width", "2", "--value", "0x0020", "--apply"
    });
    assert(wr2.code == 0 && mock.pciDwords[MockHardwareBackend::pciKey(0u, 2u, 0u, 0x04u)] == 0x00200007u);

    mock.forcePciReadErr = -ENODEV;
    const RunOutcome rdErr = invoke(mock, {
        "r9-rw-debug", "pci-read", "--bus", "0", "--device", "2", "--function", "0", "--offset", "0x00"
    });
    assert(rdErr.code == 3 && rdErr.json.at("error").text == std::to_string(-ENODEV));
    mock.forcePciReadErr = 0;
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 6: mem-read & mem-write (phys-0 guard + 1/2/4/8B + full 64-bit write)
// ---------------------------------------------------------------------------
void testMemLive() {
    MockHardwareBackend mock;
    mock.memWords[0xFED10000ULL] = 0xCAFEBABEu;
    mock.memWords[0xFED10008ULL] = 0x1122334455667788ULL;

    // Physical address 0x0 MUST be blocked by default with ZERO factory() calls!
    const RunOutcome blkRead = invoke(mock, {"r9-rw-debug", "mem-read", "--addr", "0x0"});
    assert(blkRead.code == 3 && blkRead.factoryCalls == 0u);
    assert(blkRead.json.at("error").text == std::to_string(-EACCES));

    const RunOutcome blkWrite = invoke(mock, {"r9-rw-debug", "mem-write", "--addr", "0x0", "--value", "0x1", "--apply"});
    assert(blkWrite.code == 3 && blkWrite.factoryCalls == 0u);
    assert(blkWrite.json.at("error").text == std::to_string(-EACCES));

    // 4-byte read via R84RwMemoryController
    const RunOutcome rd4 = invoke(mock, {"r9-rw-debug", "mem-read", "--addr", "0xFED10000", "--width", "4"});
    assert(rd4.code == 0 && rd4.factoryCalls == 1u);
    assert(rd4.json.at("data").at("value").text == "0xcafebabe");
    assert(rd4.json.at("data").at("dwords_read").text == "64");

    // 8-byte read with base + offset
    const RunOutcome rd8 = invoke(mock, {
        "r9-rw-debug", "mem-read", "--addr", "0xFED10000", "--offset", "0x8", "--width", "8"
    });
    assert(rd8.code == 0 && rd8.json.at("data").at("value").text == "0x1122334455667788");

    // 64-bit write via R84RwMemoryController: preserves base+offset AND upper 32 bits!
    const RunOutcome wr8 = invoke(mock, {
        "r9-rw-debug", "mem-write", "--addr", "0xFED10000", "--offset", "0x10",
        "--value", "0xAABBCCDD11223344", "--apply"
    });
    assert(wr8.code == 0 && wr8.factoryCalls == 1u);
    assert(wr8.json.at("data").at("phys_addr").text == "0x00000000fed10010");
    assert(wr8.json.at("data").at("width").text == "8");
    assert(wr8.json.at("data").at("value").text == "0xaabbccdd11223344");
    assert(mock.memWords[0xFED10010ULL] == 0xAABBCCDD11223344ULL);
    assert(mock.memWords.count(0x0ULL) == 0u);

    // 1-byte and 2-byte MMIO writes
    const RunOutcome wr1 = invoke(mock, {
        "r9-rw-debug", "mem-write", "--addr", "0xFED10021", "--width", "1", "--value", "0x5A", "--apply"
    });
    assert(wr1.code == 0 && mock.memWords[0xFED10021ULL] == 0x5Au);

    const RunOutcome wr2 = invoke(mock, {
        "r9-rw-debug", "mem-write", "--addr", "0xFED10022", "--width", "2", "--value", "0xBEEF", "--apply"
    });
    assert(wr2.code == 0 && mock.memWords[0xFED10022ULL] == 0xBEEFu);

    mock.forceMemWriteErr = -EIO;
    const RunOutcome wrErr = invoke(mock, {
        "r9-rw-debug", "mem-write", "--addr", "0xFED10000", "--value", "0x1234", "--apply"
    });
    assert(wrErr.code == 3 && wrErr.json.at("error").text == std::to_string(-EIO));
    mock.forceMemWriteErr = 0;
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 7: ecram-read & ecram-write (real R84RwEcRamController + EC arbitration)
// ---------------------------------------------------------------------------
void testEcRamLive() {
    MockHardwareBackend mock;
    mock.ecRam[MockHardwareBackend::ecKey(3u, 0x12u)] = 0xABu;

    const RunOutcome rd = invoke(mock, {"r9-rw-debug", "ecram-read", "--bank", "3", "--offset", "0x12"});
    assert(rd.code == 0 && rd.factoryCalls == 1u);
    assert(rd.json.at("data").at("value").text == "0xab");
    assert(rd.json.at("data").at("bytes_read").text == "256");
    assert(rd.json.at("data").at("arbitrated").text == "true");
    assert(mock.ecStopCount == 1u && mock.ecStartCount == 1u);

    const RunOutcome wr = invoke(mock, {
        "r9-rw-debug", "ecram-write", "--bank", "3", "--offset", "0x12", "--value", "0xCD", "--apply"
    });
    assert(wr.code == 0 && wr.factoryCalls == 1u);
    assert(wr.json.at("data").at("applied").text == "true");
    assert(wr.json.at("data").at("arbitrated").text == "true");
    assert(mock.ecRam[MockHardwareBackend::ecKey(3u, 0x12u)] == 0xCDu);
    assert(mock.ecStopCount == 2u && mock.ecStartCount == 2u);

    // Confirm readback matches written byte
    const RunOutcome rd2 = invoke(mock, {"r9-rw-debug", "ecram-read", "--bank", "3", "--offset", "0x12"});
    assert(rd2.code == 0 && rd2.json.at("data").at("value").text == "0xcd");

    // Confirm startEc() resume error propagates cleanly
    mock.failOnStartEc = -EIO;
    const RunOutcome wrResumeErr = invoke(mock, {
        "r9-rw-debug", "ecram-write", "--bank", "3", "--offset", "0x12", "--value", "0xEE", "--apply"
    });
    assert(wrResumeErr.code == 3 && wrResumeErr.json.at("error").text == std::to_string(-EIO));
    assert(wrResumeErr.json.at("data").at("resume_error").text == std::to_string(-EIO));
    mock.failOnStartEc = 0;
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 8: ocmb-read & ocmb-write (Client + --gnr + --nvl + completion decode)
// ---------------------------------------------------------------------------
void testOcmbLive() {
    MockHardwareBackend mock;
    mock.ocmbCompletion = 0x00u;
    mock.ocmbRespData = 0xCAFEBABEu;

    // Client OCMB read: EDX = 0x80000000 | 0x10 | (0x02 << 8) | (0x03 << 16) = 0x80030210
    const RunOutcome rdClient = invoke(mock, {
        "r9-rw-debug", "ocmb-read", "--cpu", "1", "--cmd", "0x10", "--param", "0x02", "--param2", "0x03"
    });
    assert(rdClient.code == 0 && rdClient.factoryCalls == 1u);
    assert(rdClient.json.at("data").at("controller").text == "rw_ocmb");
    assert(rdClient.json.at("data").at("variant").text == "client");
    assert(rdClient.json.at("data").at("encoded_edx").text == "0x80030210");
    assert(rdClient.json.at("data").at("data").text == "0xcafebabe");
    assert(rdClient.json.at("data").at("completion_name").text == "SUCCESS");

    // GNR OCMB read via --gnr: EDX = 0x80000000 | 0x10 | (0x04 << 8) | (0x123 << 13) = 0x80246410
    const RunOutcome rdGnr = invoke(mock, {
        "r9-rw-debug", "ocmb-read", "--cpu", "2", "--gnr",
        "--cmd", "0x10", "--param", "0x04", "--param2", "0x123"
    });
    assert(rdGnr.code == 0 && rdGnr.factoryCalls == 1u);
    assert(rdGnr.json.at("data").at("controller").text == "rw_ocmb_gnr");
    assert(rdGnr.json.at("data").at("variant").text == "gnr_sp");
    assert(rdGnr.json.at("data").at("gnr").text == "true");
    assert(rdGnr.json.at("data").at("encoded_edx").text == "0x80246410");

    // GNR OCMB write with --apply + non-zero completion code decoded
    mock.ocmbCompletion = 0x01u; // OC_LOCKED
    const RunOutcome wrGnr = invoke(mock, {
        "r9-rw-debug", "ocmb-write", "--cpu", "2", "--gnr",
        "--cmd", "0x11", "--param1", "0x02", "--param2", "0x05",
        "--data", "0x00112233", "--apply"
    });
    assert(wrGnr.code == 0 && wrGnr.factoryCalls == 1u);
    assert(wrGnr.json.at("data").at("applied").text == "true");
    assert(wrGnr.json.at("data").at("completion_name").text == "OC_LOCKED");
    const std::uint32_t expectedEdx = 0x80000000u | 0x11u | (0x02u << 8u) | (0x05u << 13u);
    assert(mock.lastOcmbRequest ==
           ((static_cast<std::uint64_t>(expectedEdx) << 32u) | 0x00112233u));

    // Bus error propagation
    mock.forceMsrWriteErr = -EIO;
    const RunOutcome errOut = invoke(mock, {
        "r9-rw-debug", "ocmb-read", "--cmd", "0x10", "--param", "0x0"
    });
    assert(errOut.code == 3 && errOut.json.at("error").text == std::to_string(-EIO));
    mock.forceMsrWriteErr = 0;
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 9: biosmb-read & biosmb-write (MSR 0x607/608 + GNR PCIe propagation)
// ---------------------------------------------------------------------------
void testBiosMbLive() {
    MockHardwareBackend mock;
    mock.biosMbCompletion = 0x00u;
    mock.biosMbRespData = 0x55AA7788u;

    const RunOutcome rd = invoke(mock, {
        "r9-rw-debug", "biosmb-read", "--cpu", "0", "--cmd", "0x37", "--param", "0x04", "--param2", "0x01"
    });
    assert(rd.code == 0 && rd.factoryCalls == 1u);
    assert(rd.json.at("data").at("transport").text == "msr_607_608");
    assert(rd.json.at("data").at("encoded_interface").text == "0x80010437");
    assert(rd.json.at("data").at("response_data").text == "0x55aa7788");
    assert(rd.json.at("data").at("completion_name").text == "SUCCESS");
    assert(mock.lastBiosMbInterface == 0x80010437u);

    const RunOutcome wr = invoke(mock, {
        "r9-rw-debug", "biosmb-write", "--cpu", "0", "--cmd", "0x37", "--param", "0x05", "--param2", "0x00",
        "--data", "0xCAFE1234", "--apply"
    });
    assert(wr.code == 0 && wr.factoryCalls == 1u);
    assert(wr.json.at("data").at("applied").text == "true");
    assert(mock.lastBiosMbDataIn == 0xCAFE1234u);
    assert(mock.lastBiosMbInterface == 0x80000537u);

    // Live --gnr routes through GNR-SP Punit PCIe 0x194; HardwareService enforces 256B legacy PCI ABI -> -EINVAL
    const RunOutcome gnrLive = invoke(mock, {
        "r9-rw-debug", "biosmb-read", "--gnr", "--cmd", "0x37", "--param", "0x00"
    });
    assert(gnrLive.code == 3 && gnrLive.factoryCalls == 1u);
    assert(gnrLive.json.at("error").text == std::to_string(-EINVAL));
    assert(gnrLive.json.at("data").at("transport").text == "gnr_sp_punit_pcie");

    // Live --spr when 8086:3259 is absent -> -ENODEV
    {
        MockHardwareBackend sprAbsent;
        sprAbsent.mockIntelCpu = true;
        const RunOutcome noSpr = invoke(sprAbsent, {
            "r9-rw-debug", "biosmb-read", "--spr", "--cmd", "0x01"
        });
        assert(noSpr.code == 3 && noSpr.factoryCalls == 1u);
        assert(noSpr.json.at("error").text == std::to_string(-ENODEV));
        assert(noSpr.json.at("data").at("transport").text == "spr_pcu_cr1_pci");
        assert(noSpr.json.at("data").at("spr").text == "true");
        assert(noSpr.json.at("data").at("auto_discovered").text == "false");
        assert(noSpr.rawOut.find("8086:3259") != std::string::npos);
    }

    // Live --spr auto-discovered on non-hardcoded bus 0x7F (multi-poll RUN_BUSY clear)
    {
        MockHardwareBackend sprMock;
        sprMock.mockIntelCpu = true;
        sprMock.emulateSprBiosMb = true;
        sprMock.sprBiosMbBusyRemaining = 2u;
        sprMock.sprBiosMbCompletion = 0x00u;
        sprMock.sprBiosMbRespData = 0xDEADC0DEu;
        sprMock.pciDwords[MockHardwareBackend::pciKey(0x7Fu, 30u, 1u, 0x00u)] = 0x32598086u;

        const RunOutcome sprRd = invoke(sprMock, {
            "r9-rw-debug", "biosmb-read", "--spr", "--cmd", "0x01", "--param", "0x02", "--param2", "0x03"
        });
        assert(sprRd.code == 0 && sprRd.factoryCalls == 1u);
        assert(sprRd.json.at("data").at("transport").text == "spr_pcu_cr1_pci");
        assert(sprRd.json.at("data").at("spr").text == "true");
        assert(sprRd.json.at("data").at("gnr").text == "false");
        assert(sprRd.json.at("data").at("auto_discovered").text == "true");
        assert(sprRd.json.at("data").at("bus").text == "127");
        assert(sprRd.json.at("data").at("device").text == "30");
        assert(sprRd.json.at("data").at("function").text == "1");
        assert(sprRd.json.at("data").at("encoded_interface").text == "0x80030201");
        assert(sprRd.json.at("data").at("response_data").text == "0xdeadc0de");
        assert(sprRd.json.at("data").at("completion_name").text == "SUCCESS");
        assert(sprRd.json.at("data").at("busy_polls").text == "3");
        assert(sprMock.lastSprBiosMbBus == 0x7Fu && sprMock.lastSprBiosMbDev == 30u && sprMock.lastSprBiosMbFn == 1u);
        assert(sprMock.lastSprBiosMbInterface == 0x80030201u);

        // Live --spr write auto-discovered on bus 0xFF
        sprMock.pciDwords.clear();
        sprMock.pciDwords[MockHardwareBackend::pciKey(0xFFu, 30u, 1u, 0x00u)] = 0x32598086u;
        sprMock.sprBiosMbBusyRemaining = 0u;
        sprMock.sprBiosMbCompletion = 0x06u; // LOCKED
        const RunOutcome sprWr = invoke(sprMock, {
            "r9-rw-debug", "biosmb-write", "--spr", "--cmd", "0x37", "--param", "0x01",
            "--data", "0xCAFE5678", "--apply"
        });
        assert(sprWr.code == 0 && sprWr.factoryCalls == 1u);
        assert(sprWr.json.at("data").at("transport").text == "spr_pcu_cr1_pci");
        assert(sprWr.json.at("data").at("spr").text == "true");
        assert(sprWr.json.at("data").at("auto_discovered").text == "true");
        assert(sprWr.json.at("data").at("bus").text == "255");
        assert(sprWr.json.at("data").at("applied").text == "true");
        assert(sprWr.json.at("data").at("completion_name").text == "LOCKED");
        assert(sprMock.lastSprBiosMbDataIn == 0xCAFE5678u);
        assert(sprMock.lastSprBiosMbInterface == 0x80000137u);
        assert(sprMock.lastSprBiosMbBus == 0xFFu);

        // Explicit --bus override bypasses discovery (auto_discovered: false)
        sprMock.pciDwords.clear();
        sprMock.sprBiosMbCompletion = 0x00u;
        sprMock.sprBiosMbRespData = 0x11223344u;
        const RunOutcome sprExplicit = invoke(sprMock, {
            "r9-rw-debug", "biosmb-read", "--spr", "--bus", "63", "--device", "30", "--function", "1",
            "--cmd", "0x01"
        });
        assert(sprExplicit.code == 0 && sprExplicit.factoryCalls == 1u);
        assert(sprExplicit.json.at("data").at("auto_discovered").text == "false");
        assert(sprExplicit.json.at("data").at("bus").text == "63");
        assert(sprExplicit.json.at("data").at("response_data").text == "0x11223344");
        assert(sprMock.lastSprBiosMbBus == 63u);

        // Stuck RUN_BUSY -> -ETIMEDOUT
        sprMock.sprBiosMbKeepBusy = true;
        const RunOutcome sprTo = invoke(sprMock, {
            "r9-rw-debug", "biosmb-read", "--spr", "--bus", "63", "--cmd", "0x01"
        });
        assert(sprTo.code == 3 && sprTo.factoryCalls == 1u);
        assert(sprTo.json.at("error").text == std::to_string(-ETIMEDOUT));
        assert(sprTo.json.at("data").at("transport").text == "spr_pcu_cr1_pci");
    }

    // Null backend propagation
    std::ostringstream nullOut;
    const int nullRc = runR9D03Command(
        {"r9-rw-debug", "biosmb-read", "--cmd", "0x37"}, nullOut, BackendFactory());
    assert(nullRc == 3);
    assert(nullOut.str().find("\"error\":-19") != std::string::npos); // -ENODEV
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 10: Offline --capture FILE replay (ZERO factory() calls!)
// ---------------------------------------------------------------------------
void testOfflineCaptureReplay() {
    MockHardwareBackend mock;

    // 1. Full schema=1 capture envelope for msr-read
    const std::string pMsr = writeTempCapture(
        "r9_d03_test_msr.json",
        "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-msr\",\"pci_vendor\":32902,"
        "\"inputs\":{\"logical_cpus\":[0,2],\"msr_hex\":\"1A0\",\"combo_index\":2,"
        "\"core_values_hex\":[\"11\",\"22222222\"]}}");
    const RunOutcome cMsr = invoke(mock, {"r9-rw-debug", "msr-read", "--capture", pMsr});
    std::remove(pMsr.c_str());
    assert(cMsr.code == 0 && cMsr.factoryCalls == 0u);
    assert(cMsr.json.at("data").at("offline").text == "true");
    assert(cMsr.json.at("data").at("hardware_accessed").text == "false");
    assert(cMsr.json.at("data").at("panel").text == "rw_msr");
    assert(cMsr.rawOut.find("22222222") != std::string::npos);

    // 2. Raw S01 inputs JSON for mem-write simulation with --apply
    const std::string pMem = writeTempCapture(
        "r9_d03_test_mem.json",
        "{\"address_hex\":\"FED10000\",\"offset_hex\":\"8\"}");
    const RunOutcome cMem = invoke(mock, {
        "r9-rw-debug", "mem-write", "--capture", pMem, "--value", "0x1122334455667788", "--apply"
    });
    std::remove(pMem.c_str());
    assert(cMem.code == 0 && cMem.factoryCalls == 0u);
    assert(cMem.json.at("data").at("simulated_write").text == "true");
    assert(cMem.rawOut.find("0xFED10008") != std::string::npos);
    assert(cMem.rawOut.find("0x1122334455667788") != std::string::npos);

    // 3. Offline GNR-SP BIOS MB capture replay (--gnr)
    const std::string pBios = writeTempCapture(
        "r9_d03_test_biosmb.json",
        "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-biosmb\",\"pci_vendor\":32902,"
        "\"inputs\":{\"is_gnr_sp\":true,\"cmd_hex\":\"37\",\"param1_hex\":\"0\",\"param2_hex\":\"0\","
        "\"completion_code\":0,\"response_data_hex\":\"55AA\"}}");
    const RunOutcome cBios = invoke(mock, {"r9-rw-debug", "biosmb-read", "--gnr", "--capture", pBios});
    assert(cBios.code == 0 && cBios.factoryCalls == 0u);
    assert(cBios.rawOut.find("Completion Code 0x0: SUCCESS") != std::string::npos);

    // 3b. Offline SPR PCU CR1 BIOS MB capture replay (--spr, is_spr: true)
    const std::string pSprBios = writeTempCapture(
        "r9_d03_test_spr_biosmb.json",
        "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-biosmb\",\"pci_vendor\":32902,"
        "\"inputs\":{\"is_spr\":true,\"cmd_hex\":\"01\",\"param1_hex\":\"0\",\"param2_hex\":\"0\","
        "\"completion_code\":0,\"response_data_hex\":\"13572468\"}}");
    const RunOutcome cSprBios = invoke(mock, {"r9-rw-debug", "biosmb-read", "--spr", "--capture", pSprBios});
    std::remove(pSprBios.c_str());
    assert(cSprBios.code == 0 && cSprBios.factoryCalls == 0u);
    assert(cSprBios.rawOut.find("Completion Code 0x0: SUCCESS") != std::string::npos);
    assert(cSprBios.rawOut.find("13572468") != std::string::npos);

    // 4. Mismatched action rejected cleanly with ZERO factory calls
    const RunOutcome cMismatch = invoke(mock, {"r9-rw-debug", "ecram-read", "--capture", pBios});
    std::remove(pBios.c_str());
    assert(cMismatch.code == 3 && cMismatch.factoryCalls == 0u);
    assert(cMismatch.json.at("error").text == std::to_string(-EINVAL));

    // 5. F-05 regression: JSON Number-as-Hex type confusion rejected with ZERO factory calls
    {
        const std::string pBadNum = writeTempCapture(
            "r9_d03_test_f05_num_hex.json",
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-ioport\",\"pci_vendor\":32902,"
            "\"inputs\":{\"port_hex\":\"80\",\"port_value_hex\":80}}");
        const RunOutcome cBadNum = invoke(mock, {"r9-rw-debug", "io-read", "--capture", pBadNum});
        std::remove(pBadNum.c_str());
        assert(cBadNum.code != 0 && cBadNum.factoryCalls == 0u);
    }

    // 6. Non-existent capture file fails with -ENOENT and ZERO factory calls
    const RunOutcome cMissing = invoke(mock, {
        "r9-rw-debug", "io-read", "--capture", tempDirPath() + "/r9_d03_nonexistent_capture_404.json"
    });
    assert(cMissing.code == 3 && cMissing.factoryCalls == 0u);
    assert(cMissing.json.at("error").text == std::to_string(-ENOENT));
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 11: Intel-Only Live -ENODEV Guards on AuthenticAMD (OCMB & BIOSMB)
//   - ocmb-read / ocmb-write / biosmb-read / biosmb-write refuse with -ENODEV
//     and ZERO MSR/PCI/IO/MMIO ops on AuthenticAMD.
//   - Raw primitives (msr/io/pci/mem/ecram) remain 100% vendor-agnostic!
// ---------------------------------------------------------------------------
void testIntelOnlyAmdGuards() {
    // 1. AuthenticAMD refuses all live OCMB & BIOSMB subcommands with 0 HW ops
    {
        MockHardwareBackend mock;
        mock.mockAmdCpu = true;

        const std::vector<std::vector<std::string>> intelOnlyCases = {
            {"r9-rw-debug", "ocmb-read", "--cmd", "0x10", "--param", "0x00"},
            {"r9-rw-debug", "ocmb-read", "--gnr", "--cmd", "0x10", "--param", "0x02", "--param2", "0x201"},
            {"r9-rw-debug", "ocmb-read", "--nvl", "--cmd", "0x10", "--param", "0x00"},
            {"r9-rw-debug", "ocmb-write", "--cmd", "0x11", "--param", "0x00", "--data", "0x1234", "--apply"},
            {"r9-rw-debug", "biosmb-read", "--cmd", "0x37", "--param", "0x00"},
            {"r9-rw-debug", "biosmb-read", "--gnr", "--cmd", "0x37", "--param", "0x00"},
            {"r9-rw-debug", "biosmb-read", "--spr", "--cmd", "0x01", "--param", "0x00"},
            {"r9-rw-debug", "biosmb-write", "--cmd", "0x37", "--param", "0x05", "--data", "0xCAFE", "--apply"},
            {"r9-rw-debug", "biosmb-write", "--gnr", "--cmd", "0x37", "--param", "0x05", "--data", "0xCAFE", "--apply"},
            {"r9-rw-debug", "biosmb-write", "--spr", "--cmd", "0x01", "--param", "0x00", "--data", "0xCAFE", "--apply"}
        };

        for (std::size_t i = 0; i < intelOnlyCases.size(); ++i) {
            mock.log.clear();
            mock.cpuidCalls = 0u;
            const RunOutcome r = invoke(mock, intelOnlyCases[i]);
            assert(r.code == 3 && r.factoryCalls == 1u);
            assert(r.json.at("error").text == std::to_string(-ENODEV));
            assert(r.json.at("data").at("hardware_accessed").text == "false");
            assert(r.rawOut.find("AuthenticAMD") != std::string::npos);
            assert(mock.cpuidCalls >= 1u);
            assert(mock.log.empty()); // STRICT: 0 MSR 0x150/0x607/0x608 or PCI ops!
        }

        // Offline --capture on AMD still works with ZERO factory calls
        const std::string pOcmb = writeTempCapture(
            "r9_d03_amd_ocmb_cap.json",
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-ocmb\",\"pci_vendor\":32902,"
            "\"inputs\":{\"cmd_hex\":\"10\",\"param1_hex\":\"0\",\"param2_hex\":\"0\","
            "\"completion_code\":0,\"response_data_hex\":\"1234\"}}");
        const RunOutcome cCap = invoke(mock, {"r9-rw-debug", "ocmb-read", "--capture", pOcmb});
        std::remove(pOcmb.c_str());
        assert(cCap.code == 0 && cCap.factoryCalls == 0u);

        // Missing --apply still rejected BEFORE acquiring hardware on AMD
        const RunOutcome noApply = invoke(mock, {
            "r9-rw-debug", "ocmb-write", "--cmd", "0x11", "--data", "0x1234"
        });
        assert(noApply.code == 2 && noApply.factoryCalls == 0u);

        // Raw vendor-agnostic debug primitives STILL work 100% on AuthenticAMD!
        mock.msrs[MockHardwareBackend::msrKey(0u, 0xC0010293u)] = 0x11223344ULL;
        const RunOutcome msrRd = invoke(mock, {"r9-rw-debug", "msr-read", "--cpu", "0", "--reg", "0xC0010293"});
        assert(msrRd.code == 0);

        mock.ioPorts[0x80u] = 0x5Au;
        const RunOutcome ioRd = invoke(mock, {"r9-rw-debug", "io-read", "--port", "0x80", "--width", "1"});
        assert(ioRd.code == 0);

        mock.pciDwords[MockHardwareBackend::pciKey(0u, 0u, 0u, 0u)] = 0x14d81022u;
        const RunOutcome pciRd = invoke(mock, {
            "r9-rw-debug", "pci-read", "--bus", "0", "--device", "0", "--function", "0", "--offset", "0x0"
        });
        assert(pciRd.code == 0);

        mock.memWords[0xFED80000ULL] = 0xDEADBEEFu;
        const RunOutcome memRd = invoke(mock, {"r9-rw-debug", "mem-read", "--addr", "0xFED80000"});
        assert(memRd.code == 0);

        mock.ecRam[MockHardwareBackend::ecKey(2u, 0x0Bu)] = 0x77u;
        const RunOutcome ecRd = invoke(mock, {"r9-rw-debug", "ecram-read", "--bank", "2", "--offset", "0x0B"});
        assert(ecRd.code == 0);
    }

    // 2. GenuineIntel host succeeds normally on OCMB & BIOSMB
    {
        MockHardwareBackend mock;
        mock.mockIntelCpu = true;
        const RunOutcome oRd = invoke(mock, {"r9-rw-debug", "ocmb-read", "--cmd", "0x10"});
        assert(oRd.code == 0);
        const RunOutcome oWr = invoke(mock, {
            "r9-rw-debug", "ocmb-write", "--cmd", "0x11", "--data", "0x0000CAFE", "--apply"
        });
        assert(oWr.code == 0);
        const RunOutcome bRd = invoke(mock, {"r9-rw-debug", "biosmb-read", "--cmd", "0x37"});
        assert(bRd.code == 0);
        const RunOutcome bWr = invoke(mock, {
            "r9-rw-debug", "biosmb-write", "--cmd", "0x37", "--data", "0x0000BEEF", "--apply"
        });
        assert(bWr.code == 0);
    }

    ++gTestsPassed;
}

} // namespace

int main() {
    testCatalogParityAndHelp();
    testValidationAndApplyGate();
    testMsrLive();
    testIoLive();
    testPciLive();
    testMemLive();
    testEcRamLive();
    testOcmbLive();
    testBiosMbLive();
    testOfflineCaptureReplay();
    testIntelOnlyAmdGuards();
    std::cout << "r9_d03_cli_test: " << gTestsPassed
              << " test groups passed (all 14 r9-rw-debug subcommands, --apply gate, error propagation, offline capture)\n";
    return 0;
}
