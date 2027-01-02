// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d11_cmd.h"

#include "core/bounded_json.h"
#include "core/hardware.h"
#include "core/r84_s07_ui_util.h"
#include "core/r9_parity_catalog.h"
#include "platform/linux_r9_devices.h"

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <atomic>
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
#include <utility>
#include <vector>

using namespace octool::cli;
using namespace octool::core;
using octool::core::capture_json::Json;

namespace {

std::atomic<unsigned> gTempCounter(0u);
unsigned gTestsPassed = 0u;

class TempFile {
public:
    explicit TempFile(const std::string &suffix) {
        const char *dir = std::getenv("TMPDIR");
        if (!dir || !*dir) dir = std::getenv("TEMP");
        if (!dir || !*dir) dir = std::getenv("TMP");
#ifdef __linux__
        if (!dir || !*dir) dir = "/tmp";
#else
        if (!dir || !*dir) dir = ".";
#endif
        const unsigned id = ++gTempCounter;
        std::ostringstream oss;
        oss << dir;
        if (!oss.str().empty()) {
            const char last = oss.str()[oss.str().size() - 1u];
            if (last != '/' && last != '\\') oss << '/';
        }
        oss << "octool_r9_d11_test_" << id << "_" << suffix;
        path_ = oss.str();
    }

    ~TempFile() {
        if (!path_.empty()) {
            std::remove(path_.c_str());
        }
    }

    const std::string &path() const { return path_; }

    void writeText(const std::string &text) const {
        std::ofstream ofs(path_.c_str(), std::ios::binary | std::ios::trunc);
        assert(ofs.good());
        ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
        ofs.flush();
        assert(ofs.good());
    }

    std::string readText() const {
        std::ifstream ifs(path_.c_str(), std::ios::binary);
        assert(ifs.good());
        std::ostringstream oss;
        oss << ifs.rdbuf();
        return oss.str();
    }

private:
    std::string path_;
};

// Mock HardwareBackend simulating:
//  - Space::Io  0x66/0x62 banked EC RAM (for live R8EcPortTransport / vclamp-monitor)
//  - Space::Msr 0x19C / 0x1B1 / 0x198 / 0x150 (for intel-temp-freq, pf-monitor, SPR OC mailbox)
//  - Space::Pci config space (for SPR 8086:3252 + 0x80 BCLK scratch)
class MockD11Backend final : public HardwareBackend {
public:
    struct MsrWriteLog {
        unsigned cpu;
        std::uint32_t reg;
        std::uint64_t value;
    };
    struct PciWriteLog {
        unsigned bus;
        unsigned dev;
        unsigned fn;
        std::uint16_t off;
        std::uint32_t value;
    };

    MockD11Backend()
        : sprMailboxReadback_(UINT64_C(0x0000000055A00032)),
          sprAlwaysBusy_(false),
          ecIoOps_(0u),
          ecSmbusEnabled_(false),
          mockVrm2206Present_(false),
          mockVrm2206RawVout_(0x02A0u),
          mockVrm2206RawPout_(0x1891u),
          mockVrm2206RawTemp_(0x003Du),
          ecState_(EcIdle),
          ecBank_(0u),
          ecAddr_(0u),
          ecObfReady_(false),
          ecObfVal_(0u),
          hasLastSmnE0_(false),
          lastSmnE0_(0u) {}

    void enableEcSmbusVrm2206(bool present,
                              std::uint16_t rawVout = 0x02A0u,
                              std::uint16_t rawPout = 0x1891u,
                              std::uint16_t rawTemp = 0x003Du) {
        ecSmbusEnabled_ = true;
        mockVrm2206Present_ = present;
        mockVrm2206RawVout_ = rawVout;
        mockVrm2206RawPout_ = rawPout;
        mockVrm2206RawTemp_ = rawTemp;
    }

    void setEcByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t val) {
        ecRam_[std::make_pair(bank, offset)] = val;
    }

    void setMsr(unsigned cpu, std::uint32_t reg, std::uint64_t val) {
        msrs_[std::make_pair(cpu, reg)] = val;
    }

    void setPci(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off, std::uint32_t val) {
        pcis_[pciKey(bus, dev, fn, off)] = val;
    }

    void setSmn(std::uint32_t addr, std::uint32_t val) {
        smn_[addr] = val;
    }

    void setCpuId(unsigned cpu, std::uint32_t leaf,
                  std::uint32_t eax, std::uint32_t ebx, std::uint32_t ecx, std::uint32_t edx) {
        CpuIdReply r;
        r.error = 0;
        r.words[0] = eax;
        r.words[1] = ebx;
        r.words[2] = ecx;
        r.words[3] = edx;
        cpuids_[std::make_pair(cpu, leaf)] = r;
    }

    void setVendorString(const char vendor12[12], unsigned cpu = 0u) {
        const std::uint32_t ebx =
            static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[0])) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[1])) << 8u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[2])) << 16u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[3])) << 24u);
        const std::uint32_t edx =
            static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[4])) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[5])) << 8u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[6])) << 16u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[7])) << 24u);
        const std::uint32_t ecx =
            static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[8])) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[9])) << 8u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[10])) << 16u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[11])) << 24u);
        setCpuId(cpu, 0u, 0x10u, ebx, ecx, edx);
    }

    Reply execute(const Request &req) override {
        Reply r;
        if (req.space == Space::Io) {
            return handleIo(req);
        }
        if (req.space == Space::Msr) {
            return handleMsr(req);
        }
        if (req.space == Space::Pci) {
            return handlePci(req);
        }
        r.error = -EOPNOTSUPP;
        return r;
    }

    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t) override {
        auto it = cpuids_.find(std::make_pair(cpu, leaf));
        if (it == cpuids_.end() && cpu != 0u) {
            it = cpuids_.find(std::make_pair(0u, leaf));
        }
        if (it != cpuids_.end()) return it->second;
        CpuIdReply r;
        r.error = -EOPNOTSUPP;
        return r;
    }

    Backend backend(Space) const override { return Backend::Direct; }

    std::uint64_t sprMailboxReadback_;
    bool sprAlwaysBusy_;
    unsigned ecIoOps_;
    std::vector<MsrWriteLog> msrWrites_;
    std::vector<PciWriteLog> pciWrites_;
    std::vector<std::pair<unsigned, std::uint32_t>> msrReads_;

private:
    enum EcState { EcIdle, EcExpectWriteAddr, EcExpectWriteVal, EcExpectReadAddr };

    void dispatchMockEcSmbusCmd(std::uint8_t opcode) {
        const std::uint8_t addr = ecRam_[std::make_pair(static_cast<std::uint8_t>(0u), static_cast<std::uint8_t>(0x02u))];
        const std::uint8_t reg = ecRam_[std::make_pair(static_cast<std::uint8_t>(0u), static_cast<std::uint8_t>(0x03u))];
        const auto setB0 = [this](std::uint8_t off, std::uint8_t v) {
            ecRam_[std::make_pair(static_cast<std::uint8_t>(0u), off)] = v;
        };
        if (!mockVrm2206Present_ || addr != 0x86u) {
            setB0(0x01u, 0x81u); // Done + NACK/error -> Miss
            return;
        }
        if (opcode == 0x06u) {
            setB0(0x01u, 0x80u);
            return;
        }
        if (opcode == 0x07u) {
            setB0(0x04u, (reg == 0x20u) ? 0x17u : 0x00u);
            setB0(0x01u, 0x80u);
            return;
        }
        if ((opcode == 0x31u || opcode == 0x0bu) && reg == 0x99u) {
            setB0(0x04u, 0x02u); // ASP2206 / vrm2206 ID
            setB0(0x01u, 0x80u);
            return;
        }
        if (opcode == 0x09u) {
            std::uint16_t word = 0u;
            if (reg == 0x8bu) word = mockVrm2206RawVout_;
            else if (reg == 0x96u) word = mockVrm2206RawPout_;
            else if (reg == 0x8du) word = mockVrm2206RawTemp_;
            else {
                setB0(0x01u, 0x81u);
                return;
            }
            setB0(0x04u, static_cast<std::uint8_t>(word & 0xffu));
            setB0(0x05u, static_cast<std::uint8_t>((word >> 8u) & 0xffu));
            setB0(0x01u, 0x80u);
            return;
        }
        setB0(0x01u, 0x81u);
    }

    static std::uint64_t pciKey(unsigned b, unsigned d, unsigned f, std::uint16_t off) {
        return (static_cast<std::uint64_t>(b) << 32u) |
               (static_cast<std::uint64_t>(d) << 24u) |
               (static_cast<std::uint64_t>(f) << 16u) |
               static_cast<std::uint64_t>(off);
    }

    Reply handleIo(const Request &req) {
        Reply r;
        const std::uint16_t port = static_cast<std::uint16_t>(req.address);
        if (port == 0x66u) {
            ++ecIoOps_;
            if (!req.write) {
                // Bit 1 (IBF) = 0 always ready; Bit 0 (OBF) = ecObfReady_
                r.value = ecObfReady_ ? 0x01u : 0x00u;
                return r;
            }
            const std::uint8_t cmd = static_cast<std::uint8_t>(req.value & 0xffu);
            if (cmd == 0x81u) {
                ecState_ = EcExpectWriteAddr;
            } else if (cmd == 0x80u) {
                ecState_ = EcExpectReadAddr;
            }
            return r;
        }
        if (port == 0x62u) {
            ++ecIoOps_;
            if (!req.write) {
                r.value = ecObfVal_;
                ecObfReady_ = false;
                return r;
            }
            const std::uint8_t val = static_cast<std::uint8_t>(req.value & 0xffu);
            if (ecState_ == EcExpectWriteAddr) {
                ecAddr_ = val;
                ecState_ = EcExpectWriteVal;
            } else if (ecState_ == EcExpectWriteVal) {
                if (ecAddr_ == 0xffu) {
                    ecBank_ = val;
                } else {
                    ecRam_[std::make_pair(ecBank_, ecAddr_)] = val;
                    if (ecSmbusEnabled_ && ecBank_ == 0u && ecAddr_ == 0x00u) {
                        dispatchMockEcSmbusCmd(val);
                    }
                }
                ecState_ = EcIdle;
            } else if (ecState_ == EcExpectReadAddr) {
                const auto it = ecRam_.find(std::make_pair(ecBank_, val));
                if (it == ecRam_.end()) {
                    r.error = -ENOENT;
                    ecState_ = EcIdle;
                    return r;
                }
                ecObfVal_ = it->second;
                ecObfReady_ = true;
                ecState_ = EcIdle;
            }
            return r;
        }
        r.error = -EOPNOTSUPP;
        return r;
    }

    Reply handleMsr(const Request &req) {
        Reply r;
        const std::uint32_t reg = static_cast<std::uint32_t>(req.address);
        if (req.write) {
            MsrWriteLog rec;
            rec.cpu = req.cpu;
            rec.reg = reg;
            rec.value = req.value;
            msrWrites_.push_back(rec);
            if (reg == 0x150u && ((req.value >> 32u) == 0x80000010u)) {
                msrs_[std::make_pair(req.cpu, reg)] = sprMailboxReadback_;
            }
            return r;
        }
        msrReads_.push_back(std::make_pair(req.cpu, reg));
        if (reg == 0x150u && sprAlwaysBusy_) {
            r.value = (UINT64_C(1) << 63u) | UINT64_C(0x55A00032);
            return r;
        }
        const auto it = msrs_.find(std::make_pair(req.cpu, reg));
        if (it == msrs_.end()) {
            r.error = -ENOENT;
            return r;
        }
        r.value = it->second;
        return r;
    }

    Reply handlePci(const Request &req) {
        Reply r;
        const std::uint16_t off = static_cast<std::uint16_t>(req.address);
        const std::uint64_t k = pciKey(req.bus, req.device, req.function, off);
        if (req.write) {
            PciWriteLog rec;
            rec.bus = req.bus;
            rec.dev = req.device;
            rec.fn = req.function;
            rec.off = off;
            rec.value = static_cast<std::uint32_t>(req.value);
            pciWrites_.push_back(rec);
            pcis_[k] = rec.value;
            if (req.bus == 0u && req.device == 0u && req.function == 0u && off == 0xE0u) {
                lastSmnE0_ = rec.value;
                hasLastSmnE0_ = true;
            }
            return r;
        }
        if (req.bus == 0u && req.device == 0u && req.function == 0u && off == 0xE4u && hasLastSmnE0_) {
            const auto smnIt = smn_.find(lastSmnE0_);
            if (smnIt != smn_.end()) {
                r.value = smnIt->second;
                return r;
            }
        }
        const auto it = pcis_.find(k);
        if (it == pcis_.end()) {
            r.error = -ENOENT;
            return r;
        }
        r.value = it->second;
        return r;
    }

    bool ecSmbusEnabled_;
    bool mockVrm2206Present_;
    std::uint16_t mockVrm2206RawVout_;
    std::uint16_t mockVrm2206RawPout_;
    std::uint16_t mockVrm2206RawTemp_;
    EcState ecState_;
    std::uint8_t ecBank_;
    std::uint8_t ecAddr_;
    bool ecObfReady_;
    std::uint8_t ecObfVal_;
    bool hasLastSmnE0_;
    std::uint32_t lastSmnE0_;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> ecRam_;
    std::map<std::pair<unsigned, std::uint32_t>, std::uint64_t> msrs_;
    std::map<std::uint64_t, std::uint32_t> pcis_;
    std::map<std::uint32_t, std::uint32_t> smn_;
    std::map<std::pair<unsigned, std::uint32_t>, CpuIdReply> cpuids_;
};

class BorrowedBackend final : public HardwareBackend {
public:
    explicit BorrowedBackend(HardwareBackend &target) : target_(target) {}
    Reply execute(const Request &r) override { return target_.execute(r); }
    CpuIdReply cpuid(unsigned c, std::uint32_t l, std::uint32_t s) override {
        return target_.cpuid(c, l, s);
    }
    Backend backend(Space s) const override { return target_.backend(s); }

private:
    HardwareBackend &target_;
};

Json parseEnvelope(const std::string &jsonText) {
    capture_json::Parser p(jsonText, 256u * 1024u, 32768u);
    const Json root = p.parse();
    assert(root.kind == Json::Object);
    assert(root.has("schema_version") && root.at("schema_version").text == "1");
    assert(root.has("command") && root.has("ok") && root.has("error") &&
           root.has("error_message") && root.has("data"));
    return root;
}

Json runCmd(const std::vector<std::string> &args,
            int expectedCode,
            MockD11Backend *mockBackend,
            unsigned &factoryCallsOut) {
    factoryCallsOut = 0u;
    std::ostringstream out;
    BackendFactory factory = [mockBackend, &factoryCallsOut]() -> std::unique_ptr<HardwareBackend> {
        ++factoryCallsOut;
        if (!mockBackend) return std::unique_ptr<HardwareBackend>();
        return std::unique_ptr<HardwareBackend>(new BorrowedBackend(*mockBackend));
    };
    const int rc = runR9D11Command(args, out, factory);
    if (rc != expectedCode) {
        std::cerr << "Expected rc=" << expectedCode << " got rc=" << rc
                  << " output=" << out.str() << '\n';
    }
    assert(rc == expectedCode);
    const Json env = parseEnvelope(out.str());
    assert((env.at("ok").text == "true") == (expectedCode == 0));
    return env;
}

double jsonDoubleVal(const Json &v) {
    assert(v.kind == Json::Number);
    return std::strtod(v.text.c_str(), nullptr);
}

bool nearEq(double a, double b, double eps = 1e-4) {
    return std::fabs(a - b) <= eps;
}

// ---------------------------------------------------------------------------
// 1. Parity catalog & dispatch tests
// ---------------------------------------------------------------------------
void testCatalogAndDispatch() {
    assert(isR9D11Command("r9-ui-util"));
    assert(!isR9D11Command("r9-parity"));
    assert(!isR9D11Command("r9-i3c"));
    assert(!isR9D11Command(""));

    const R9ParityEntry *entry = findR9ParityByCliCommand("r9-ui-util");
    assert(entry != nullptr);
    assert(entry->featureId == "r9.d11.ui_util");
    assert(entry->domain == "D11");
    assert(entry->safety == R9WriteSafety::ExplicitApplyConfirm);
    assert(entry->supportsLive && entry->supportsOffline);
    assert(entry->cliSubcommands.size() == 8u);

    const std::string help(r9D11HelpAppendix());
    assert(help.find("r9-ui-util") != std::string::npos);
    for (std::size_t i = 0; i < entry->cliSubcommands.size(); ++i) {
        assert(help.find(entry->cliSubcommands[i]) != std::string::npos);
    }

    unsigned calls = 0u;
    runCmd({"r9-ui-util"}, 2, nullptr, calls);
    assert(calls == 0u);
    runCmd({"r9-ui-util", "not-a-subcommand"}, 2, nullptr, calls);
    assert(calls == 0u);
    runCmd({"wrong-cmd", "font-size"}, 2, nullptr, calls);
    assert(calls == 0u);
    runCmd({"r9-ui-util", "font-size", "--unknown-flag"}, 2, nullptr, calls);
    assert(calls == 0u);
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// 2. font-size subcommand
// ---------------------------------------------------------------------------
void testFontSize() {
    unsigned calls = 0u;

    // Default inspect
    {
        const Json env = runCmd({"r9-ui-util", "font-size", "--json"}, 0, nullptr, calls);
        assert(calls == 0u);
        const Json &d = env.at("data");
        assert(d.at("subcommand").text == "font-size");
        assert(d.at("applied").text == "false");
        assert(d.at("min_safe_point_size").text == "6");
        assert(d.at("max_safe_point_size").text == "48");
    }

    // Valid safe apply preserving monospace family
    {
        const Json env = runCmd({"r9-ui-util", "font-size", "--size", "14"}, 0, nullptr, calls);
        assert(calls == 0u);
        const Json &d = env.at("data");
        assert(d.at("applied").text == "true");
        assert(d.at("clamped").text == "false");
        assert(d.at("applied_point_size").text == "14");
        assert(d.at("preserved_widget_families").text == "true");
        assert(d.at("stylesheet_refreshes").text == "1");
        assert(d.at("widgets").items[0].at("family").text == "Courier 10 Pitch");
        assert(d.at("widgets").items[0].at("point_size").text == "14");
    }

    // Out of bounds rejected in safe mode
    {
        const Json env = runCmd({"r9-ui-util", "font-size", "--size", "99"}, 2, nullptr, calls);
        assert(calls == 0u);
        assert(std::strtol(env.at("error").text.c_str(), nullptr, 10) == -ERANGE);
        assert(env.at("data").at("applied").text == "false");
    }

    // Out of bounds clamped with --clamp
    {
        const Json env = runCmd({"r9-ui-util", "font-size", "--size", "99", "--clamp"}, 0, nullptr, calls);
        assert(calls == 0u);
        assert(env.at("data").at("clamped").text == "true");
        assert(env.at("data").at("applied_point_size").text == "48");
    }

    // Replay mode allows > 48
    {
        const Json env = runCmd({"r9-ui-util", "font-size", "--size", "72", "--mode", "replay"}, 0, nullptr, calls);
        assert(calls == 0u);
        assert(env.at("data").at("applied_point_size").text == "72");
    }

    // Old-ELF overwrite witness clobbers widget family
    {
        const Json env = runCmd({"r9-ui-util", "font-size", "--size", "13", "--old-elf-witness"}, 0, nullptr, calls);
        assert(calls == 0u);
        assert(env.at("data").at("preserved_widget_families").text == "false");
    }

    // Board-panel capture + edit override
    {
        TempFile cap("font_bp.json");
        cap.writeText(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s07-font-control\",\"pci_vendor\":32902,"
            "\"inputs\":{\"initial_point_size\":10,\"point_size_text\":\"12\",\"mode\":\"safe\"}}");
        const Json env1 = runCmd({"r9-ui-util", "font-size", "--capture", cap.path()}, 0, nullptr, calls);
        assert(calls == 0u);
        assert(env1.at("data").at("capture_action").text == "r84-s07-font-control");

        const Json env2 = runCmd({"r9-ui-util", "font-size", "--capture", cap.path(), "--size", "16"},
                                 0, nullptr, calls);
        assert(calls == 0u);
        const Json &fields = env2.at("data").at("fields");
        bool saw16 = false;
        for (std::size_t i = 0; i < fields.items.size(); ++i) {
            if (fields.items[i].at("control").text == "applied_point_size" &&
                fields.items[i].at("raw").text == "16") {
                saw16 = true;
            }
        }
        assert(saw16);
    }

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// 3. plot-export subcommand
// ---------------------------------------------------------------------------
void testPlotExport() {
    unsigned calls = 0u;

    // mwindow4 with custom points & CSV export to file
    {
        TempFile outCsv("plot_out.csv");
        const Json env = runCmd({
            "r9-ui-util", "plot-export", "--variant", "mwindow4",
            "--points", "0:1000,50:1250,100:1400",
            "--title", "VF Curve", "--format", "csv",
            "--audit-teardown", "--output", outCsv.path()
        }, 0, nullptr, calls);
        assert(calls == 0u);
        const Json &d = env.at("data");
        assert(d.at("variant").text == "mwindow4");
        assert(d.at("segment_count").text == "2");
        assert(d.at("teardown_audit").at("uninit_member38_guarded").text == "true");
        assert(d.at("csv").text.find("curve,index,x,y\n") == 0u);
        const std::string written = outCsv.readText();
        assert(written.find("100,1400") != std::string::npos);
    }

    // mwindow5 & mwindow6
    {
        const Json e5 = runCmd({"r9-ui-util", "plot-export", "--variant", "mwindow5",
                                "--width", "1200", "--height", "800"}, 0, nullptr, calls);
        assert(calls == 0u);
        assert(e5.at("data").at("marker_count").text == "9");
        assert(nearEq(jsonDoubleVal(e5.at("data").at("plot_width")), 1080.0));

        const Json e6 = runCmd({"r9-ui-util", "plot-export", "--variant", "mwindow6"}, 0, nullptr, calls);
        assert(calls == 0u);
        assert(e6.at("data").at("teardown_audit").at("uninit_member38_guarded").text == "true");
    }

    // mwindow7 safe vs replay
    {
        const Json eSafe = runCmd({
            "r9-ui-util", "plot-export", "--variant", "mwindow7",
            "--curve0-visible", "false", "--mode", "safe"
        }, 0, nullptr, calls);
        assert(calls == 0u);
        assert(eSafe.at("data").at("resize_rc").text == "0");
        assert(eSafe.at("data").at("right_release_connections").text == "1");
        assert(eSafe.at("data").at("curve_visible").items[0].text == "false");

        const Json eReplay = runCmd({
            "r9-ui-util", "plot-export", "--variant", "mwindow7", "--mode", "replay"
        }, 0, nullptr, calls);
        assert(calls == 0u);
        assert(std::strtol(eReplay.at("data").at("resize_rc").text.c_str(), nullptr, 10) == -ENOENT);
        assert(eReplay.at("data").at("right_release_connections").text == "0");
    }

    // chart + Callout safe vs replay teardown audit
    {
        const Json eSafe = runCmd({"r9-ui-util", "plot-export", "--variant", "chart", "--mode", "safe"},
                                  0, nullptr, calls);
        assert(calls == 0u);
        assert(eSafe.at("data").at("chart_teardown_audit").at("all_owned_resources_freed").text == "true");
        assert(eSafe.at("data").at("callout_teardown_audit").at("uaf_avoided").text == "true");
        assert(eSafe.at("data").at("callout_teardown_audit").at("legacy_would_destroy_chart").text == "false");

        const Json eReplay = runCmd({"r9-ui-util", "plot-export", "--variant", "chart", "--mode", "replay"},
                                    0, nullptr, calls);
        assert(calls == 0u);
        assert(eReplay.at("data").at("chart_teardown_audit").at("leaked_axis2_count").text == "7");
        assert(eReplay.at("data").at("callout_teardown_audit").at("legacy_would_destroy_chart").text == "true");
    }

    // plot-view & inventory
    {
        const Json eView = runCmd({"r9-ui-util", "plot-export", "--variant", "plot-view", "--wheel-delta", "120"},
                                  0, nullptr, calls);
        assert(calls == 0u);
        assert(eView.at("data").at("zoom_triggered").text == "true");
        assert(eView.at("data").at("view2_right_release_rc").text == "0");

        const Json eInv = runCmd({"r9-ui-util", "plot-export", "--variant", "inventory"}, 0, nullptr, calls);
        assert(calls == 0u);
        assert(eInv.at("data").at("class_inventory_count").text == "18");
    }

    // Board-panel capture decode (r84-s07-mwindow-curve)
    {
        TempFile cap("plot_bp.json");
        cap.writeText(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s07-mwindow-curve\",\"pci_vendor\":32902,"
            "\"inputs\":{\"variant\":\"mwindow7\",\"mode\":\"safe\",\"points\":[[10,1000],[20,1100]]}}");
        const Json env = runCmd({"r9-ui-util", "plot-export", "--capture", cap.path(),
                                 "--curve0-visible", "false"}, 0, nullptr, calls);
        assert(calls == 0u);
        assert(env.at("data").at("capture_action").text == "r84-s07-mwindow-curve");
    }

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// 4. affinity-list subcommand
// ---------------------------------------------------------------------------
void testAffinityList() {
    unsigned calls = 0u;
    TempFile cap("aff_list.json");
    cap.writeText(
        "{\"logical_cpus\":8,"
        "\"topology\":["
        "{\"cpu\":0,\"package\":0,\"core\":0,\"online\":true},"
        "{\"cpu\":1,\"package\":0,\"core\":0,\"online\":true},"
        "{\"cpu\":2,\"package\":0,\"core\":1,\"online\":true},"
        "{\"cpu\":3,\"package\":0,\"core\":1,\"online\":false}],"
        "\"processes\":["
        "{\"pid\":100,\"name\":\"systemd\",\"cpus\":[0,1,2,3]},"
        "{\"pid\":200,\"name\":\"bench\",\"cpus\":[0,2]},"
        "{\"pid\":300,\"name\":\"worker\",\"cpus\":[1,3]}]}");

    // Full list
    {
        const Json env = runCmd({"r9-ui-util", "affinity-list", "--capture", cap.path()}, 0, nullptr, calls);
        assert(calls == 0u);
        const Json &d = env.at("data");
        assert(d.at("logical_cpu_count").text == "8");
        assert(d.at("online_cpu_count").text == "3");
        assert(d.at("total_processes").text == "3");
        assert(d.at("matched_processes").text == "3");
    }

    // Name filter with .exe stem match
    {
        const Json env = runCmd({"r9-ui-util", "affinity-list", "--capture", cap.path(),
                                 "--name", "bench.exe", "--include-affinity"}, 0, nullptr, calls);
        assert(calls == 0u);
        const Json &procs = env.at("data").at("processes");
        assert(procs.items.size() == 1u);
        assert(procs.items[0].at("pid").text == "200");
        assert(procs.items[0].at("affinity_cpus").items.size() == 2u);
    }

    // Missing PID -> -ESRCH (exit 3)
    {
        const Json env = runCmd({"r9-ui-util", "affinity-list", "--capture", cap.path(),
                                 "--pid", "99999"}, 3, nullptr, calls);
        assert(calls == 0u);
        assert(std::strtol(env.at("error").text.c_str(), nullptr, 10) == -ESRCH);
    }

    // Invalid --pid 0 -> exit 2
    {
        runCmd({"r9-ui-util", "affinity-list", "--pid", "0"}, 2, nullptr, calls);
        assert(calls == 0u);
    }

#ifdef __linux__
    // Live read-only smoke test on Linux host (zero kmod factory calls)
    {
        const Json env = runCmd({"r9-ui-util", "affinity-list", "--limit", "5"}, 0, nullptr, calls);
        assert(calls == 0u);
        assert(env.at("data").at("os_device_accessed").text == "true");
        assert(env.at("data").at("hardware_accessed").text == "false");
    }
#endif

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// 5. affinity-apply subcommand & strict --apply gate
// ---------------------------------------------------------------------------
void testAffinityApply() {
    unsigned calls = 0u;
    TempFile cap("aff_apply.json");
    cap.writeText(
        "{\"logical_cpus\":16,"
        "\"processes\":["
        "{\"pid\":100,\"name\":\"bg_svc\"},"
        "{\"pid\":200,\"name\":\"bench\"},"
        "{\"pid\":300,\"name\":\"helper\"}]}");

    // STRICT --apply gate checks (must fail with exit 2 and ZERO calls!)
    {
        const Json e1 = runCmd({"r9-ui-util", "affinity-apply", "--pid", "200", "--threads", "0 2",
                                "--capture", cap.path()}, 2, nullptr, calls);
        assert(calls == 0u);
        assert(e1.at("data").at("requires_apply").text == "true");

        runCmd({"r9-ui-util", "affinity-apply", "--dump", "--threads", "0 1",
                "--capture", cap.path()}, 2, nullptr, calls);
        assert(calls == 0u);

        runCmd({"r9-ui-util", "affinity-apply", "--process", "bench", "--threads", "0 2",
                "--capture", cap.path()}, 2, nullptr, calls);
        assert(calls == 0u);
    }

    // Direct PID apply offline
    {
        const Json env = runCmd({"r9-ui-util", "affinity-apply", "--apply",
                                 "--pid", "200", "--threads", "0,2,4",
                                 "--capture", cap.path()}, 0, nullptr, calls);
        assert(calls == 0u);
        const Json &d = env.at("data");
        assert(d.at("operation").text == "pid");
        assert(d.at("parsed_cpu_ids").items.size() == 3u);
        assert(d.at("mask_words_hex").items[0].text == "0x0000000000000015");
        assert(d.at("legacy_oob_overread_avoided").text == "true");
        assert(d.at("updated_pids").items.size() == 1u);
        assert(d.at("updated_pids").items[0].text == "200");
    }

    // Dump affinity with exempt process
    {
        const Json env = runCmd({"r9-ui-util", "affinity-apply", "--apply",
                                 "--dump", "--threads", "0 1", "--exempt", "bench.exe",
                                 "--capture", cap.path()}, 0, nullptr, calls);
        assert(calls == 0u);
        const Json &d = env.at("data");
        assert(d.at("operation").text == "dump");
        assert(d.at("matched_processes").text == "2");
        assert(d.at("skipped_processes").text == "1");
        assert(d.at("updated_pids").items.size() == 2u);
    }

    // Process ALT+D (all threads) & ALT+E (custom subset) & replay stub
    {
        const Json eD = runCmd({"r9-ui-util", "affinity-apply", "--apply",
                                "--process", "bench.exe", "--hotkey", "alt-d",
                                "--capture", cap.path()}, 0, nullptr, calls);
        assert(calls == 0u);
        assert(eD.at("data").at("matched_processes").text == "1");
        assert(eD.at("data").at("updated_pids").items[0].text == "200");

        const Json eReplay = runCmd({"r9-ui-util", "affinity-apply", "--apply",
                                     "--process", "bench", "--hotkey", "alt-e", "--alt-e", "2 3",
                                     "--mode", "replay", "--capture", cap.path()}, 0, nullptr, calls);
        assert(calls == 0u);
        assert(eReplay.at("data").at("legacy_linux_noop_stub").text == "true");
    }

    // Bad thread token / out-of-range thread ID rejected
    {
        runCmd({"r9-ui-util", "affinity-apply", "--apply",
                "--pid", "200", "--threads", "0 bad", "--capture", cap.path()}, 2, nullptr, calls);
        assert(calls == 0u);

        const Json eOob = runCmd({"r9-ui-util", "affinity-apply", "--apply",
                                  "--pid", "200", "--threads", "99", "--capture", cap.path()},
                                 2, nullptr, calls);
        assert(calls == 0u);
        assert(std::strtol(eOob.at("error").text.c_str(), nullptr, 10) == -ERANGE);
    }

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// 6. affinity-oc subcommand, --apply gate, and live mock HW execution
// ---------------------------------------------------------------------------
void testAffinityOc() {
    unsigned calls = 0u;

    // STRICT --apply gate (must block BEFORE factory() is called!)
    {
        MockD11Backend hw;
        const Json env = runCmd({
            "r9-ui-util", "affinity-oc", "--platform", "intel-spr",
            "--vcore-mv", "1350", "--ratio", "50"
        }, 2, &hw, calls);
        assert(calls == 0u);
        assert(env.at("data").at("requires_apply").text == "true");
        assert(hw.msrWrites_.empty());
        assert(hw.pciWrites_.empty());
    }

    // Offline board-panel capture (r84-s07-affinity-oc) with VCore clamp > 1850mV
    {
        TempFile cap("oc_bp.json");
        cap.writeText(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s07-affinity-oc\",\"pci_vendor\":32902,"
            "\"inputs\":{\"logical_cpus\":16,\"threads\":\"0 2 4\","
            "\"ratio\":52,\"vcore_mv\":2200,\"current_ratio\":40,\"current_vcore_mv\":1200}}");
        const Json env = runCmd({"r9-ui-util", "affinity-oc", "--apply", "--capture", cap.path()},
                                0, nullptr, calls);
        assert(calls == 0u);
        assert(env.at("data").at("capture_action").text == "r84-s07-affinity-oc");
        const Json &fields = env.at("data").at("fields");
        bool sawClamped = false;
        for (std::size_t i = 0; i < fields.items.size(); ++i) {
            if (fields.items[i].at("control").text == "applied_vcore_mv" &&
                fields.items[i].at("raw").text == "1850") {
                sawClamped = true;
            }
        }
        assert(sawClamped);
    }

    // Offline direct capture downshift (Ratio before VCore)
    {
        TempFile cap("oc_down.json");
        cap.writeText(
            "{\"platform\":\"intel-adl\",\"wparam\":8,\"ratio\":36,\"vcore_mv\":1050,"
            "\"current_ratio\":50,\"current_vcore_mv\":1350}");
        const Json env = runCmd({"r9-ui-util", "affinity-oc", "--apply", "--capture", cap.path()},
                                0, nullptr, calls);
        assert(calls == 0u);
        const Json &d = env.at("data");
        assert(d.at("vcore_before_ratio").text == "false");
        assert(d.at("applied_ratio").text == "36");
        assert(d.at("applied_vcore_mv").text == "1050");
        assert(d.at("op_trace").items.size() == 2u);
        assert(d.at("op_trace").items[0].text.find("ratio:") == 0u);
        assert(d.at("op_trace").items[1].text.find("vcore:") == 0u);
    }

    // LIVE SPR MSR 0x150 OC mailbox + PCI 8086:3252 +0x80 BCLK write + 1850mV clamp
    {
        MockD11Backend hw;
        hw.setPci(0u, 30u, 2u, 0x80u, 0x42432710u); // "BC" magic + 100.00 MHz
        const Json env = runCmd({
            "r9-ui-util", "affinity-oc", "--apply",
            "--platform", "intel-spr", "--profile", "ctl-d",
            "--ratio", "52", "--vcore-mv", "2500", "--bclk-mhz", "102.5",
            "--current-ratio", "40", "--current-vcore-mv", "1200",
            "--has-spr-pci-bdf", "--spr-pci-bus", "0", "--spr-pci-device", "30", "--spr-pci-function", "2"
        }, 0, &hw, calls);
        assert(calls == 1u);
        const Json &d = env.at("data");
        assert(d.at("hardware_accessed").text == "true");
        assert(d.at("vcore_clamped").text == "true");
        assert(d.at("applied_vcore_mv").text == "1850");
        assert(d.at("vcore_before_ratio").text == "true");
        assert(hw.msrWrites_.size() == 2u);
        assert(hw.msrWrites_[0].reg == 0x150u && (hw.msrWrites_[0].value >> 32u) == 0x80000010u);
        assert(hw.msrWrites_[1].reg == 0x150u && (hw.msrWrites_[1].value >> 32u) == 0x80000011u);
        assert((hw.msrWrites_[1].value & 0x00100000u) != 0u); // Override bit 20
        assert((hw.msrWrites_[1].value & 0xFFE000FFu) == 0x55A00032u); // Preserved Ratio & Offset
        assert(hw.pciWrites_.size() == 1u);
        assert(hw.pciWrites_[0].bus == 0u && hw.pciWrites_[0].dev == 30u &&
               hw.pciWrites_[0].fn == 2u && hw.pciWrites_[0].off == 0x80u);
        assert(hw.pciWrites_[0].value == (0x42430000u | 10250u));
    }

    // LIVE SPR BCLK fail-closed when PCI 8086:3252 BDF is NOT configured
    {
        MockD11Backend hw;
        const Json env = runCmd({
            "r9-ui-util", "affinity-oc", "--apply",
            "--platform", "intel-spr", "--bclk-mhz", "102.5"
        }, 3, &hw, calls);
        assert(calls == 1u);
        assert(std::strtol(env.at("error").text.c_str(), nullptr, 10) == -ENODEV);
        assert(hw.pciWrites_.empty());
    }

    // LIVE SPR MSR 0x150 finite poll timeout (-ETIMEDOUT)
    {
        MockD11Backend hw;
        hw.sprAlwaysBusy_ = true;
        const Json env = runCmd({
            "r9-ui-util", "affinity-oc", "--apply",
            "--platform", "intel-spr", "--vcore-mv", "1300", "--max-spr-polls", "3"
        }, 3, &hw, calls);
        assert(calls == 1u);
        assert(std::strtol(env.at("error").text.c_str(), nullptr, 10) == -ETIMEDOUT);
    }

    // LIVE AMD TR5 ES NULL guard (-ENODEV, zero SIGSEGV)
    {
        MockD11Backend hw;
        const Json env = runCmd({
            "r9-ui-util", "affinity-oc", "--apply",
            "--platform", "amd-tr5", "--tr5-es", "--eclk-mode", "0", "--bclk-mhz", "101.0"
        }, 3, &hw, calls);
        assert(calls == 1u);
        assert(std::strtol(env.at("error").text.c_str(), nullptr, 10) == -ENODEV);
        assert(env.at("data").at("tr5_null_guard_triggered").text == "true");
    }

    // D11-H2: Offline AMD fractional ratio (54.25 -> 5425 MHz, not floored to 5400)
    {
        TempFile cap("oc_amd_frac.json");
        cap.writeText(
            "{\"platform\":\"amd-tr5\",\"wparam\":7,\"ratio\":54.25,\"current_ratio\":45}");
        const Json env = runCmd({"r9-ui-util", "affinity-oc", "--apply", "--capture", cap.path()},
                                0, nullptr, calls);
        assert(calls == 0u);
        assert(env.at("data").at("applied_freq_mhz").text == "5425");
    }

    // Null backend returns -ENODEV cleanly
    {
        const Json env = runCmd({
            "r9-ui-util", "affinity-oc", "--apply", "--ratio", "48"
        }, 3, nullptr, calls);
        assert(calls == 1u);
        assert(std::strtol(env.at("error").text.c_str(), nullptr, 10) == -ENODEV);
    }

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// 7. pf-monitor subcommand (offline, VRM=0 no-exit guard, live MSR)
// ---------------------------------------------------------------------------
void testPfMonitor() {
    unsigned calls = 0u;

    // Offline VRM 5 (vrm6926) with SIO_VCORE * 1.11 in mV (D11-H3)
    {
        const Json env = runCmd({
            "r9-ui-util", "pf-monitor", "--vrm-code", "5", "--use-sio-vcore-23b",
            "--sio-vcore-mv", "1200", "--vrm-power", "210", "--vrm-temp", "58"
        }, 0, nullptr, calls);
        assert(calls == 0u);
        const Json &d = env.at("data");
        assert(d.at("driver_tag").text == "vrm6926");
        assert(d.at("vrm_available").text == "true");
        assert(d.at("vrm_source").text == "offline_input");
        assert(nearEq(jsonDoubleVal(d.at("voltage_mv")), 1332.0));
        assert(d.at("polling_enabled").text == "true");
        assert(d.at("timer_interval_ms").text == "1000");
    }

    // VRM code 0 MUST NOT call exit(0) — returns -ENODEV safely in both safe & replay modes
    {
        const Json eSafe = runCmd({"r9-ui-util", "pf-monitor", "--vrm-code", "0", "--mode", "safe"},
                                  3, nullptr, calls);
        assert(calls == 0u);
        assert(std::strtol(eSafe.at("error").text.c_str(), nullptr, 10) == -ENODEV);
        assert(eSafe.at("data").at("would_exit_process").text == "false");

        const Json eReplay = runCmd({"r9-ui-util", "pf-monitor", "--vrm-code", "0", "--mode", "replay"},
                                    3, nullptr, calls);
        assert(calls == 0u);
        assert(std::strtol(eReplay.at("error").text.c_str(), nullptr, 10) == -ENODEV);
        assert(eReplay.at("data").at("would_exit_process").text == "true");
    }

    // Cores Scaling mode (--ctor-mode 2, D11-H4 exact ELF chart title)
    {
        const Json env = runCmd({"r9-ui-util", "pf-monitor", "--ctor-mode", "2"}, 0, nullptr, calls);
        assert(calls == 0u);
        assert(env.at("data").at("window_mode").text == "cores_scaling");
        assert(env.at("data").at("chart_title").text == "Number of Cores Scaling");
        assert(env.at("data").at("static_series_names").items.size() == 7u);
    }

    // Board-panel capture (r84-s07-pf-monitor)
    {
        TempFile cap("pf_bp.json");
        cap.writeText(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s07-pf-monitor\",\"pci_vendor\":32902,"
            "\"inputs\":{\"vrm_code\":4,\"vrm_voltage_v\":1.3,\"vrm_power_w\":195,\"vrm_temp_c\":55}}");
        const Json env = runCmd({"r9-ui-util", "pf-monitor", "--capture", cap.path()}, 0, nullptr, calls);
        assert(calls == 0u);
        assert(env.at("data").at("capture_action").text == "r84-s07-pf-monitor");
    }

    // LIVE MSR sampling + VRM code 4 (vrm2971): code-only without readings zeroes fake 1250/150/50
    {
        MockD11Backend hw;
        // CPU 0: Tj delta 30 -> 70C, ratio 50 -> 5025 MHz @ 100.5 BCLK
        // CPU 2: Tj delta 20 -> 80C, ratio 54 -> 5427 MHz @ 100.5 BCLK
        hw.setMsr(0u, 0x19Cu, static_cast<std::uint64_t>(30u) << 16u);
        hw.setMsr(2u, 0x19Cu, static_cast<std::uint64_t>(20u) << 16u);
        hw.setMsr(0u, 0x198u, static_cast<std::uint64_t>(50u) << 8u);
        hw.setMsr(2u, 0x198u, static_cast<std::uint64_t>(54u) << 8u);

        const Json env = runCmd({
            "r9-ui-util", "pf-monitor", "--live-msr", "--cpus", "0,2",
            "--tjmax", "100", "--bclk-mhz", "100.5", "--vrm-code", "4"
        }, 0, &hw, calls);
        assert(calls == 1u);
        const Json &d = env.at("data");
        assert(d.at("hardware_accessed").text == "true");
        assert(d.at("driver_tag").text == "vrm2971");
        assert(d.at("stop_ec_called").text == "true");
        assert(d.at("stop_br_called").text == "true");
        assert(d.at("vrm_available").text == "false");
        assert(d.at("vrm_source").text == "code_only_no_reading");
        assert(nearEq(jsonDoubleVal(d.at("voltage_mv")), 0.0));
        assert(nearEq(jsonDoubleVal(d.at("power_w")), 0.0));
        assert(nearEq(jsonDoubleVal(d.at("vrm_temp_c")), 0.0));
        assert(nearEq(jsonDoubleVal(d.at("avg_freq_mhz")), 5226.0));
        assert(nearEq(jsonDoubleVal(d.at("slowest_freq_mhz")), 5025.0));
        assert(nearEq(jsonDoubleVal(d.at("fastest_freq_mhz")), 5427.0));
        assert(nearEq(jsonDoubleVal(d.at("avg_core_temp_c")), 75.0));
        assert(nearEq(jsonDoubleVal(d.at("hottest_core_temp_c")), 80.0));
        assert(hw.ecIoOps_ == 0u);
    }

    // R16: Bare --live-msr (NO --vrm-*) MUST NOT emit fake 1250 mV / 150 W / 50 C placeholders!
    {
        MockD11Backend hw;
        hw.setMsr(0u, 0x19Cu, static_cast<std::uint64_t>(30u) << 16u);
        hw.setMsr(2u, 0x19Cu, static_cast<std::uint64_t>(20u) << 16u);
        hw.setMsr(0u, 0x198u, static_cast<std::uint64_t>(50u) << 8u);
        hw.setMsr(2u, 0x198u, static_cast<std::uint64_t>(54u) << 8u);

        const Json env = runCmd({
            "r9-ui-util", "pf-monitor", "--live-msr", "--cpus", "0,2",
            "--tjmax", "100", "--bclk-mhz", "100.5"
        }, 0, &hw, calls);
        assert(calls == 1u);
        const Json &d = env.at("data");
        assert(d.at("hardware_accessed").text == "true");
        assert(d.at("vrm_available").text == "false");
        assert(d.at("vrm_source").text == "unavailable");
        assert(d.at("vrm_code").text == "0");
        assert(d.at("driver_tag").text == "unavailable");
        assert(nearEq(jsonDoubleVal(d.at("voltage_mv")), 0.0));
        assert(nearEq(jsonDoubleVal(d.at("power_w")), 0.0));
        assert(nearEq(jsonDoubleVal(d.at("vrm_temp_c")), 0.0));
        assert(!nearEq(jsonDoubleVal(d.at("voltage_mv")), 1250.0));
        assert(!nearEq(jsonDoubleVal(d.at("power_w")), 150.0));
        assert(!nearEq(jsonDoubleVal(d.at("vrm_temp_c")), 50.0));
        assert(nearEq(jsonDoubleVal(d.at("avg_freq_mhz")), 5226.0));
        assert(nearEq(jsonDoubleVal(d.at("avg_core_temp_c")), 75.0));
        assert(hw.ecIoOps_ == 0u);

        // Explicit --live-msr --vrm-code 0 still fails with -ENODEV
        const Json eZero = runCmd({
            "r9-ui-util", "pf-monitor", "--live-msr", "--cpus", "0,2", "--vrm-code", "0"
        }, 3, &hw, calls);
        assert(calls == 1u);
        assert(std::strtol(eZero.at("error").text.c_str(), nullptr, 10) == -ENODEV);
        assert(eZero.at("data").at("vrm_available").text == "false");

        // Explicit live CLI override echoes caller values cleanly (vrm_source: "cli_override")
        const Json eOv = runCmd({
            "r9-ui-util", "pf-monitor", "--live-msr", "--cpus", "0,2",
            "--vrm-code", "4", "--vrm-voltage-mv", "1310", "--vrm-power", "480", "--vrm-temp", "72"
        }, 0, &hw, calls);
        assert(calls == 1u);
        const Json &dov = eOv.at("data");
        assert(dov.at("vrm_available").text == "true");
        assert(dov.at("vrm_source").text == "cli_override");
        assert(dov.at("driver_tag").text == "vrm2971");
        assert(nearEq(jsonDoubleVal(dov.at("voltage_mv")), 1310.0));
        assert(nearEq(jsonDoubleVal(dov.at("power_w")), 480.0));
        assert(nearEq(jsonDoubleVal(dov.at("vrm_temp_c")), 72.0));

        // Partial live override zeroes unprovided fields instead of leaking 150 W / 50 C
        const Json ePartial = runCmd({
            "r9-ui-util", "pf-monitor", "--live-msr", "--cpus", "0,2",
            "--vrm-code", "4", "--vrm-voltage-mv", "1310"
        }, 0, &hw, calls);
        assert(calls == 1u);
        assert(ePartial.at("data").at("vrm_available").text == "true");
        assert(ePartial.at("data").at("vrm_source").text == "cli_override");
        assert(nearEq(jsonDoubleVal(ePartial.at("data").at("voltage_mv")), 1310.0));
        assert(nearEq(jsonDoubleVal(ePartial.at("data").at("power_w")), 0.0));
        assert(nearEq(jsonDoubleVal(ePartial.at("data").at("vrm_temp_c")), 0.0));
    }

    // R16: Opt-in --live-msr --probe-vrm (live EC-SMBus VRM2206 hit + unavailable fallback + capture conflict)
    {
        MockD11Backend hwHit;
        hwHit.setMsr(0u, 0x19Cu, static_cast<std::uint64_t>(25u) << 16u);
        hwHit.setMsr(0u, 0x198u, static_cast<std::uint64_t>(52u) << 8u);
        hwHit.enableEcSmbusVrm2206(true, 0x02A0u, 0x1891u, 0x003Du); // 1312.5 mV / 290.0 W / 61.0 C

        const Json eHit = runCmd({
            "r9-ui-util", "pf-monitor", "--live-msr", "--probe-vrm", "--cpus", "0"
        }, 0, &hwHit, calls);
        assert(calls == 1u);
        const Json &dh = eHit.at("data");
        assert(dh.at("vrm_available").text == "true");
        assert(dh.at("vrm_source").text == "live_vrm");
        assert(dh.at("vrm_code").text == "14");
        assert(dh.at("driver_tag").text == "vrm2206");
        assert(nearEq(jsonDoubleVal(dh.at("voltage_mv")), 1312.5));
        assert(nearEq(jsonDoubleVal(dh.at("power_w")), 290.0));
        assert(nearEq(jsonDoubleVal(dh.at("vrm_temp_c")), 61.0));
        assert(nearEq(jsonDoubleVal(dh.at("avg_freq_mhz")), 5200.0));
        assert(nearEq(jsonDoubleVal(dh.at("avg_core_temp_c")), 75.0));
        assert(hwHit.ecIoOps_ > 0u);

        MockD11Backend hwMiss;
        hwMiss.setMsr(0u, 0x19Cu, static_cast<std::uint64_t>(25u) << 16u);
        hwMiss.setMsr(0u, 0x198u, static_cast<std::uint64_t>(52u) << 8u);
        hwMiss.enableEcSmbusVrm2206(false);

        const Json eMiss = runCmd({
            "r9-ui-util", "pf-monitor", "--live-msr", "--probe-vrm", "--cpus", "0"
        }, 0, &hwMiss, calls);
        assert(calls == 1u);
        const Json &dm = eMiss.at("data");
        assert(dm.at("vrm_available").text == "false");
        assert(dm.at("vrm_source").text == "probe_unavailable");
        assert(dm.at("vrm_code").text == "0");
        assert(dm.at("driver_tag").text == "unavailable");
        assert(nearEq(jsonDoubleVal(dm.at("voltage_mv")), 0.0));
        assert(nearEq(jsonDoubleVal(dm.at("power_w")), 0.0));
        assert(nearEq(jsonDoubleVal(dm.at("vrm_temp_c")), 0.0));
        assert(nearEq(jsonDoubleVal(dm.at("avg_freq_mhz")), 5200.0));

        // --probe-vrm combined with --capture is rejected with exit 2 (0 backend opens)
        runCmd({"r9-ui-util", "pf-monitor", "--probe-vrm", "--capture", "dummy.json"},
               2, &hwHit, calls);
        assert(calls == 0u);

        assert(std::string(r9D11HelpAppendix()).find("--probe-vrm") != std::string::npos);
    }

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// 8. vclamp-monitor subcommand (offline capture & live EC Bank 3 protocol)
// ---------------------------------------------------------------------------
void testVClampMonitor() {
    unsigned calls = 0u;

    // Conflicting --amd and --intel -> exit 2
    {
        runCmd({"r9-ui-util", "vclamp-monitor", "--amd", "--intel"}, 2, nullptr, calls);
        assert(calls == 0u);
    }

    // Board-panel capture (r84-s07-dynamic-vclamp)
    {
        TempFile cap("vclamp_bp.json");
        cap.writeText(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s07-dynamic-vclamp\",\"pci_vendor\":4130,"
            "\"inputs\":{\"is_amd\":true,\"board_product\":\"CROSSHAIR X670E\","
            "\"temp_c\":55,\"sio_vcore_mv\":1100,"
            "\"ec_36\":0,\"ec_37\":224,\"ec_38\":0,\"ec_39\":176,\"ec_3a\":0,\"ec_3b\":128}}");
        const Json env = runCmd({"r9-ui-util", "vclamp-monitor", "--capture", cap.path()},
                                0, nullptr, calls);
        assert(calls == 0u);
        assert(env.at("data").at("capture_action").text == "r84-s07-dynamic-vclamp");
    }

    // Direct capture with --include-curves (101 points) and 1.11x board rule
    {
        TempFile cap("vclamp_direct.json");
        cap.writeText(
            "{\"is_amd\":true,\"board_product\":\"X670E-HERO\",\"temp_c\":50,\"sio_vcore_mv\":1000,"
            "\"ec_36\":\"0x00\",\"ec_37\":\"0xe0\",\"ec_38\":\"0x00\",\"ec_39\":\"0xb0\","
            "\"ec_3a\":\"0x00\",\"ec_3b\":\"0x80\"}");
        const Json env = runCmd({"r9-ui-util", "vclamp-monitor", "--capture", cap.path(),
                                 "--include-curves"}, 0, nullptr, calls);
        assert(calls == 0u);
        const Json &d = env.at("data");
        assert(nearEq(jsonDoubleVal(d.at("vmax_baseline_mv")), 1400.0));
        assert(nearEq(jsonDoubleVal(d.at("vmin_baseline_mv")), 1100.0));
        assert(d.at("applied_111_multiplier").text == "true");
        assert(nearEq(jsonDoubleVal(d.at("sample_voltage_mv")), 1110.0));
        assert(d.at("zone").text == "within_range");
        assert(d.at("curve_point_count").text == "101");
        assert(d.at("vmax_curve").items.size() == 101u);
    }

    // LIVE EC Bank 3 (0x36..0x3B @ 6.25 mV/LSB) over simulated 0x66/0x62 I/O ports!
    {
        MockD11Backend hw;
        // pair36_37 = 224 (1400 mV), pair38_39 = 176 (1100 mV), pair3a_3b = 128 (800 mV)
        hw.setEcByte(3u, 0x36u, 0x00u);
        hw.setEcByte(3u, 0x37u, 0xe0u);
        hw.setEcByte(3u, 0x38u, 0x00u);
        hw.setEcByte(3u, 0x39u, 0xb0u);
        hw.setEcByte(3u, 0x3au, 0x00u);
        hw.setEcByte(3u, 0x3bu, 0x80u);

        // Intel mode: VMax=pair38_39 (1100), VMin=pair3a_3b (800), 1.11x ALWAYS applied -> 1000*1.11=1110 (>1100)
        const Json eIntel = runCmd({
            "r9-ui-util", "vclamp-monitor", "--intel", "--temp-c", "55", "--sio-vcore-mv", "1000"
        }, 0, &hw, calls);
        assert(calls == 1u);
        assert(eIntel.at("data").at("hardware_accessed").text == "true");
        assert(nearEq(jsonDoubleVal(eIntel.at("data").at("vmax_baseline_mv")), 1100.0));
        assert(nearEq(jsonDoubleVal(eIntel.at("data").at("vmin_baseline_mv")), 800.0));
        assert(eIntel.at("data").at("applied_111_multiplier").text == "true");
        assert(eIntel.at("data").at("zone").text == "above_vmax");

        // AMD non-670 board: VMax=1400, VMin=1100, no 1.11x -> 1050 (<1100 -> below_vmin)
        const Json eAmd = runCmd({
            "r9-ui-util", "vclamp-monitor", "--amd", "--board", "X870E",
            "--temp-c", "55", "--sio-vcore-mv", "1050"
        }, 0, &hw, calls);
        assert(calls == 1u);
        assert(eAmd.at("data").at("applied_111_multiplier").text == "false");
        assert(eAmd.at("data").at("zone").text == "below_vmin");
    }

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// 9. intel-temp-freq subcommand (offline capture & live safe/replay MSRs)
// ---------------------------------------------------------------------------
void testIntelTempFreq() {
    unsigned calls = 0u;

    // Invalid option rejected before backend open
    {
        MockD11Backend hw;
        runCmd({"r9-ui-util", "intel-temp-freq", "--bclk-mhz", "0"}, 2, &hw, calls);
        assert(calls == 0u);
    }

    // Offline capture with ARL/NVL granular minus
    {
        TempFile cap("intel_tf.json");
        cap.writeText(
            "{\"cpus\":[0,2,4],\"tjmax\":100,\"bclk_mhz\":102.0,\"is_arl_or_nvl\":true,"
            "\"granular_minus\":[25.0,50.0,0.0],"
            "\"msrs\":["
            "{\"cpu\":0,\"reg\":\"0x19c\",\"value\":\"0x001e0000\"},"
            "{\"cpu\":2,\"reg\":\"0x19c\",\"value\":\"0x00140000\"},"
            "{\"cpu\":4,\"reg\":\"0x19c\",\"value\":\"0x00280000\"},"
            "{\"cpu\":0,\"reg\":\"0x198\",\"value\":\"0x00003200\"},"
            "{\"cpu\":2,\"reg\":\"0x198\",\"value\":\"0x00003400\"},"
            "{\"cpu\":4,\"reg\":\"0x198\",\"value\":\"0x00003000\"}]}");
        const Json env = runCmd({"r9-ui-util", "intel-temp-freq", "--capture", cap.path()},
                                0, nullptr, calls);
        assert(calls == 0u);
        const Json &d = env.at("data");
        assert(d.at("offline").text == "true");
        assert(d.at("hardware_accessed").text == "false");
        // Temps: 70, 80, 60 -> avg 70, max 80
        assert(d.at("temp").at("avg_temp_c").text == "70");
        assert(d.at("temp").at("max_temp_c").text == "80");
        assert(d.at("temp").at("msr_used").text == "0x19c");
        assert(d.at("temp").at("mask_used").text == "0x7f");
        // Ratios: 50, 52, 48 -> minmax @ 102.0 = min 4896, max 5304, avg 5100
        assert(nearEq(jsonDoubleVal(d.at("freq_minmax").at("min_mhz")), 4896.0));
        assert(nearEq(jsonDoubleVal(d.at("freq_minmax").at("max_mhz")), 5304.0));
        assert(nearEq(jsonDoubleVal(d.at("freq_minmax").at("avg_mhz")), 5100.0));
        // ARL/NVL granular minus: (49.75 + 51.50 + 48.00) / 3 * 102.0 = 5074.5
        assert(nearEq(jsonDoubleVal(d.at("freq_avg").at("exact_avg_mhz")), 5074.5));
        assert(nearEq(jsonDoubleVal(d.at("freq_avg").at("bclk_applied_mhz")), 102.0));
    }

    // LIVE safe mode over MockD11Backend
    {
        MockD11Backend hw;
        hw.setMsr(0u, 0x19Cu, static_cast<std::uint64_t>(25u) << 16u); // 75C
        hw.setMsr(2u, 0x19Cu, static_cast<std::uint64_t>(15u) << 16u); // 85C
        hw.setMsr(0u, 0x198u, static_cast<std::uint64_t>(50u) << 8u);
        hw.setMsr(2u, 0x198u, static_cast<std::uint64_t>(52u) << 8u);

        const Json env = runCmd({
            "r9-ui-util", "intel-temp-freq", "--cpus", "0,2",
            "--tjmax", "100", "--bclk-mhz", "102.5"
        }, 0, &hw, calls);
        assert(calls == 1u);
        const Json &d = env.at("data");
        assert(d.at("hardware_accessed").text == "true");
        assert(d.at("temp").at("avg_temp_c").text == "80");
        assert(d.at("temp").at("max_temp_c").text == "85");
        assert(d.at("temp").at("cpus_queried").items[0].text == "0");
        assert(d.at("temp").at("cpus_queried").items[1].text == "2");
        assert(nearEq(jsonDoubleVal(d.at("freq_avg").at("bclk_applied_mhz")), 102.5));
        assert(nearEq(jsonDoubleVal(d.at("freq_avg").at("exact_avg_mhz")), 51.0 * 102.5));
    }

    // LIVE replay mode witness: pow(2, 2*i) CPU IDs (1, 4), MSR 0x1B1 & 0xFE, hardcoded 100 MHz BCLK
    {
        MockD11Backend hw;
        hw.setMsr(1u, 0x1B1u, static_cast<std::uint64_t>(30u) << 16u);
        hw.setMsr(4u, 0x1B1u, static_cast<std::uint64_t>(20u) << 16u);
        hw.setMsr(1u, 0x198u, static_cast<std::uint64_t>(50u) << 8u);
        hw.setMsr(4u, 0x198u, static_cast<std::uint64_t>(52u) << 8u);
        // readIntelAvgFreq in replay still queries logical IDs 0,2 with hardcoded 100.0 BCLK
        hw.setMsr(0u, 0x198u, static_cast<std::uint64_t>(50u) << 8u);
        hw.setMsr(2u, 0x198u, static_cast<std::uint64_t>(52u) << 8u);

        const Json env = runCmd({
            "r9-ui-util", "intel-temp-freq", "--cpus", "0,2",
            "--tjmax", "100", "--bclk-mhz", "105.0", "--mode", "replay"
        }, 0, &hw, calls);
        assert(calls == 1u);
        const Json &d = env.at("data");
        assert(d.at("temp").at("msr_used").text == "0x1b1");
        assert(d.at("temp").at("mask_used").text == "0xfe");
        assert(d.at("temp").at("cpus_queried").items[0].text == "1");
        assert(d.at("temp").at("cpus_queried").items[1].text == "4");
        assert(nearEq(jsonDoubleVal(d.at("freq_avg").at("bclk_applied_mhz")), 100.0));
    }

    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// 10. R15: DMI board reader, vclamp AMD auto-detect, AMD pf-monitor & Intel guards
// ---------------------------------------------------------------------------
void makeDirOne(const std::string &path) {
#ifdef _WIN32
    (void)_mkdir(path.c_str());
#else
    (void)::mkdir(path.c_str(), 0755);
#endif
}

void removeDirOne(const std::string &path) {
#ifdef _WIN32
    (void)_rmdir(path.c_str());
#else
    (void)::rmdir(path.c_str());
#endif
}

void testR15DmiAutoDetectPfAmdAndIntelGuards() {
    unsigned calls = 0u;

    // 1. Bounded Linux DMI board_name reader (primary, fallback, whitespace trim, >256B reject)
    {
        const char *baseDir = std::getenv("TMPDIR");
        if (!baseDir || !*baseDir) baseDir = std::getenv("TEMP");
        if (!baseDir || !*baseDir) baseDir = std::getenv("TMP");
#ifdef __linux__
        if (!baseDir || !*baseDir) baseDir = "/tmp";
#else
        if (!baseDir || !*baseDir) baseDir = ".";
#endif
        const std::string root = std::string(baseDir) + "/octool_r15_dmi_" +
                                 std::to_string(++gTempCounter);
        makeDirOne(root);
        makeDirOne(root + "/class");
        makeDirOne(root + "/class/dmi");
        makeDirOne(root + "/class/dmi/id");
        makeDirOne(root + "/devices");
        makeDirOne(root + "/devices/virtual");
        makeDirOne(root + "/devices/virtual/dmi");
        makeDirOne(root + "/devices/virtual/dmi/id");
        makeDirOne(root + "/class/hwmon");
        makeDirOne(root + "/class/hwmon/hwmon0");

        const std::string primary = root + "/class/dmi/id/board_name";
        const std::string fallback = root + "/devices/virtual/dmi/id/board_name";

        // Primary path with trailing newline
        {
            std::ofstream ofs(primary.c_str(), std::ios::binary | std::ios::trunc);
            ofs << "ProArt X870E-CREATOR WIFI\n";
        }
        assert(octool::platform::readLinuxDmiBoardName(root) == "ProArt X870E-CREATOR WIFI");

        // Primary missing -> fallback path with CR/LF and spaces (triggers 1.11x on X670E)
        std::remove(primary.c_str());
        {
            std::ofstream ofs(fallback.c_str(), std::ios::binary | std::ios::trunc);
            ofs << "  ROG CROSSHAIR X670E  \r\n";
        }
        const std::string fbBoard = octool::platform::readLinuxDmiBoardName(root);
        assert(fbBoard == "ROG CROSSHAIR X670E");
        R84DynamicVClampCurves dummyCurves;
        const R84DynamicVClampSample x670Sample =
            evaluateDynamicVClampSample(true, fbBoard, 55.0, 55.0, 1000.0, dummyCurves);
        assert(x670Sample.applied111Multiplier);
        assert(nearEq(x670Sample.voltageMv, 1110.0));

        // Oversized (>256 bytes) primary is rejected and falls back cleanly
        {
            std::ofstream ofs(primary.c_str(), std::ios::binary | std::ios::trunc);
            ofs << std::string(300u, 'X');
        }
        assert(octool::platform::readLinuxDmiBoardName(root) == "ROG CROSSHAIR X670E");

        // Missing both -> empty string
        std::remove(primary.c_str());
        std::remove(fallback.c_str());
        assert(octool::platform::readLinuxDmiBoardName(root).empty());

        // k10temp hwmon fallback helper (Tccd1/Tccd2 preferred, temp1_input fallback)
        const std::string hName = root + "/class/hwmon/hwmon0/name";
        const std::string hT1 = root + "/class/hwmon/hwmon0/temp1_input";
        const std::string hT3 = root + "/class/hwmon/hwmon0/temp3_input";
        const std::string hT3L = root + "/class/hwmon/hwmon0/temp3_label";
        const std::string hT4 = root + "/class/hwmon/hwmon0/temp4_input";
        const std::string hT4L = root + "/class/hwmon/hwmon0/temp4_label";
        {
            std::ofstream(hName.c_str()) << "k10temp\n";
            std::ofstream(hT1.c_str()) << "68500\n";
        }
        double kAvg = 0.0, kMax = 0.0;
        assert(octool::platform::readLinuxK10TempC(kAvg, kMax, root) == 0);
        assert(nearEq(kAvg, 68.5) && nearEq(kMax, 68.5));
        {
            std::ofstream(hT3.c_str()) << "61000\n";
            std::ofstream(hT3L.c_str()) << "Tccd1\n";
            std::ofstream(hT4.c_str()) << "65000\n";
            std::ofstream(hT4L.c_str()) << "Tccd2\n";
        }
        assert(octool::platform::readLinuxK10TempC(kAvg, kMax, root) == 0);
        assert(nearEq(kAvg, 63.0) && nearEq(kMax, 65.0));

        // Cleanup temporary directory tree
        std::remove(hName.c_str());
        std::remove(hT1.c_str());
        std::remove(hT3.c_str());
        std::remove(hT3L.c_str());
        std::remove(hT4.c_str());
        std::remove(hT4L.c_str());
        removeDirOne(root + "/class/hwmon/hwmon0");
        removeDirOne(root + "/class/hwmon");
        removeDirOne(root + "/class/dmi/id");
        removeDirOne(root + "/class/dmi");
        removeDirOne(root + "/class");
        removeDirOne(root + "/devices/virtual/dmi/id");
        removeDirOne(root + "/devices/virtual/dmi");
        removeDirOne(root + "/devices/virtual");
        removeDirOne(root + "/devices");
        removeDirOne(root);
    }

    // 2. vclamp-monitor live AMD auto-detect (PCI 0:0:0 = 0x14d81022) + --intel override + --capture hermeticity
    {
        MockD11Backend hw;
        hw.setPci(0u, 0u, 0u, 0x00u, 0x14d81022u);
        // AMD VMax=pair36_37=0x01E0 (3000 mV), AMD VMin=pair38_39=0x0000 (0 mV), Intel VMin=pair3a_3b=0x0080 (800 mV)
        hw.setEcByte(3u, 0x36u, 0x01u);
        hw.setEcByte(3u, 0x37u, 0xe0u);
        hw.setEcByte(3u, 0x38u, 0x00u);
        hw.setEcByte(3u, 0x39u, 0x00u);
        hw.setEcByte(3u, 0x3au, 0x00u);
        hw.setEcByte(3u, 0x3bu, 0x80u);

        // Without --amd: auto-detects AMD!
        const Json eAuto = runCmd({
            "r9-ui-util", "vclamp-monitor", "--board", "ProArt X870E-CREATOR WIFI",
            "--temp-c", "50", "--sio-vcore-mv", "1200"
        }, 0, &hw, calls);
        assert(calls == 1u);
        const Json &d = eAuto.at("data");
        assert(d.at("is_amd").text == "true");
        assert(d.at("is_amd_auto_detected").text == "true");
        assert(d.at("board_product").text == "ProArt X870E-CREATOR WIFI");
        assert(d.at("board_product_source").text == "cli");
        assert(nearEq(jsonDoubleVal(d.at("vmax_baseline_mv")), 3000.0));
        assert(d.at("applied_111_multiplier").text == "false");
        assert(nearEq(jsonDoubleVal(d.at("sample_voltage_mv")), 1200.0));
        assert(d.at("zone").text == "within_range");

        // Explicit --intel overrides AMD auto-detect
        const Json eIntelOv = runCmd({
            "r9-ui-util", "vclamp-monitor", "--intel", "--temp-c", "50", "--sio-vcore-mv", "1200"
        }, 0, &hw, calls);
        assert(calls == 1u);
        assert(eIntelOv.at("data").at("is_amd").text == "false");
        assert(eIntelOv.at("data").at("is_amd_auto_detected").text == "false");

        // --capture NEVER touches live DMI or PCI!
        TempFile cap("vclamp_hermetic.json");
        cap.writeText(
            "{\"is_amd\":true,\"temp_c\":50,\"sio_vcore_mv\":1000,"
            "\"ec_36\":1,\"ec_37\":224,\"ec_38\":0,\"ec_39\":160,\"ec_3a\":0,\"ec_3b\":128}");
        const Json eCap = runCmd({"r9-ui-util", "vclamp-monitor", "--capture", cap.path()},
                                 0, &hw, calls);
        assert(calls == 0u);
        assert(eCap.at("data").at("board_product").text.empty());
        assert(eCap.at("data").at("board_product_source").text == "none");
        assert(eCap.at("data").at("is_amd_auto_detected").text == "false");
    }

    // 3. pf-monitor --live-msr on AMD Zen 5 mock (0 reads of 0x19C/0x1B1/0x198!) & Unsupported vendor (-ENODEV)
    {
        MockD11Backend hw;
        hw.setVendorString("AuthenticAMD");
        hw.setCpuId(0u, 1u, 0x00B40F40u, 0u, 0u, 0u); // Zen 5 Family 0x1A
        hw.setPci(0u, 0u, 0u, 0x00u, 0x14d81022u);
        hw.setMsr(0u, 0xC0010293u, UINT64_C(0x00000040002f844c)); // 5500 MHz
        hw.setMsr(8u, 0xC0010293u, UINT64_C(0x00000040002f8410)); // 5200 MHz
        hw.setSmn(0x00059800u, 512u << 21u); // 64.0 C

        const Json env = runCmd({
            "r9-ui-util", "pf-monitor", "--live-msr", "--cpus", "0,8", "--vrm-code", "4"
        }, 0, &hw, calls);
        assert(calls == 1u);
        const Json &d = env.at("data");
        assert(d.at("hardware_accessed").text == "true");
        assert(d.at("cpu_vendor").text == "amd");
        assert(d.at("freq_source").text == "amd_msr_c0010293_zen5");
        assert(d.at("temp_source").text == "amd_smn_tctl");
        assert(d.at("temp_available").text == "true");
        assert(d.at("is_zen5").text == "true");
        assert(nearEq(jsonDoubleVal(d.at("avg_freq_mhz")), 5350.0));
        assert(nearEq(jsonDoubleVal(d.at("slowest_freq_mhz")), 5200.0));
        assert(nearEq(jsonDoubleVal(d.at("fastest_freq_mhz")), 5500.0));
        assert(nearEq(jsonDoubleVal(d.at("avg_core_temp_c")), 64.0));
        assert(nearEq(jsonDoubleVal(d.at("hottest_core_temp_c")), 64.0));
        for (std::size_t i = 0; i < hw.msrReads_.size(); ++i) {
            assert(hw.msrReads_[i].second != 0x19Cu);
            assert(hw.msrReads_[i].second != 0x1B1u);
            assert(hw.msrReads_[i].second != 0x198u);
        }

        // Unsupported CPU vendor -> -ENODEV, 0 MSR reads
        MockD11Backend unsup;
        unsup.setVendorString("HygonGenuine");
        const Json eUnsup = runCmd({
            "r9-ui-util", "pf-monitor", "--live-msr", "--cpus", "0,8"
        }, 3, &unsup, calls);
        assert(calls == 1u);
        assert(std::strtol(eUnsup.at("error").text.c_str(), nullptr, 10) == -ENODEV);
        assert(unsup.msrReads_.empty());
    }

    // 4. D11 Intel-only CLI live guards on AuthenticAMD -> -ENODEV with 0 MSR/PCI ops
    {
        MockD11Backend amdHw;
        amdHw.setVendorString("AuthenticAMD");
        amdHw.setPci(0u, 0u, 0u, 0x00u, 0x14d81022u);
        amdHw.setPci(0u, 30u, 2u, 0x80u, 0x42432710u);
        amdHw.setMsr(0u, 0x19Cu, UINT64_C(20) << 16u);
        amdHw.setMsr(0u, 0x198u, UINT64_C(50) << 8u);

        const Json eTf = runCmd({
            "r9-ui-util", "intel-temp-freq", "--cpus", "0,2"
        }, 3, &amdHw, calls);
        assert(calls == 1u);
        assert(std::strtol(eTf.at("error").text.c_str(), nullptr, 10) == -ENODEV);
        assert(eTf.at("data").at("hardware_accessed").text == "false");
        assert(amdHw.msrReads_.empty());

        const Json eAdl = runCmd({
            "r9-ui-util", "affinity-oc", "--apply",
            "--platform", "intel-adl", "--ratio", "50", "--vcore-mv", "1300"
        }, 3, &amdHw, calls);
        assert(calls == 1u);
        assert(std::strtol(eAdl.at("error").text.c_str(), nullptr, 10) == -ENODEV);
        assert(amdHw.msrWrites_.empty() && amdHw.pciWrites_.empty());

        const Json eSpr = runCmd({
            "r9-ui-util", "affinity-oc", "--apply",
            "--platform", "intel-spr", "--vcore-mv", "1300", "--bclk-mhz", "102.0",
            "--has-spr-pci-bdf", "--spr-pci-bus", "0", "--spr-pci-device", "30", "--spr-pci-function", "2"
        }, 3, &amdHw, calls);
        assert(calls == 1u);
        assert(std::strtol(eSpr.at("error").text.c_str(), nullptr, 10) == -ENODEV);
        assert(amdHw.msrWrites_.empty() && amdHw.pciWrites_.empty());

        // AMD affinity-oc on AuthenticAMD host still succeeds!
        const Json eAmdOc = runCmd({
            "r9-ui-util", "affinity-oc", "--apply",
            "--platform", "amd-tr5", "--ratio", "54.25"
        }, 0, &amdHw, calls);
        assert(calls == 1u);
        assert(eAmdOc.at("data").at("applied_freq_mhz").text == "5425");
    }

    ++gTestsPassed;
}

} // namespace

int main() {
    testCatalogAndDispatch();
    testFontSize();
    testPlotExport();
    testAffinityList();
    testAffinityApply();
    testAffinityOc();
    testPfMonitor();
    testVClampMonitor();
    testIntelTempFreq();
    testR15DmiAutoDetectPfAmdAndIntelGuards();
    std::cout << "r9_d11_cli_test: PASS (" << gTestsPassed << " groups)\n";
    return 0;
}
