// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d12_cmd.h"
#include "core/bounded_json.h"
#include "core/hardware.h"
#include "core/r84_s08_s09_db_bt.h"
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
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace octool::cli;
using namespace octool::core;
using octool::core::capture_json::Json;

unsigned gScenarios = 0;
unsigned gAssertions = 0;

void checkImpl(bool cond, int line, const char *expr) {
    ++gAssertions;
    if (!cond) {
        std::cerr << "FAIL at line " << line << ": " << expr << std::endl;
        std::abort();
    }
}
#define CHECK(cond) checkImpl((cond), __LINE__, #cond)

Json parseEnvelope(const std::string &text) {
    octool::core::capture_json::Parser parser(text, 256u * 1024u, 65536u);
    return parser.parse();
}

int jsonInt(const Json &v) {
    CHECK(v.kind == Json::Number);
    return static_cast<int>(std::strtol(v.text.c_str(), nullptr, 10));
}

double jsonDouble(const Json &v) {
    CHECK(v.kind == Json::Number);
    return std::strtod(v.text.c_str(), nullptr);
}

bool jsonBool(const Json &v) {
    CHECK(v.kind == Json::Boolean);
    return v.text == "true";
}

std::string jsonStr(const Json &v) {
    CHECK(v.kind == Json::String);
    return v.text;
}

std::string resolveTempDir() {
    const char *const envVars[4] = {"OCTOOL_TEST_TMPDIR", "TMPDIR", "TEMP", "TMP"};
    for (int i = 0; i < 4; ++i) {
        const char *val = std::getenv(envVars[i]);
        if (val && val[0] != '\0') return std::string(val);
    }
#ifdef _WIN32
    return ".";
#else
    return "/tmp";
#endif
}

class TempFile {
public:
    TempFile(const std::string &suffix, const std::string &content, bool binary = false) {
        static unsigned seq = 0u;
        ++seq;
        const std::string base = resolveTempDir();
        const char sep = (base.find('\\') != std::string::npos) ? '\\' : '/';
        path_ = base + sep + "octool_r9_d12_cli_test_" + std::to_string(seq) + "_" + suffix;
        std::ofstream ofs(path_.c_str(), binary ? (std::ios::binary | std::ios::trunc) : std::ios::trunc);
        CHECK(static_cast<bool>(ofs));
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.flush();
        CHECK(static_cast<bool>(ofs));
    }

    ~TempFile() {
        std::remove(path_.c_str());
    }

    const std::string &path() const { return path_; }

private:
    std::string path_;
};

// Shared observable state for mock live HardwareBackend instances.
struct MockHwState {
    int cpuVendorMode = 0; // 0: -ENOTSUP, 1: AuthenticAMD, 2: GenuineIntel
    unsigned factoryCalls = 0u;
    unsigned cpuidCalls = 0u;
    unsigned msrReads = 0u;
    unsigned msrWrites = 0u;
    unsigned ioOps = 0u;

    std::uint32_t domain0 = 0x11223344u;
    std::uint32_t domain5 = 0x55667788u;
    std::uint32_t domain2 = 0x99aabbccu;
    std::uint32_t misc18 = 0x00000003u;
    std::uint32_t lastMailboxRead = 0u;

    std::uint64_t msr198 = (static_cast<std::uint64_t>(9830u) << 32u); // ~1200 mV VID
    std::uint64_t msr611 = 0x40u;                                       // energy counter
    std::uint64_t lastMsr1Ad = 0u;
    std::uint64_t lastMsr1Ae = 0u;
    std::uint64_t lastMsr650 = 0u;
    std::vector<std::uint32_t> msrWriteRegs;

    // Tiny ACPI EC state machine (cmdPort=0x66, dataPort=0x62)
    std::map<std::uint16_t, std::uint8_t> ecRam;
    std::uint8_t ecBank = 0u;
    std::uint8_t ecCmd = 0u;
    std::uint8_t ecReg = 0u;
    int ecPhase = 0; // 0: idle, 1: wait addr, 2: wait write data, 3: obf ready
    std::uint8_t ecObfByte = 0u;

    MockHwState() {
        ecRam[static_cast<std::uint16_t>(0x00f1u)] = 0x10u; // bank 0, offset 0xf1 -> level 2 (1.485 mOhm)
        ecRam[static_cast<std::uint16_t>(0x002du)] = 0x99u; // sentinel at wrong bank 0, dec 45 (0x2d)
        ecRam[static_cast<std::uint16_t>(0x0045u)] = 0x88u; // sentinel at wrong bank 0, hex 0x45
        ecRam[static_cast<std::uint16_t>(0x0145u)] = 0x10u; // ELF get_ecram45: bank 1, offset 0x45 -> 10980XE (D12-C3)
        ecRam[static_cast<std::uint16_t>(0x0405u)] = 0x01u; // bank 4, offset 5 -> ADL EC flag
    }
};

class MockHardwareBackend final : public HardwareBackend {
public:
    explicit MockHardwareBackend(std::shared_ptr<MockHwState> state)
        : state_(std::move(state)) {}

    Reply execute(const Request &req) override {
        Reply r;
        if (req.space == Space::Msr) {
            const std::uint32_t reg = static_cast<std::uint32_t>(req.address);
            if (!req.write) {
                ++state_->msrReads;
                if (reg == 0x150u) r.value = state_->lastMailboxRead;
                else if (reg == 0x198u) r.value = state_->msr198;
                else if (reg == 0x611u) r.value = state_->msr611;
                else r.value = 0u;
                return r;
            }
            ++state_->msrWrites;
            state_->msrWriteRegs.push_back(reg);
            if (reg == 0x1ADu) {
                state_->lastMsr1Ad = req.value;
            } else if (reg == 0x1AEu) {
                state_->lastMsr1Ae = req.value;
            } else if (reg == 0x650u) {
                state_->lastMsr650 = req.value;
            } else if (reg == 0x150u) {
                const std::uint32_t cmd = static_cast<std::uint32_t>(req.value >> 32u);
                const std::uint32_t dat = static_cast<std::uint32_t>(req.value & 0xffffffffu);
                if (cmd == 0x80000010u) state_->lastMailboxRead = state_->domain0;
                else if (cmd == 0x80000011u) state_->domain0 = dat;
                else if (cmd == 0x80000510u) state_->lastMailboxRead = state_->domain5;
                else if (cmd == 0x80000511u) state_->domain5 = dat;
                else if (cmd == 0x80000210u) state_->lastMailboxRead = state_->domain2;
                else if (cmd == 0x80000211u) state_->domain2 = dat;
                else if (cmd == 0x80000018u) state_->lastMailboxRead = state_->misc18;
                else if (cmd == 0x80000019u) state_->misc18 = dat;
            }
            return r;
        }

        if (req.space == Space::Io) {
            ++state_->ioOps;
            const std::uint16_t port = static_cast<std::uint16_t>(req.address);
            if (!req.write && port == 0x66u) {
                // IBF always clear; OBF set when ecPhase == 3
                r.value = (state_->ecPhase == 3) ? 0x01u : 0x00u;
                return r;
            }
            if (!req.write && port == 0x62u) {
                r.value = state_->ecObfByte;
                state_->ecPhase = 0;
                return r;
            }
            if (req.write && port == 0x66u) {
                state_->ecCmd = static_cast<std::uint8_t>(req.value & 0xffu);
                state_->ecPhase = 1;
                return r;
            }
            if (req.write && port == 0x62u) {
                const std::uint8_t val = static_cast<std::uint8_t>(req.value & 0xffu);
                if (state_->ecPhase == 1) {
                    state_->ecReg = val;
                    if (state_->ecCmd == 0x80u) {
                        const std::uint16_t key = static_cast<std::uint16_t>(
                            (static_cast<std::uint16_t>(state_->ecBank) << 8u) | state_->ecReg);
                        const auto it = state_->ecRam.find(key);
                        state_->ecObfByte = (it != state_->ecRam.end()) ? it->second : 0u;
                        state_->ecPhase = 3;
                    } else if (state_->ecCmd == 0x81u) {
                        state_->ecPhase = 2;
                    } else {
                        state_->ecPhase = 0;
                    }
                } else if (state_->ecPhase == 2) {
                    if (state_->ecReg == 0xffu) {
                        state_->ecBank = val;
                    } else {
                        const std::uint16_t key = static_cast<std::uint16_t>(
                            (static_cast<std::uint16_t>(state_->ecBank) << 8u) | state_->ecReg);
                        state_->ecRam[key] = val;
                    }
                    state_->ecPhase = 0;
                }
                return r;
            }
        }

        r.error = -ENOTSUP;
        return r;
    }

    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        ++state_->cpuidCalls;
        CpuIdReply rep;
        if (state_->cpuVendorMode == 1 && leaf == 0u) {
            rep.error = 0;
            rep.words[0] = 0x10u;
            rep.words[1] = 0x68747541u; // "Auth"
            rep.words[2] = 0x444d4163u; // "cAMD"
            rep.words[3] = 0x69746e65u; // "enti"
            return rep;
        }
        if (state_->cpuVendorMode == 2 && leaf == 0u) {
            rep.error = 0;
            rep.words[0] = 0x10u;
            rep.words[1] = 0x756e6547u; // "Genu"
            rep.words[2] = 0x6c65746eu; // "ntel"
            rep.words[3] = 0x49656e69u; // "ineI"
            return rep;
        }
        rep.error = -ENOTSUP;
        return rep;
    }

    Backend backend(Space) const override {
        return Backend::Direct;
    }

private:
    std::shared_ptr<MockHwState> state_;
};

BackendFactory makeMockFactory(const std::shared_ptr<MockHwState> &state) {
    return [state]() -> std::unique_ptr<HardwareBackend> {
        ++state->factoryCalls;
        return std::unique_ptr<HardwareBackend>(new MockHardwareBackend(state));
    };
}

int runCmd(const std::vector<std::string> &args,
           const BackendFactory &factory,
           Json &envOut) {
    std::ostringstream oss;
    const int rc = runR9D12Command(args, oss, factory);
    envOut = parseEnvelope(oss.str());
    CHECK(jsonInt(envOut.at("schema_version")) == 1);
    return rc;
}

// ---------------------------------------------------------------------------
// Scenario 1: Exported API, Parity Catalog Match & Argument Validation
// ---------------------------------------------------------------------------
void testCatalogAndDispatch() {
    ++gScenarios;
    CHECK(isR9D12Command("r9-db-query"));
    CHECK(isR9D12Command("r9-bt-remote"));
    CHECK(!isR9D12Command("r9-i3c"));
    CHECK(!isR9D12Command(""));

    const char *help = r9D12HelpAppendix();
    CHECK(help != nullptr);
    const std::string helpStr(help);
    CHECK(helpStr.find("r9-db-query") != std::string::npos);
    CHECK(helpStr.find("r9-bt-remote") != std::string::npos);

    // Exact match against r9_parity_catalog.cpp D12 entries
    const std::vector<const R9ParityEntry *> d12 = listR9ParityByDomain("D12");
    CHECK(d12.size() == 2u);
    for (std::size_t i = 0; i < d12.size(); ++i) {
        CHECK(isR9D12Command(d12[i]->cliCommand));
    }

    auto state = std::make_shared<MockHwState>();
    const BackendFactory factory = makeMockFactory(state);

    // Unknown command / missing subcommand / unknown subcommand never invoke factory
    Json env;
    CHECK(runCmd({"r9-unknown"}, factory, env) == 2);
    CHECK(!jsonBool(env.at("ok")));
    CHECK(runCmd({"r9-db-query"}, factory, env) == 2);
    CHECK(runCmd({"r9-db-query", "nonexistent"}, factory, env) == 2);
    CHECK(runCmd({"r9-bt-remote"}, factory, env) == 2);
    CHECK(runCmd({"r9-bt-remote", "nonexistent"}, factory, env) == 2);
    CHECK(runCmd({"r9-db-query", "diesense", "--bogus-flag"}, factory, env) == 2);
    CHECK(state->factoryCalls == 0u);
}

// ---------------------------------------------------------------------------
// Scenario 2: r9-db-query diesense (CLI, Dataset, Capture, Replay, Live EC LL)
// ---------------------------------------------------------------------------
void testDbDieSense() {
    ++gScenarios;
    auto state = std::make_shared<MockHwState>();
    const BackendFactory factory = makeMockFactory(state);
    Json env;

    // 1. Safe mode CLI prediction (offline, zero factory calls)
    CHECK(runCmd({"r9-db-query", "diesense",
                  "--freq-mhz", "5000", "--vid-mv", "1250",
                  "--acdc-ll", "0.99", "--vrm-ll", "0.99",
                  "--cores", "10", "--threads-per-core", "2",
                  "--cooler-score", "163"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("ok")));
    const Json &dSafe = env.at("data");
    CHECK(jsonStr(dSafe.at("subcommand")) == "diesense");
    CHECK(jsonBool(dSafe.at("offline")));
    CHECK(!jsonBool(dSafe.at("hardware_accessed")));
    CHECK(jsonInt(dSafe.at("branch_taken")) == 2);
    CHECK(!jsonBool(dSafe.at("legacy_empty_c2_halving_witnessed")));
    const int safeCurr = jsonInt(dSafe.at("predicted_current_a"));
    CHECK(safeCurr >= 5);
    CHECK(state->factoryCalls == 0u);

    // 2. Replay mode witnesses S08-B2 empty-c2 halving
    CHECK(runCmd({"r9-db-query", "diesense", "--policy", "replay",
                  "--freq-mhz", "5000", "--cores", "10", "--cooler-score", "163"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("legacy_empty_c2_halving_witnessed")));
    CHECK(state->factoryCalls == 0u);

    // 3. Local JSON --dataset FILE
    TempFile dsFile("diesense.json",
                    "{\"freq_mhz\":4200,\"vid_mv\":1180,\"acdc_ll\":0.70,"
                    "\"vrm_ll\":0.99,\"cores\":8,\"threads_per_core\":2,\"cooler_score\":150}");
    CHECK(runCmd({"r9-db-query", "diesense", "--dataset", dsFile.path()}, factory, env) == 0);
    CHECK(jsonStr(env.at("data").at("source")) == "dataset");
    CHECK(jsonInt(env.at("data").at("branch_taken")) == 1);
    CHECK(state->factoryCalls == 0u);

    // 4. Offline --capture FILE
    TempFile capFile("diesense_cap.json",
                     "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-diesense-predict\","
                     "\"pci_vendor\":32902,\"inputs\":{\"policy\":\"safe\",\"freq_mhz\":\"5000\"}}");
    CHECK(runCmd({"r9-db-query", "diesense", "--capture", capFile.path()}, factory, env) == 0);
    CHECK(jsonStr(env.at("data").at("source")) == "capture");
    CHECK(jsonStr(env.at("data").at("action")) == "r84-diesense-predict");
    CHECK(state->factoryCalls == 0u);

    // 5. Read-only live EC loadline sampling via R9CliLazyHardware
    CHECK(runCmd({"r9-db-query", "diesense", "--live-ec-ll", "--vrm-type", "2",
                  "--freq-mhz", "5000", "--vid-mv", "1250"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("hardware_accessed")));
    CHECK(state->factoryCalls == 1u);
    CHECK(state->ioOps > 0u);
    // EC bank 0 offset 0xF1 = 0x10 -> vrmType 2 ladder -> 1.485 mOhm
    CHECK(std::fabs(jsonDouble(env.at("data").at("resolved_inputs").at("vrm_ll_mohm")) - 1.485) < 1e-6);
}

// ---------------------------------------------------------------------------
// Scenario 3: r9-db-query eff-eval (Score, Time, AMD No-Op, S08-B3, Dataset, Capture)
// ---------------------------------------------------------------------------
void testDbEffEval() {
    ++gScenarios;
    auto state = std::make_shared<MockHwState>();
    const BackendFactory factory = makeMockFactory(state);
    Json env;

    // 1. List benchmarks
    CHECK(runCmd({"r9-db-query", "eff-eval", "--list-benchmarks"}, factory, env) == 0);
    CHECK(env.at("data").at("benchmarks").items.size() == 10u);

    // 2. Score-based Cinebench R15
    CHECK(runCmd({"r9-db-query", "eff-eval", "--benchmark", "cb15",
                  "--vendor", "intel", "--cores", "8", "--freq-mhz", "5000", "--score", "2150"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("computed")));
    CHECK(!jsonBool(env.at("data").at("time_based")));
    CHECK(jsonDouble(env.at("data").at("efficiency")) > 0.5);

    // 3. Time-based SuperPi 1M
    CHECK(runCmd({"r9-db-query", "eff-eval", "--benchmark", "spi1m",
                  "--cores", "8", "--freq-mhz", "5000", "--seconds", "7.15"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("computed")));
    CHECK(jsonBool(env.at("data").at("time_based")));
    CHECK(jsonDouble(env.at("data").at("efficiency")) > 0.5);

    // 4. AMD vendor unimplemented no-op
    CHECK(runCmd({"r9-db-query", "eff-eval", "--benchmark", "cb15",
                  "--vendor", "amd", "--cores", "8", "--freq-mhz", "5000", "--score", "2150"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("amd_noop")));
    CHECK(!jsonBool(env.at("data").at("computed")));

    // 5. S08-B3 zero-frequency guard
    CHECK(runCmd({"r9-db-query", "eff-eval", "--benchmark", "cb15",
                  "--cores", "8", "--freq-mhz", "0", "--score", "2150"},
                 factory, env) == 3);
    CHECK(jsonInt(env.at("error")) == -EINVAL);
    CHECK(jsonBool(env.at("data").at("zero_freq_guarded")));

    // 6. Local JSON --dataset FILE
    TempFile dsFile("eff.json",
                    "{\"benchmark\":\"pifast\",\"vendor\":\"intel\",\"cores\":8,"
                    "\"freq_mhz\":5000,\"seconds\":12.5}");
    CHECK(runCmd({"r9-db-query", "eff-eval", "--dataset", dsFile.path()}, factory, env) == 0);
    CHECK(jsonStr(env.at("data").at("source")) == "dataset");
    CHECK(jsonBool(env.at("data").at("computed")));

    // 7. Offline --capture FILE
    TempFile capFile("eff_cap.json",
                     "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-eff-eval\","
                     "\"pci_vendor\":32902,\"inputs\":{\"benchmark\":1,\"vendor\":0,"
                     "\"cores\":8,\"freq_mhz\":5000,\"score\":2100}}");
    CHECK(runCmd({"r9-db-query", "eff-eval", "--capture", capFile.path()}, factory, env) == 0);
    CHECK(jsonStr(env.at("data").at("action")) == "r84-eff-eval");
    CHECK(state->factoryCalls == 0u);
}

// ---------------------------------------------------------------------------
// Scenario 4: r9-db-query intelvf (--apply Gate, Live Mock HW, Dataset, Capture)
// ---------------------------------------------------------------------------
void testDbIntelVf() {
    ++gScenarios;
    auto state = std::make_shared<MockHwState>();
    const BackendFactory factory = makeMockFactory(state);
    Json env;

    // 1. Live sweep WITHOUT --apply MUST be blocked BEFORE factory() is called!
    CHECK(runCmd({"r9-db-query", "intelvf"}, factory, env) == 2);
    CHECK(!jsonBool(env.at("ok")));
    CHECK(jsonInt(env.at("error")) == -EINVAL);
    CHECK(jsonBool(env.at("data").at("requires_apply")));
    CHECK(state->factoryCalls == 0u);
    CHECK(state->msrWrites == 0u);

    // 2. Conflicting --offline + --apply rejected
    CHECK(runCmd({"r9-db-query", "intelvf", "--offline", "--apply"}, factory, env) == 2);
    CHECK(state->factoryCalls == 0u);

    // 3. Offline --dataset FILE runs end-to-end without --apply and without touching hardware
    TempFile dsFile("intelvf.json",
                    "{\"is_adl\":true,\"avx\":true,\"vid_mv\":[1210,1215,1205],"
                    "\"current_a\":[95,100,105],\"ac_ll\":0.45,\"dc_ll\":0.99,\"vrm_level\":4}");
    CHECK(runCmd({"r9-db-query", "intelvf", "--dataset", dsFile.path()}, factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("offline")));
    CHECK(!jsonBool(env.at("data").at("hardware_accessed")));
    CHECK(jsonBool(env.at("data").at("avx")));
    CHECK(env.at("data").at("curve").items.size() == 16u);
    CHECK(jsonBool(env.at("data").at("pass2").at("domain5_restored_intact")));
    CHECK(jsonStr(env.at("data").at("pass2").at("restored_domain5_cmd")) == "0x80000511");
    CHECK(state->factoryCalls == 0u);

    // 4. Offline --capture FILE + pre-ADL --single-pass offline
    TempFile capFile("intelvf_cap.json",
                     "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-intel-vf-sample\","
                     "\"pci_vendor\":32902,\"inputs\":{\"policy\":\"safe\",\"is_adl\":true,\"avx\":false}}");
    CHECK(runCmd({"r9-db-query", "intelvf", "--capture", capFile.path()}, factory, env) == 0);
    CHECK(jsonStr(env.at("data").at("action")) == "r84-intel-vf-sample");
    CHECK(state->factoryCalls == 0u);

    CHECK(runCmd({"r9-db-query", "intelvf", "--offline", "--single-pass", "--pre-adl",
                  "--brand", "Intel Core i9-10900K", "--vid-mv", "1240", "--current-a", "90"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("single_pass")));
    CHECK(!jsonBool(env.at("data").at("pass1").at("used_adl_path")));
    CHECK(jsonInt(env.at("data").at("pass1").at("base_freq_mhz")) == 4900);
    CHECK(state->factoryCalls == 0u);

    // 5. Live sweep WITH --apply + --virtual-clock exercises real R9CliLazyHardware + MSR/EC!
    const std::uint32_t origDom0 = state->domain0;
    const std::uint32_t origDom5 = state->domain5;
    const std::uint32_t origDom2 = state->domain2;
    const std::uint32_t origMisc = state->misc18;

    CHECK(runCmd({"r9-db-query", "intelvf", "--apply", "--virtual-clock", "--is-adl"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("ok")));
    CHECK(jsonBool(env.at("data").at("hardware_accessed")));
    CHECK(!jsonBool(env.at("data").at("offline")));
    CHECK(env.at("data").at("curve").items.size() == 16u);
    CHECK(jsonInt(env.at("data").at("total_virtual_delay_us")) == 16008000);
    CHECK(jsonBool(env.at("data").at("pass2").at("domain5_restored_intact")));
    CHECK(state->factoryCalls == 1u);
    CHECK(state->msrWrites > 0u);
    CHECK(state->msrReads > 0u);
    // Verify RAII restore left ALL OC mailbox domains intact (S08-B4 verified live!)
    CHECK(state->domain0 == origDom0);
    CHECK(state->domain5 == origDom5);
    CHECK(state->domain2 == origDom2);
    CHECK(state->misc18 == origMisc);
}

// ---------------------------------------------------------------------------
// Scenario 5: r9-db-query hedt-query (All 5 Modes + --apply Gate + Dataset + Capture)
// ---------------------------------------------------------------------------
void testDbHedtQuery() {
    ++gScenarios;
    auto state = std::make_shared<MockHwState>();
    const BackendFactory factory = makeMockFactory(state);
    Json env;

    // 1. List scalers
    CHECK(runCmd({"r9-db-query", "hedt-query", "--list-scalers"}, factory, env) == 0);
    CHECK(env.at("data").at("scalers").items.size() == 21u);

    // 2. Read-only outputs mode
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "outputs",
                  "--mobo", "ROG RAMPAGE VI EXTREME ENCORE",
                  "--target-freq-mhz", "4600", "--cores", "18"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("offline")));
    CHECK(jsonStr(env.at("data").at("cooler_csv_requested")) == "HEDT_EQ/cooler_R7e.csv");
    CHECK(!jsonBool(env.at("data").at("legacy_missing_hedt_eq_prefix_witnessed")));
    CHECK(jsonInt(env.at("data").at("max_non_avx_mhz")) == 4600);

    // 3. Read-only check-vfs mode (15 points: 4000..5400 MHz)
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "check-vfs",
                  "--cooler-score", "165"},
                 factory, env) == 0);
    CHECK(env.at("data").at("vf_points").items.size() == 15u);

    // 4. Read-only predict mode (mode 0) + in-memory newline-delimited vid.csv capture (D12-H3)
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "predict",
                  "--core-vids", "1120,1130,1140"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("vid_csv_written")));
    CHECK(jsonStr(env.at("data").at("vid_csv_content")) == "1120\n1130\n1140\n");

    // 5. Read-only check-bios mode (D12-C3 21-SKU CPU brand recog: offline match/mismatch + live-ec)
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "check-bios",
                  "--cpu-brand", "Intel Core i9-10980XE", "--ecram45", "0x10"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("bios_ecram45_match")));

    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "check-bios",
                  "--cpu-brand", "Intel Core i9-7980XE", "--ecram45", "0x07"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("bios_ecram45_match")));

    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "check-bios",
                  "--cpu-brand", "Intel Core i9-10980XE", "--ecram45", "0x11"},
                 factory, env) == 0);
    CHECK(!jsonBool(env.at("data").at("bios_ecram45_match")));
    CHECK(state->factoryCalls == 0u);

    // S08-B6 replay mode witnesses missing HEDT_EQ/ prefix on PRIME/STrix board -> -ENOENT
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "outputs", "--policy", "replay",
                  "--mobo", "PRIME X299"},
                 factory, env) == 3);
    CHECK(jsonInt(env.at("error")) == -ENOENT);
    CHECK(jsonBool(env.at("data").at("legacy_missing_hedt_eq_prefix_witnessed")));
    CHECK(jsonStr(env.at("data").at("cooler_csv_requested")) == "cooler_strix.csv");
    CHECK(state->factoryCalls == 0u);

    // Read-only --live-ec BIOS check acquires hardware without needing --apply (bank 1, offset 0x45)
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "check-bios", "--live-ec",
                  "--mobo", "ROG RAMPAGE VI EXTREME ENCORE",
                  "--cpu-brand", "Intel Core i9-10980XE"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("hardware_accessed")));
    CHECK(jsonStr(env.at("data").at("bios_ecram45_actual")) == "0x10");
    CHECK(jsonBool(env.at("data").at("bios_ecram45_match")));
    CHECK(state->factoryCalls == 1u);

    // 6. read-and-set WITHOUT --apply MUST be blocked BEFORE factory() is called!
    const unsigned callsBeforeGate = state->factoryCalls;
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "read-and-set",
                  "--target-freq-mhz", "4600", "--cores", "18"},
                 factory, env) == 2);
    CHECK(jsonInt(env.at("error")) == -EINVAL);
    CHECK(jsonBool(env.at("data").at("requires_apply")));
    CHECK(state->factoryCalls == callsBeforeGate);
    CHECK(state->msrWrites == 0u);

    // 7. read-and-set WITH --apply: D12-C1 writes tiered MSR 0x1AD + shifted AVX2 MSR 0x150 (NO MSR 0x1AE!)
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "read-and-set", "--apply",
                  "--target-freq-mhz", "4600", "--cores", "18"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("hardware_accessed")));
    CHECK(jsonBool(env.at("data").at("wrote_msr_1ad")));
    CHECK(!jsonBool(env.at("data").at("wrote_msr_1ae")));
    CHECK(jsonInt(env.at("data").at("hw_writes_performed")) == 2);
    CHECK(state->factoryCalls == callsBeforeGate + 1u);
    CHECK(state->lastMsr1Ad != 0u);
    CHECK(state->lastMsr1Ae == 0u);

    // 8. Local JSON --dataset FILE (with custom matrix), raw CSV --dataset, & --capture FILE
    TempFile dsFile("hedt_ds.json",
                    "{\"mode\":\"outputs\",\"mobo\":\"PRIME X299\",\"target_freq_mhz\":4700,"
                    "\"cores\":12,\"cooler_score\":170}");
    CHECK(runCmd({"r9-db-query", "hedt-query", "--dataset", dsFile.path()}, factory, env) == 0);
    CHECK(jsonStr(env.at("data").at("cooler_csv_requested")) == "HEDT_EQ/cooler_strix.csv");
    CHECK(jsonInt(env.at("data").at("max_non_avx_mhz")) == 4700);

    std::ostringstream csvBuf;
    csvBuf << "10000\n-10000\n10000\n-10000\n10000\n-10000\n";
    for (int r = 6; r < 24; ++r) {
        csvBuf << (r == 7 ? "0.25\n" : "0\n"); // D12-C2: q[7] = targetFreqMhz
    }
    TempFile csvDsFile("hedt_v.csv", csvBuf.str());
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "outputs",
                  "--dataset", csvDsFile.path(), "--target-freq-mhz", "4800"},
                 factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("target_voltage_mv")) == 1200);

    TempFile capFile("hedt_cap.json",
                     "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-hedt-query\","
                     "\"pci_vendor\":32902,\"inputs\":{\"mode\":0,\"target_freq_mhz\":4500}}");
    CHECK(runCmd({"r9-db-query", "hedt-query", "--capture", capFile.path()}, factory, env) == 0);
    CHECK(jsonStr(env.at("data").at("action")) == "r84-hedt-query");
}

// ---------------------------------------------------------------------------
// Scenario 6: r9-db-query intel-client (--apply Gate, Live Mock HW, Dataset, Plot, AMD Reject)
// ---------------------------------------------------------------------------
void testDbIntelClient() {
    ++gScenarios;
    auto state = std::make_shared<MockHwState>();
    const BackendFactory factory = makeMockFactory(state);
    Json env;

    // 1. Live sweep WITHOUT --apply MUST be rejected before factory()!
    CHECK(runCmd({"r9-db-query", "intel-client"}, factory, env) == 2);
    CHECK(jsonInt(env.at("error")) == -EINVAL);
    CHECK(jsonBool(env.at("data").at("requires_apply")));
    CHECK(state->factoryCalls == 0u);

    // 2. --plot-only without Get triggers "Run Get First!" (-EAGAIN) offline
    CHECK(runCmd({"r9-db-query", "intel-client", "--plot-only"}, factory, env) == 3);
    CHECK(jsonInt(env.at("error")) == -EAGAIN);
    CHECK(jsonBool(env.at("data").at("run_get_first_triggered")));
    CHECK(jsonStr(env.at("data").at("dialog_text")) == "Run Get First!");
    CHECK(state->factoryCalls == 0u);

    // 3. AMD rejection offline (-ENOTSUP)
    CHECK(runCmd({"r9-db-query", "intel-client", "--offline", "--is-amd"}, factory, env) == 3);
    CHECK(jsonInt(env.at("error")) == -ENOTSUP);
    CHECK(jsonBool(env.at("data").at("amd_rejected")));

    // 4. Local JSON --dataset FILE with --plot
    TempFile dsFile("client_ds.json",
                    "{\"vid_samples\":[1200,1220,1240],\"sample_count\":12,"
                    "\"cooler_score\":170,\"loadline\":4,\"plot\":true}");
    CHECK(runCmd({"r9-db-query", "intel-client", "--dataset", dsFile.path()}, factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("offline")));
    CHECK(std::fabs(jsonDouble(env.at("data").at("mean_non_avx_mv")) - 1220.0) < 1e-6);
    CHECK(std::fabs(jsonDouble(env.at("data").at("mean_avx_mv")) - 1240.0) < 1e-6);
    CHECK(env.at("data").at("curve_non_avx").items.size() == 15u);
    CHECK(env.at("data").at("curve_avx").items.size() == 15u);
    CHECK(env.at("data").at("curve_cache").items.size() == 15u);
    CHECK(jsonInt(env.at("data").at("plot").at("curve_count")) == 3);
    CHECK(state->factoryCalls == 0u);

    // 5. Offline --capture FILE
    TempFile capFile("client_cap.json",
                     "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-intel-client\","
                     "\"pci_vendor\":32902,\"inputs\":{\"run_get\":true,\"sample_count\":10,\"vid_mv\":1210}}");
    CHECK(runCmd({"r9-db-query", "intel-client", "--capture", capFile.path()}, factory, env) == 0);
    CHECK(jsonStr(env.at("data").at("action")) == "r84-intel-client");
    CHECK(state->factoryCalls == 0u);

    // 6. Live sweep WITH --apply + --virtual-clock + --plot
    CHECK(runCmd({"r9-db-query", "intel-client", "--apply", "--virtual-clock",
                  "--sample-count", "20", "--plot"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("hardware_accessed")));
    CHECK(jsonInt(env.at("data").at("sample_count")) == 20);
    CHECK(jsonInt(env.at("data").at("plot").at("curve_count")) == 3);
    CHECK(state->factoryCalls == 1u);
    CHECK(state->msrWrites >= 2u); // MSR 0x1AD lock + restore
    CHECK(state->msrReads >= 20u); // MSR 0x198 live VID samples
}

// ---------------------------------------------------------------------------
// Scenario 7: r9-bt-remote status + encode/decode round-trip (All 4 Opcodes + Guards)
// ---------------------------------------------------------------------------
void testBtStatusAndCodecRoundTrip() {
    ++gScenarios;
    auto state = std::make_shared<MockHwState>();
    const BackendFactory factory = makeMockFactory(state);
    Json env;

    // 1. status (ReadOnly, zero libbluetooth linkage, zero factory calls; default & simulated)
    CHECK(runCmd({"r9-bt-remote", "status"}, factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("read_only")));
    CHECK(!jsonBool(env.at("data").at("links_libbluetooth")));

    CHECK(runCmd({"r9-bt-remote", "status", "--adapter-count", "2"}, factory, env) == 0);
    const Json &stData = env.at("data");
    CHECK(jsonBool(stData.at("read_only")));
    CHECK(!jsonBool(stData.at("links_libbluetooth")));
    CHECK(!jsonBool(stData.at("hardware_accessed")));
    CHECK(jsonStr(stData.at("service_uuid")) == kR84BtServiceUuid);
    CHECK(jsonInt(stData.at("opcode0_frame_bytes")) == static_cast<int>(kR84BtOpcode0FrameBytes));
    CHECK(jsonInt(stData.at("adapter_count")) == 2);

    // 2. Opcode 0 (processor_cores, 7724 B) encode -> decode round-trip
    CHECK(runCmd({"r9-bt-remote", "encode", "--opcode", "0",
                  "--is-amd", "--logical-cores", "32", "--physical-cores", "16",
                  "--ccd-count", "2", "--ccx-count", "2",
                  "--amd-flags", "1,0,0,0,0,1",
                  "--vrm-present", "1", "--vrm-rails", "24"},
                 factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("frame_bytes")) == 7724);
    CHECK(jsonBool(env.at("data").at("diagnostics").at("rail_count_capped")));
    const std::string op0Hex = jsonStr(env.at("data").at("frame_hex"));
    CHECK(op0Hex.size() == 7724u * 2u);

    CHECK(runCmd({"r9-bt-remote", "decode", "--hex", op0Hex, "--expected-opcode", "0"},
                 factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("opcode")) == 0);
    CHECK(jsonInt(env.at("data").at("logical_cores")) == 32);
    CHECK(jsonInt(env.at("data").at("physical_cores")) == 16);
    CHECK(jsonInt(env.at("data").at("amd_ccd_count")) == 2);
    CHECK(jsonBool(env.at("data").at("is_amd")));
    CHECK(jsonInt(env.at("data").at("vrm_rail_count")) == 19); // capped at kR84BtMaxVrmRails

    // 3. Opcode 1 (core_utilization) normal + S09-B5 zero-freq guard round-trip
    CHECK(runCmd({"r9-bt-remote", "encode", "--opcode", "1",
                  "--core-count", "4", "--freq-mhz", "5000", "--eff-clk-mhz", "2500"},
                 factory, env) == 0);
    const std::string op1Hex = jsonStr(env.at("data").at("frame_hex"));
    CHECK(jsonInt(env.at("data").at("frame_bytes")) == 6);
    CHECK(runCmd({"r9-bt-remote", "decode", "--hex", op1Hex}, factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("core_count")) == 4);
    CHECK(jsonInt(env.at("data").at("utilization").items[0]) == 127);

    CHECK(runCmd({"r9-bt-remote", "encode", "--opcode", "util",
                  "--core-count", "2", "--zero-freq"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("diagnostics").at("zero_freq_div_guarded")));

    // 4. Opcode 2 (core_monitor) Intel DTS 0x7F safe vs 0xFE replay witness round-trip
    // msr19c = 0x00150000 -> (msr19c >> 16) = 0x15 (21).
    // Safe (0x7F): 100 - 21 = 79 C. Replay (0xFE): 100 - 20 = 80 C.
    CHECK(runCmd({"r9-bt-remote", "encode", "--opcode", "2",
                  "--core-count", "3", "--freq-mhz", "5100", "--eff-clk-mhz", "4900",
                  "--volt-mv", "1240", "--use-intel-dts", "--msr19c", "0x00150000",
                  "--tcc-temp-c", "100"},
                 factory, env) == 0);
    const std::string op2Hex = jsonStr(env.at("data").at("frame_hex"));
    CHECK(jsonInt(env.at("data").at("frame_bytes")) == 2 + 3 * 7);
    CHECK(runCmd({"r9-bt-remote", "decode", "--hex", op2Hex}, factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("core_count")) == 3);
    const Json &c0 = env.at("data").at("cores").items[0];
    CHECK(jsonInt(c0.at("freq_mhz")) == 5100);
    CHECK(jsonInt(c0.at("temp_c")) == 79);
    CHECK(jsonInt(c0.at("volt_mv")) == 1240);
    CHECK(jsonInt(c0.at("eff_clk_mhz")) == 4900);

    CHECK(runCmd({"r9-bt-remote", "encode", "--opcode", "2", "--policy", "replay",
                  "--core-count", "1", "--use-intel-dts", "--msr19c", "0x00150000",
                  "--tcc-temp-c", "100"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("diagnostics").at("legacy_dts_mask_0xfe_witnessed")));
    const std::string op2ReplayHex = jsonStr(env.at("data").at("frame_hex"));
    CHECK(runCmd({"r9-bt-remote", "decode", "--hex", op2ReplayHex}, factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("cores").items[0].at("temp_c")) == 80);

    // 5. Opcode 3 (vrm_telemetry) encode -> decode round-trip + 19-rail cap
    CHECK(runCmd({"r9-bt-remote", "encode", "--opcode", "vrm",
                  "--vrm-rails", "22", "--rail-voltage", "1260",
                  "--rail-current", "92", "--rail-power", "116", "--rail-temp", "61"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("diagnostics").at("rail_count_capped")));
    CHECK(jsonInt(env.at("data").at("frame_bytes")) == 2 + 19 * 8);
    const std::string op3Hex = jsonStr(env.at("data").at("frame_hex"));
    CHECK(runCmd({"r9-bt-remote", "decode", "--hex", op3Hex}, factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("rail_count")) == 19);
    const Json &r0 = env.at("data").at("rails").items[0];
    CHECK(jsonInt(r0.at("voltage")) == 1260);
    CHECK(jsonInt(r0.at("current")) == 92);
    CHECK(jsonInt(r0.at("power")) == 116);
    CHECK(jsonInt(r0.at("temperature")) == 61);

    // 6. Decode negative tests: oversized (>16384 B -> -EMSGSIZE), bad opcode (-ENOTSUP), raw file
    std::string hugeBin(kR84BtMaxSafeFrameBytes + 16u, '\0');
    TempFile hugeFile("bt_huge.bin", hugeBin, true);
    CHECK(runCmd({"r9-bt-remote", "decode", "--file", hugeFile.path()}, factory, env) == 3);
    CHECK(jsonInt(env.at("error")) == -EMSGSIZE);

    CHECK(runCmd({"r9-bt-remote", "decode", "--hex", "09001122"}, factory, env) == 3);
    CHECK(jsonInt(env.at("error")) == -ENOTSUP);

    // Raw binary file decode of a valid opcode 1 frame (opcode=1 LE, util=[0x80, 0xff])
    std::string op1Bin;
    op1Bin.push_back(static_cast<char>(0x01));
    op1Bin.push_back(static_cast<char>(0x00));
    op1Bin.push_back(static_cast<char>(0x80));
    op1Bin.push_back(static_cast<char>(0xff));
    TempFile op1File("bt_op1.bin", op1Bin, true);
    CHECK(runCmd({"r9-bt-remote", "decode", "--file", op1File.path()}, factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("opcode")) == 1);
    CHECK(jsonInt(env.at("data").at("utilization").items[0]) == 128);
    CHECK(jsonInt(env.at("data").at("utilization").items[1]) == 255);

    // Hex file decode (--file-format hex), truncated frame (-EINVAL), wrong expected opcode (-EPROTO)
    TempFile hexFile("bt_op3.hex", op3Hex + "\n");
    CHECK(runCmd({"r9-bt-remote", "decode", "--file", hexFile.path(), "--file-format", "hex"},
                 factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("opcode")) == 3);
    CHECK(jsonInt(env.at("data").at("rail_count")) == 19);

    CHECK(runCmd({"r9-bt-remote", "decode", "--hex", "01"}, factory, env) == 3);
    CHECK(jsonInt(env.at("error")) == -EINVAL);

    CHECK(runCmd({"r9-bt-remote", "decode", "--hex", op1Hex, "--expected-opcode", "2"},
                 factory, env) == 3);
    CHECK(jsonInt(env.at("error")) == -EPROTO);

    // JSON --dataset encode for multi-core opcode 2
    TempFile btDs("bt_encode_ds.json",
                  "{\"opcode\":2,\"cores\":[{\"freq_mhz\":5200,\"eff_clk_mhz\":5100,"
                  "\"volt_mv\":1280,\"temp_c\":68},{\"freq_mhz\":4800,\"eff_clk_mhz\":4700,"
                  "\"volt_mv\":1190,\"temp_c\":59}]}");
    CHECK(runCmd({"r9-bt-remote", "encode", "--dataset", btDs.path()}, factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("frame_bytes")) == 2 + 2 * 7);
    const std::string dsOp2Hex = jsonStr(env.at("data").at("frame_hex"));
    CHECK(runCmd({"r9-bt-remote", "decode", "--hex", dsOp2Hex}, factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("core_count")) == 2);
    CHECK(jsonInt(env.at("data").at("cores").items[1].at("freq_mhz")) == 4800);
    CHECK(jsonInt(env.at("data").at("cores").items[1].at("temp_c")) == 59);

    // Board panel capture decode
    TempFile btCap("bt_codec_cap.json",
                   "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-bt-packet-codec\","
                   "\"pci_vendor\":32902,\"inputs\":{\"opcode\":3,\"vrm_rails\":22}}");
    CHECK(runCmd({"r9-bt-remote", "encode", "--capture", btCap.path()}, factory, env) == 0);
    CHECK(jsonStr(env.at("data").at("action")) == "r84-bt-packet-codec");

    // ReadOnly BT command NEVER touches HardwareBackend factory!
    CHECK(state->factoryCalls == 0u);
}

// ---------------------------------------------------------------------------
// Scenario 8: r9-bt-remote session (Full FSM, Discovery, Request/Reply, S09-B1/B2/B9)
// ---------------------------------------------------------------------------
void testBtSessionLifecycle() {
    ++gScenarios;
    auto state = std::make_shared<MockHwState>();
    const BackendFactory factory = makeMockFactory(state);
    Json env;

    // 1. No-adapter fallback + Safe closePanel (S09-B1: requests_app_quit == false)
    CHECK(runCmd({"r9-bt-remote", "session", "--adapter-count", "0", "--close-panel"},
                 factory, env) == 0);
    const Json &s0 = env.at("data");
    CHECK(jsonBool(s0.at("read_only")));
    CHECK(!jsonBool(s0.at("links_libbluetooth")));
    CHECK(jsonBool(s0.at("no_adapter_fallback")));
    CHECK(jsonStr(s0.at("active_adapter_address")) == kR84BtNullAddress);
    CHECK(jsonStr(s0.at("state")) == "closed");
    CHECK(jsonBool(s0.at("panel_closed")));
    CHECK(!jsonBool(s0.at("requests_app_quit")));

    // 2. Replay closePanel witnesses S09-B1 quit-on-close
    CHECK(runCmd({"r9-bt-remote", "session", "--policy", "replay", "--close-panel"},
                 factory, env) == 0);
    CHECK(jsonBool(env.at("data").at("requests_app_quit")));
    CHECK(jsonBool(env.at("data").at("legacy_quit_on_close_witnessed")));

    // 3. Multi-adapter selection + peer discovery + incoming opcode 3 request -> valid reply
    CHECK(runCmd({"r9-bt-remote", "session",
                  "--adapter-count", "2", "--select-adapter", "1",
                  "--discover-peer", "DE:AD:BE:EF:00:01", "--peer-name", "TabletMon",
                  "--request-opcode", "3", "--vrm-rails", "5"},
                 factory, env) == 0);
    const Json &sConn = env.at("data");
    CHECK(jsonStr(sConn.at("active_adapter_address")) == "AA:BB:CC:DD:EE:01");
    CHECK(jsonStr(sConn.at("state")) == "connected");
    CHECK(jsonBool(sConn.at("discoverable_requested")));
    CHECK(jsonInt(sConn.at("active_client_count")) == 1);
    CHECK(jsonInt(sConn.at("rx_result")) == 0);
    CHECK(jsonInt(sConn.at("response_bytes")) == 2 + 5 * 8);
    CHECK(jsonInt(sConn.at("tx_frame_count")) == 1);

    // Round-trip decode the session's reply frame using r9-bt-remote decode!
    const std::string replyHex = jsonStr(sConn.at("response_hex"));
    CHECK(runCmd({"r9-bt-remote", "decode", "--hex", replyHex, "--expected-opcode", "3"},
                 factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("rail_count")) == 5);

    // Also verify session opcode 0 (7724 B), opcode 1, and opcode 2 request/reply!
    CHECK(runCmd({"r9-bt-remote", "session", "--request-opcode", "0", "--core-count", "8"},
                 factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("response_bytes")) == 7724);
    CHECK(runCmd({"r9-bt-remote", "session", "--request-opcode", "1", "--core-count", "6"},
                 factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("response_bytes")) == 2 + 6);
    CHECK(runCmd({"r9-bt-remote", "session", "--request-opcode", "2", "--core-count", "6"},
                 factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("response_bytes")) == 2 + 6 * 7);

    // 4. S09-B2 oversized RX protection inside session
    CHECK(runCmd({"r9-bt-remote", "session", "--simulate-oversized-rx"}, factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("rx_result")) == -EMSGSIZE);
    CHECK(jsonBool(env.at("data").at("legacy_overflow_witnessed")));

    // 5. S09-B9 socket error cleanup: Safe mode leaks 0 clients; Replay mode witnesses 1 leak
    CHECK(runCmd({"r9-bt-remote", "session", "--simulate-socket-error"}, factory, env) == 0);
    CHECK(jsonStr(env.at("data").at("state")) == "reconnecting");
    CHECK(jsonInt(env.at("data").at("active_client_count")) == 0);
    CHECK(jsonInt(env.at("data").at("legacy_leaked_client_count")) == 0);

    CHECK(runCmd({"r9-bt-remote", "session", "--policy", "replay", "--simulate-socket-error"},
                 factory, env) == 0);
    CHECK(jsonInt(env.at("data").at("legacy_leaked_client_count")) == 1);

    // 6. Clean peer disconnect transitions to reconnecting
    CHECK(runCmd({"r9-bt-remote", "session", "--disconnect-peer"}, factory, env) == 0);
    CHECK(jsonStr(env.at("data").at("state")) == "reconnecting");
    CHECK(jsonInt(env.at("data").at("active_client_count")) == 0);

    // 7. Board panel capture decode
    TempFile sessCap("bt_sess_cap.json",
                     "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-bt-session-lifecycle\","
                     "\"pci_vendor\":32902,\"inputs\":{\"adapter_count\":0,\"close_panel\":true}}");
    CHECK(runCmd({"r9-bt-remote", "session", "--capture", sessCap.path()}, factory, env) == 0);
    CHECK(jsonStr(env.at("data").at("action")) == "r84-bt-session-lifecycle");

    CHECK(state->factoryCalls == 0u);
}

// ---------------------------------------------------------------------------
// Scenario 9: R15 Intel-Only Live Guards on AuthenticAMD (-ENODEV, 0 MSR/EC ops)
// ---------------------------------------------------------------------------
void testAmdHostRefusesIntelOnlyLivePaths() {
    ++gScenarios;
    auto amdState = std::make_shared<MockHwState>();
    amdState->cpuVendorMode = 1; // AuthenticAMD
    const BackendFactory amdFactory = makeMockFactory(amdState);
    Json env;

    // 1. intelvf --apply (ADL & pre-ADL) refused on AuthenticAMD with 0 MSR/IO ops
    CHECK(runCmd({"r9-db-query", "intelvf", "--apply", "--virtual-clock", "--is-adl"},
                 amdFactory, env) == 3);
    CHECK(!jsonBool(env.at("ok")));
    CHECK(jsonInt(env.at("error")) == -ENODEV);
    CHECK(!jsonBool(env.at("data").at("hardware_accessed")));
    CHECK(jsonStr(env.at("data").at("cpu_vendor")) == "AuthenticAMD");
    CHECK(amdState->msrReads == 0u && amdState->msrWrites == 0u && amdState->ioOps == 0u);

    CHECK(runCmd({"r9-db-query", "intelvf", "--apply", "--single-pass", "--pre-adl", "--virtual-clock"},
                 amdFactory, env) == 3);
    CHECK(jsonInt(env.at("error")) == -ENODEV);
    CHECK(amdState->msrReads == 0u && amdState->msrWrites == 0u && amdState->ioOps == 0u);

    // 2. hedt-query --mode read-and-set --apply refused on AuthenticAMD with 0 MSR/IO ops
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "read-and-set", "--apply",
                  "--target-freq-mhz", "4600", "--cores", "18"},
                 amdFactory, env) == 3);
    CHECK(jsonInt(env.at("error")) == -ENODEV);
    CHECK(!jsonBool(env.at("data").at("hardware_accessed")));
    CHECK(jsonStr(env.at("data").at("cpu_vendor")) == "AuthenticAMD");
    CHECK(amdState->msrReads == 0u && amdState->msrWrites == 0u && amdState->ioOps == 0u);

    // 3. hedt-query --mode check-bios --live-ec refused on AuthenticAMD with 0 EC/IO ops
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "check-bios", "--live-ec",
                  "--mobo", "ROG RAMPAGE VI EXTREME ENCORE",
                  "--cpu-brand", "Intel Core i9-10980XE"},
                 amdFactory, env) == 3);
    CHECK(jsonInt(env.at("error")) == -ENODEV);
    CHECK(!jsonBool(env.at("data").at("hardware_accessed")));
    CHECK(jsonStr(env.at("data").at("cpu_vendor")) == "AuthenticAMD");
    CHECK(amdState->msrReads == 0u && amdState->msrWrites == 0u && amdState->ioOps == 0u);

    // 4. intel-client --apply (without --is-amd) refused on AuthenticAMD with 0 MSR/IO ops
    CHECK(runCmd({"r9-db-query", "intel-client", "--apply", "--virtual-clock", "--sample-count", "10"},
                 amdFactory, env) == 3);
    CHECK(jsonInt(env.at("error")) == -ENODEV);
    CHECK(jsonBool(env.at("data").at("amd_rejected")));
    CHECK(!jsonBool(env.at("data").at("hardware_accessed")));
    CHECK(jsonStr(env.at("data").at("cpu_vendor")) == "AuthenticAMD");
    CHECK(amdState->msrReads == 0u && amdState->msrWrites == 0u && amdState->ioOps == 0u);

    // 5. Offline DB/BT/CSV paths remain 100% untouched on AMD (zero extra factory calls!)
    const unsigned callsAfterLive = amdState->factoryCalls;
    CHECK(runCmd({"r9-db-query", "intelvf", "--offline", "--single-pass"}, amdFactory, env) == 0);
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "outputs", "--target-freq-mhz", "4600"},
                 amdFactory, env) == 0);
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "predict", "--core-vids", "1120,1130"},
                 amdFactory, env) == 0);
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "check-bios",
                  "--cpu-brand", "Intel Core i9-10980XE", "--ecram45", "0x10"},
                 amdFactory, env) == 0);
    CHECK(runCmd({"r9-db-query", "intel-client", "--offline", "--sample-count", "5"},
                 amdFactory, env) == 0);
    CHECK(runCmd({"r9-bt-remote", "status"}, amdFactory, env) == 0);
    CHECK(amdState->factoryCalls == callsAfterLive);
    CHECK(amdState->msrReads == 0u && amdState->msrWrites == 0u && amdState->ioOps == 0u);

    // 6. Positive check: GenuineIntel still succeeds on all 4 live D12 paths!
    auto intelState = std::make_shared<MockHwState>();
    intelState->cpuVendorMode = 2; // GenuineIntel
    const BackendFactory intelFactory = makeMockFactory(intelState);
    CHECK(runCmd({"r9-db-query", "intelvf", "--apply", "--virtual-clock", "--is-adl"},
                 intelFactory, env) == 0);
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "read-and-set", "--apply",
                  "--target-freq-mhz", "4600", "--cores", "18"},
                 intelFactory, env) == 0);
    CHECK(runCmd({"r9-db-query", "hedt-query", "--mode", "check-bios", "--live-ec",
                  "--mobo", "ROG RAMPAGE VI EXTREME ENCORE",
                  "--cpu-brand", "Intel Core i9-10980XE"},
                 intelFactory, env) == 0);
    CHECK(runCmd({"r9-db-query", "intel-client", "--apply", "--virtual-clock", "--sample-count", "10"},
                 intelFactory, env) == 0);
}

} // namespace

int main() {
    testCatalogAndDispatch();
    testDbDieSense();
    testDbEffEval();
    testDbIntelVf();
    testDbHedtQuery();
    testDbIntelClient();
    testBtStatusAndCodecRoundTrip();
    testBtSessionLifecycle();
    testAmdHostRefusesIntelOnlyLivePaths();

    std::cout << "r9_d12_cli_test: PASS (" << gScenarios
              << " scenarios, " << gAssertions << " assertions)" << std::endl;
    return 0;
}
