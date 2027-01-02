// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d02_cmd.h"

#include "core/bounded_json.h"
#include "core/r8_unported_panels.h"
#include "core/r9_parity_catalog.h"
#include "platform/linux_r9_devices.h"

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
#ifdef _WIN32
#include <direct.h>
#include <process.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace octool::cli;
using namespace octool::core;

namespace {

// ===========================================================================
// Temporary file helper (avoids C: writes on Windows by honoring TMPDIR/TEMP)
// ===========================================================================
class TempFile {
public:
    TempFile(const std::string &tag, const std::string &content) : path_(makePath(tag)) {
        std::ofstream out(path_.c_str(), std::ios::binary | std::ios::trunc);
        assert(static_cast<bool>(out));
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        assert(static_cast<bool>(out));
    }

    TempFile(const std::string &tag, const std::vector<std::uint8_t> &bytes) : path_(makePath(tag)) {
        std::ofstream out(path_.c_str(), std::ios::binary | std::ios::trunc);
        assert(static_cast<bool>(out));
        if (!bytes.empty()) {
            out.write(reinterpret_cast<const char *>(bytes.data()),
                      static_cast<std::streamsize>(bytes.size()));
            assert(static_cast<bool>(out));
        }
    }

    ~TempFile() {
        if (!path_.empty()) {
            std::remove(path_.c_str());
        }
    }

    const std::string &path() const { return path_; }

private:
    static std::string makePath(const std::string &tag) {
        static unsigned seq = 0u;
        ++seq;
        const char *dir = std::getenv("TMPDIR");
        if (!dir || !*dir) dir = std::getenv("TEMP");
        if (!dir || !*dir) dir = std::getenv("TMP");
        std::string base = (dir && *dir) ? std::string(dir) : std::string("/tmp");
        while (!base.empty() && (base.back() == '/' || base.back() == '\\')) {
            base.pop_back();
        }
        return base + "/octool-r9-d02-test-" + tag + "-" + std::to_string(seq) + ".tmp";
    }

    std::string path_;
};

class TempDirTree {
public:
    explicit TempDirTree(const std::string &tag) : root_(makeRoot(tag)) {
        makeDirRecursive(root_);
    }

    ~TempDirTree() {
        for (std::size_t i = files_.size(); i > 0u; --i) {
            std::remove(files_[i - 1u].c_str());
        }
        for (std::size_t i = dirs_.size(); i > 0u; --i) {
            removeDir(dirs_[i - 1u]);
        }
    }

    const std::string &root() const { return root_; }

    void writeFile(const std::string &relPath, const std::string &content) {
        const std::string full = root_ + "/" + relPath;
        const std::size_t slash = full.find_last_of('/');
        if (slash != std::string::npos) {
            makeDirRecursive(full.substr(0u, slash));
        }
        std::ofstream ofs(full.c_str(), std::ios::binary | std::ios::trunc);
        assert(static_cast<bool>(ofs));
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        assert(static_cast<bool>(ofs));
        files_.push_back(full);
    }

    void trackFile(const std::string &fullPath) {
        files_.push_back(fullPath);
    }

private:
    static std::string makeRoot(const std::string &tag) {
        static unsigned seq = 0u;
        ++seq;
        const char *dir = std::getenv("TMPDIR");
        if (!dir || !*dir) dir = std::getenv("TEMP");
        if (!dir || !*dir) dir = std::getenv("TMP");
        std::string base = (dir && *dir) ? std::string(dir) : std::string("/tmp");
        while (!base.empty() && (base.back() == '/' || base.back() == '\\')) {
            base.pop_back();
        }
        for (std::size_t i = 0; i < base.size(); ++i) {
            if (base[i] == '\\') base[i] = '/';
        }
#ifdef _WIN32
        const int pid = _getpid();
#else
        const int pid = static_cast<int>(::getpid());
#endif
        return base + "/octool-r9-d02-tree-" + tag + "-" +
               std::to_string(pid) + "-" + std::to_string(seq);
    }

    static bool createSingleDir(const std::string &path) {
#ifdef _WIN32
        return _mkdir(path.c_str()) == 0;
#else
        return ::mkdir(path.c_str(), 0700) == 0;
#endif
    }

    static void removeDir(const std::string &path) {
#ifdef _WIN32
        (void)_rmdir(path.c_str());
#else
        (void)::rmdir(path.c_str());
#endif
    }

    void makeDirRecursive(const std::string &path) {
        if (path.empty()) return;
        std::size_t pos = 0u;
        if (path.size() >= 2u && path[1] == ':') pos = 2u;
        while (pos < path.size()) {
            const std::size_t next = path.find('/', pos + 1u);
            const std::string sub =
                (next == std::string::npos) ? path : path.substr(0u, next);
            if (!sub.empty() && createSingleDir(sub)) {
                dirs_.push_back(sub);
            }
            if (next == std::string::npos) break;
            pos = next;
        }
    }

    std::string root_;
    std::vector<std::string> dirs_;
    std::vector<std::string> files_;
};

// ===========================================================================
// Minimal Mock HardwareBackend (tracks factory calls & MSR reads)
// ===========================================================================
class MockHardwareBackend final : public HardwareBackend {
public:
    unsigned msrReads = 0u;
    std::uint64_t msrValue = 0x0000000000000108ULL;

    Reply execute(const Request &req) override {
        Reply r;
        if (req.space == Space::Msr && !req.write) {
            ++msrReads;
            r.value = msrValue;
            return r;
        }
        r.error = -EOPNOTSUPP;
        return r;
    }

    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override {
        return CpuIdReply();
    }

    Backend backend(Space s) const override {
        return (s == Space::Msr) ? Backend::Direct : Backend::Unavailable;
    }
};

// ===========================================================================
// Mock OS-Device Transports for all 4 D02 panels
// ===========================================================================
class MockIgclBackend final : public R8IgclBackend {
public:
    int initErr = 0;
    std::uint32_t initCtlRc = 0u;
    std::vector<R8ArcAdapterInfo> adapters;
    std::vector<std::uint32_t> waiverCalls;
    std::vector<R8ArcTelemetrySnapshot> snapshots;
    std::size_t readIndex = 0u;
    int readErr = 0;
    unsigned closeCalls = 0u;

    int init(std::uint32_t &ctlResult) override {
        ctlResult = initCtlRc;
        return initErr;
    }
    int enumerateAdapters(std::vector<R8ArcAdapterInfo> &out) override {
        out = adapters;
        return 0;
    }
    int setOverclockWaiver(std::uint32_t adapterIndex) override {
        waiverCalls.push_back(adapterIndex);
        return 0;
    }
    int readTelemetrySample(std::uint32_t, R8ArcTelemetrySnapshot &out) override {
        if (readErr != 0) return readErr;
        if (snapshots.empty()) return -ENODATA;
        const std::size_t idx = (readIndex < snapshots.size()) ? readIndex : (snapshots.size() - 1u);
        ++readIndex;
        out = snapshots[idx];
        return 0;
    }
    void close() override { ++closeCalls; }
};

class MockCryoTransport final : public R8CryoTransport {
public:
    int openErr = 0;
    std::string openedPort;
    unsigned closeCalls = 0u;
    bool corruptRxCrc = false;
    R8CryoCrcMode replyCrcMode = R8CryoCrcMode::SafeUnsigned;
    std::map<std::uint8_t, std::uint32_t> readReplies;
    std::vector<std::pair<std::uint8_t, std::uint32_t>> sentLog;

    int openDevice(const std::string &port) override {
        openedPort = port;
        return openErr;
    }
    int exchangeFrame(const std::uint8_t tx[8], std::uint8_t rx[8]) override {
        const std::uint8_t cmd = tx[1];
        const std::uint32_t payload =
            static_cast<std::uint32_t>(tx[2]) |
            (static_cast<std::uint32_t>(tx[3]) << 8) |
            (static_cast<std::uint32_t>(tx[4]) << 16) |
            (static_cast<std::uint32_t>(tx[5]) << 24);
        sentLog.push_back(std::make_pair(cmd, payload));

        std::uint32_t resp = 0u;
        const auto it = readReplies.find(cmd);
        if (it != readReplies.end()) resp = it->second;

        rx[0] = 0xAAu;
        rx[1] = (cmd == 0x00u) ? 0x00u : static_cast<std::uint8_t>((cmd + 0x7Fu) & 0xFFu);
        rx[2] = static_cast<std::uint8_t>(resp & 0xFFu);
        rx[3] = static_cast<std::uint8_t>((resp >> 8) & 0xFFu);
        rx[4] = static_cast<std::uint8_t>((resp >> 16) & 0xFFu);
        rx[5] = static_cast<std::uint8_t>((resp >> 24) & 0xFFu);
        std::uint16_t crc = r8CryoCrc16Ccitt(rx, 6u, replyCrcMode);
        if (corruptRxCrc) crc ^= 0x0001u;
        rx[6] = static_cast<std::uint8_t>(crc & 0xFFu);
        rx[7] = static_cast<std::uint8_t>((crc >> 8) & 0xFFu);
        return 0;
    }
    void closeDevice() override { ++closeCalls; }
};

class MockSerialTransport final : public R8SerialTransport {
public:
    std::vector<std::string> ports;
    std::string openedPort;
    unsigned openCalls = 0u;
    std::uint32_t openedTx = 0u;
    std::uint32_t openedRx = 0u;
    int openErr = 0;
    int writeErr = 0;
    int captureErr = 0;
    std::vector<std::uint8_t> writtenBytes;
    std::vector<std::uint8_t> rxQueue;
    std::vector<std::uint8_t> boundCapture;
    std::size_t lastPackSize = 0u;
    unsigned closeCalls = 0u;

    std::vector<std::string> enumeratePorts() override { return ports; }
    int openPort(const std::string &port, std::uint32_t txBaud, std::uint32_t rxBaud) override {
        ++openCalls;
        openedPort = port;
        openedTx = txBaud;
        openedRx = rxBaud;
        return openErr;
    }
    int writeBytes(const std::uint8_t *data, std::size_t len) override {
        if (writeErr != 0) return writeErr;
        writtenBytes.insert(writtenBytes.end(), data, data + len);
        return 0;
    }
    int readAvailable(std::vector<std::uint8_t> &out) override {
        out = rxQueue;
        rxQueue.clear();
        return 0;
    }
    int captureBound(std::size_t packSize, std::vector<std::uint8_t> &out) override {
        lastPackSize = packSize;
        if (captureErr != 0) return captureErr;
        out = boundCapture;
        return 0;
    }
    void closePort() override { ++closeCalls; }
};

class MockWheaSource final : public R8WheaLogSource {
public:
    int fetchErr = 0;
    std::vector<std::string> xmlLines;
    std::vector<std::string> mceLines;
    R8LinuxRasSummary rasSummary;
    bool enableRasSummary = false;
    std::map<std::uint32_t, int> apicMap;
    std::map<std::uint32_t, std::string> pidMap;
    std::shared_ptr<R8LowLevelBus> observedBus;

    int fetchEventXmlLines(std::vector<std::string> &linesOut) override {
        if (fetchErr != 0) return fetchErr;
        linesOut = xmlLines;
        return 0;
    }
    int resolveApicToThread(std::uint32_t apicId, int &threadIdOut) override {
        const auto it = apicMap.find(apicId);
        if (it == apicMap.end()) return -ENOENT;
        threadIdOut = it->second;
        return 0;
    }
    int resolvePidToName(std::uint32_t pid, std::string &nameOut) override {
        const auto it = pidMap.find(pid);
        if (it == pidMap.end()) return -ENOENT;
        nameOut = it->second;
        return 0;
    }
    int fetchLinuxMceFallback(std::vector<std::string> &mceLinesOut) override {
        if (mceLines.empty() && observedBus) {
            std::uint64_t val = 0u;
            if (observedBus->msrRead(0u, 0x179u, val) == 0) {
                std::ostringstream oss;
                oss << "msr_mcg_cap banks=" << (val & 0xffu);
                mceLinesOut.push_back(oss.str());
                return 0;
            }
        }
        if (mceLines.empty()) return -ENOENT;
        mceLinesOut = mceLines;
        return 0;
    }
    int fetchLinuxRasSummary(R8LinuxRasSummary &summaryOut) override {
        if (!enableRasSummary) {
            summaryOut = R8LinuxRasSummary();
            return -ENOENT;
        }
        summaryOut = rasSummary;
        return 0;
    }
};

// ===========================================================================
// Envelope parsing & invocation helper
// ===========================================================================
capture_json::Json runAndParse(const std::vector<std::string> &args,
                               int expectedCode,
                               const BackendFactory &factory,
                               const R9D02DeviceOverrides &overrides,
                               std::string *rawOut = nullptr) {
    std::ostringstream oss;
    const int rc = runR9D02CommandWithDevices(args, oss, factory, overrides);
    if (rc != expectedCode) {
        std::cerr << "Unexpected rc=" << rc << " (expected " << expectedCode
                  << ") output=" << oss.str() << "\n";
    }
    assert(rc == expectedCode);
    const std::string jsonText = oss.str();
    if (rawOut) *rawOut = jsonText;
    const capture_json::Json root = capture_json::Parser(jsonText, 1024u * 1024u).parse();
    assert(root.kind == capture_json::Json::Object);
    assert(root.at("schema_version").text == "1");
    assert(root.at("ok").text == (expectedCode == 0 ? "true" : "false"));
    assert(root.at("data").kind == capture_json::Json::Object);
    return root;
}

// ===========================================================================
// 0. Catalog parity & dispatch tests
// ===========================================================================
void testCatalogParity() {
    const std::vector<const R9ParityEntry *> d02 = listR9ParityByDomain("D02");
    assert(d02.size() == 4u);

    const std::string help(r9D02HelpAppendix());
    for (std::size_t i = 0; i < d02.size(); ++i) {
        const R9ParityEntry *e = d02[i];
        assert(isR9D02Command(e->cliCommand));
        assert(help.find(e->cliCommand) != std::string::npos);
        for (std::size_t j = 0; j < e->cliSubcommands.size(); ++j) {
            assert(help.find(e->cliSubcommands[j]) != std::string::npos);
        }
    }

    assert(!isR9D02Command(""));
    assert(!isR9D02Command("r9-gpt-mb"));
    assert(!isR9D02Command("r9-rw-debug"));

    unsigned factoryCalls = 0u;
    BackendFactory countingFactory = [&]() -> std::unique_ptr<HardwareBackend> {
        ++factoryCalls;
        return std::unique_ptr<HardwareBackend>(new MockHardwareBackend());
    };
    R9D02DeviceOverrides emptyOv;
    {
        std::ostringstream oss;
        assert(runR9D02Command({}, oss, countingFactory) == 2);
        assert(factoryCalls == 0u);
    }
    {
        std::ostringstream oss;
        assert(runR9D02Command({"r9-nonexistent", "open"}, oss, countingFactory) == 2);
        assert(factoryCalls == 0u);
    }
    (void)emptyOv;
}

// ===========================================================================
// 1. r9-arc-monitor tests
// ===========================================================================
void testArcMonitor() {
    unsigned factoryCalls = 0u;
    unsigned igclCalls = 0u;
    BackendFactory factory = [&]() -> std::unique_ptr<HardwareBackend> {
        ++factoryCalls;
        return std::unique_ptr<HardwareBackend>(new MockHardwareBackend());
    };

    auto mockIgcl = std::make_shared<MockIgclBackend>();
    R9D02DeviceOverrides ov;
    ov.makeIgcl = [&]() -> std::shared_ptr<R8IgclBackend> {
        ++igclCalls;
        return mockIgcl;
    };

    // Validation failures BEFORE touching factory or IGCL backend
    const std::vector<std::vector<std::string>> badCases = {
        {"r9-arc-monitor"},
        {"r9-arc-monitor", "unknown"},
        {"r9-arc-monitor", "open", "--apply"},
        {"r9-arc-monitor", "open", "extra"},
        {"r9-arc-monitor", "refresh", "--apply"},
        {"r9-arc-monitor", "refresh", "--samples", "0"},
        {"r9-arc-monitor", "refresh", "--samples", "17"},
        {"r9-arc-monitor", "refresh", "--adapter", "-1"},
        {"r9-arc-monitor", "refresh", "--capture", "a.json", "--adapter", "0"},
        {"r9-arc-monitor", "refresh", "--capture", "a.json", "--samples", "2"}
    };
    for (std::size_t i = 0; i < badCases.size(); ++i) {
        const auto j = runAndParse(badCases[i], 2, factory, ov);
        assert(j.at("error").text == std::to_string(-EINVAL));
    }
    assert(factoryCalls == 0u && igclCalls == 0u);

    // Live open: IGCL load error 0x40000026
    mockIgcl->initCtlRc = 0x40000026u;
    {
        const auto j = runAndParse({"r9-arc-monitor", "open", "--json"}, 3, factory, ov);
        assert(j.at("data").at("status").text == "igcl_load_error");
        assert(j.at("data").at("ctl_result").text == "0x40000026");
        assert(j.at("data").at("process_exit_avoided").text == "true");
        assert(j.at("data").at("dialog_message").text == "No Device!");
        assert(mockIgcl->closeCalls == 0u);
    }

    // Live open: non-graphics adapter only -> no_device + close called
    mockIgcl->initCtlRc = 0u;
    mockIgcl->adapters = {R8ArcAdapterInfo(0u, 2u, "Compute-Only")};
    {
        const auto j = runAndParse({"r9-arc-monitor", "open"}, 3, factory, ov);
        assert(j.at("data").at("status").text == "no_device");
        assert(mockIgcl->closeCalls == 1u);
    }

    // Live open + multi-sample refresh with deterministic clock
    mockIgcl->adapters = {R8ArcAdapterInfo(0u, 1u, "Arc A770")};
    R8ArcTelemetrySnapshot s0;
    s0.power.valid = true;
    s0.power.gpuEnergyJ = 100.0;
    s0.power.vramEnergyJ = 20.0;
    s0.power.gpuVoltageV = 1.05;
    s0.power.vramVoltageV = 1.35;
    s0.power.gpuFreqMhz = 2400.0;
    s0.power.vramFreqMts = 17500.0;
    s0.power.gpuTempC = 61.5;
    s0.power.fanSpeedRpm = 1800.0;
    s0.frequencies.push_back(R8ArcFrequencyDomain(
        "Gpu_Hand", true, 2400.0, 2400.0, 2100.0, 300.0, 2400.0, 300.0, 0x0u,
        true, 2350.0, 2500.0, 42u, 1.05, 2600.0));
    s0.memoryModules.push_back(R8ArcMemoryModule("Device", true, 256u, 16ULL * 1073741824ULL, 16ULL * 1073741824ULL, R8ArcMemoryType::Gddr6));
    s0.memoryModules.push_back(R8ArcMemoryModule("Device", true, 1024u, 8ULL * 1073741824ULL, 8ULL * 1073741824ULL, R8ArcMemoryType::Hbm));
    s0.engines.push_back(R8ArcEngineGroup("Gt_Engine", true, 90.0));
    s0.powerDomains.push_back(R8ArcPowerDomain(
        "PwrHandle0", true, 30000.0, 225000.0, 250000.0, 28.0, true, 240000.0, 300000.0, 280000.0));
    s0.temperatures.push_back(R8ArcTempSensor("Gpu_TSTS", true, 61.5));
    s0.fans.push_back(R8ArcFanSensor("Fan0", true, 1800.0));
    s0.pci.available = true;
    s0.pci.domain = 0u;
    s0.pci.maxGen = 4;
    s0.pci.maxWidth = 16;
    s0.pci.maxBwGibs = 32.0;
    s0.pci.currentGen = 4;
    s0.pci.currentWidth = 16;
    s0.pci.currentMaxBwGibs = 32.0;

    R8ArcTelemetrySnapshot s1 = s0;
    s1.power.gpuEnergyJ = 200.0;
    s1.power.vramEnergyJ = 35.0;
    mockIgcl->snapshots = {s0, s1};
    mockIgcl->readIndex = 0u;

    {
        const auto j = runAndParse({"r9-arc-monitor", "open"}, 0, factory, ov);
        assert(j.at("data").at("status").text == "ok");
        assert(j.at("data").at("adapter_count").text == "1");
        assert(j.at("data").at("adapters").items[0].at("name").text == "Arc A770");
        assert(mockIgcl->waiverCalls.size() == 1u && mockIgcl->waiverCalls[0] == 0u);
    }

    std::int64_t fakeNs = 1000000000LL;
    ov.nowNs = [&]() -> std::int64_t {
        const std::int64_t cur = fakeNs;
        fakeNs += 500000000LL; // 0.5 s step -> GPU 200 W, VRAM 30 W
        return cur;
    };
    {
        std::string raw;
        const auto j = runAndParse({"r9-arc-monitor", "refresh", "--adapter", "0", "--samples", "2"},
                                   0, factory, ov, &raw);
        assert(j.at("data").at("samples_taken").text == "2");
        assert(std::fabs(std::strtod(j.at("data").at("gpu_power_w").text.c_str(), nullptr) - 200.0) < 1e-6);
        assert(std::fabs(std::strtod(j.at("data").at("vram_power_w").text.c_str(), nullptr) - 30.0) < 1e-6);
        assert(j.at("data").at("snapshot").at("memory_modules").items[0].at("type").text == "GDDR6");
        assert(j.at("data").at("snapshot").at("memory_modules").items[1].at("type").text == "HBM");
        assert(j.at("data").at("snapshot").at("frequencies").items[0].at("can_control").text == "true");
        assert(j.at("data").at("snapshot").at("pci").at("available").text == "true");
        assert(j.at("data").at("snapshot").at("power_domains").items[0].at("pl2_enabled").text == "true");
        assert(raw.find("200.00 W") != std::string::npos);
        assert(factoryCalls == 0u);
    }

    // Telemetry read error propagation
    mockIgcl->readErr = -EIO;
    {
        const auto j = runAndParse({"r9-arc-monitor", "refresh"}, 3, factory, ov);
        assert(j.at("error").text == std::to_string(-EIO));
    }
    mockIgcl->readErr = 0;

    // Offline --capture FILE (ZERO device / factory calls)
    const unsigned igclBeforeOffline = igclCalls;
    TempFile capOk(
        "arc-ok",
        "{\"schema\":1,\"board\":\"global\",\"action\":\"arc-monitor-refresh\",\"pci_vendor\":32902,"
        "\"inputs\":{\"ctl_init_result\":0,\"gpu_energy_0_j\":10,\"gpu_energy_1_j\":60,"
        "\"vram_energy_0_j\":5,\"vram_energy_1_j\":15,\"dt_ns\":500000000,\"gpu_temp_c\":55.5}}");
    {
        const auto j = runAndParse({"r9-arc-monitor", "refresh", "--capture", capOk.path()}, 0, factory, ov);
        assert(j.at("data").at("offline").text == "true");
        assert(j.at("data").at("hardware_accessed").text == "false");
        assert(j.at("data").at("panel").text == "arc_pm0");
        assert(j.at("data").at("fields").items[1].at("display").text == "100.00 W");
    }

    TempFile capWrong(
        "arc-wrong-panel",
        "{\"schema\":1,\"board\":\"global\",\"action\":\"whea-monitor-parse\",\"pci_vendor\":32902,"
        "\"inputs\":{\"xml_lines\":[]}}");
    {
        const auto j = runAndParse({"r9-arc-monitor", "open", "--capture", capWrong.path()}, 3, factory, ov);
        assert(j.at("error").text == std::to_string(-EINVAL));
    }
    {
        const auto j = runAndParse({"r9-arc-monitor", "refresh", "--capture", capOk.path() + ".missing"},
                                   3, factory, ov);
        assert(j.at("error").text == std::to_string(-ENOENT));
    }
    assert(igclCalls == igclBeforeOffline && factoryCalls == 0u);
}

// ===========================================================================
// 2. r9-cryo-cooler tests
// ===========================================================================
void testCryoCooler() {
    unsigned factoryCalls = 0u;
    unsigned cryoCalls = 0u;
    unsigned serialCalls = 0u;
    BackendFactory factory = [&]() -> std::unique_ptr<HardwareBackend> {
        ++factoryCalls;
        return std::unique_ptr<HardwareBackend>(new MockHardwareBackend());
    };

    auto mockCryo = std::make_shared<MockCryoTransport>();
    auto mockSerial = std::make_shared<MockSerialTransport>();
    mockSerial->ports = {"/dev/ttyACM0", "/dev/ttyUSB0"};

    R9D02DeviceOverrides ov;
    ov.makeCryo = [&]() -> std::shared_ptr<R8CryoTransport> {
        ++cryoCalls;
        return mockCryo;
    };
    ov.makeSerial = [&]() -> std::shared_ptr<R8SerialTransport> {
        ++serialCalls;
        return mockSerial;
    };

    // Arg validation & missing --apply gates BEFORE device calls
    const std::vector<std::vector<std::string>> badCases = {
        {"r9-cryo-cooler"},
        {"r9-cryo-cooler", "badsub"},
        {"r9-cryo-cooler", "ports", "--apply"},
        {"r9-cryo-cooler", "telemetry"},
        {"r9-cryo-cooler", "telemetry", "--port", "/dev/../etc/passwd"},
        {"r9-cryo-cooler", "heartbeat", "--port", "/dev/ttyACM0", "--crc-mode", "bogus"},
        {"r9-cryo-cooler", "apply", "--port", "/dev/ttyACM0", "--target-temp", "15"},
        {"r9-cryo-cooler", "reset", "--port", "/dev/ttyACM0"},
        {"r9-cryo-cooler", "apply", "--apply"},
        {"r9-cryo-cooler", "apply", "--apply", "--port", "/dev/ttyACM0", "--power-level", "300"},
        {"r9-cryo-cooler", "apply", "--apply", "--port", "/dev/ttyACM0", "--target-temp", "nan"},
        {"r9-cryo-cooler", "apply", "--apply", "--port", "/dev/ttyACM0", "--low-power-mode", "2"},
        {"r9-cryo-cooler", "apply", "--apply", "--port", "/dev/ttyACM0", "--unregulated", "--power-level", "50"},
        {"r9-cryo-cooler", "apply", "--apply", "--port", "/dev/ttyACM0", "--enable-cryo", "true", "--p-coef", "50"},
        {"r9-cryo-cooler", "telemetry", "--capture", "x.json", "--port", "/dev/ttyACM0"}
    };
    for (std::size_t i = 0; i < badCases.size(); ++i) {
        const auto j = runAndParse(badCases[i], 2, factory, ov);
        assert(j.at("error").text == std::to_string(-EINVAL));
    }
    assert(factoryCalls == 0u && cryoCalls == 0u && serialCalls == 0u);

    // ports
    {
        const auto j = runAndParse({"r9-cryo-cooler", "ports"}, 0, factory, ov);
        assert(j.at("data").at("port_count").text == "2");
        assert(j.at("data").at("ports").items[0].text == "/dev/ttyACM0");
        assert(cryoCalls == 0u && serialCalls == 1u);
    }

    // Seed replies for heartbeat & full telemetry
    const std::uint32_t hbMask = (1u << 0) | (1u << 1) | (1u << 12) | (1u << 15) | (1u << 17);
    mockCryo->readReplies[0x00u] = hbMask;
    mockCryo->readReplies[0x09u] = 3u;
    mockCryo->readReplies[0x0Au] = 0x0C02u;
    mockCryo->readReplies[0x01u] = r8CryoFloatToBits(-12.5f);
    mockCryo->readReplies[0x1Fu] = r8CryoFloatToBits(31.25f);
    mockCryo->readReplies[0x02u] = r8CryoFloatToBits(45.0f);
    mockCryo->readReplies[0x03u] = r8CryoFloatToBits(10.5f);
    mockCryo->readReplies[0x23u] = 211u;
    mockCryo->readReplies[0x24u] = 47u;
    mockCryo->readReplies[0x1Bu] = r8CryoFloatToBits(1.25f);
    mockCryo->readReplies[0x08u] = 200u;
    mockCryo->readReplies[0x04u] = r8CryoFloatToBits(-5.0f);
    mockCryo->readReplies[0x05u] = r8CryoFloatToBits(100.0f);
    mockCryo->readReplies[0x06u] = r8CryoFloatToBits(1.0f);
    mockCryo->readReplies[0x07u] = r8CryoFloatToBits(0.5f);

    // heartbeat (safe + verify-rx-crc)
    {
        const auto j = runAndParse(
            {"r9-cryo-cooler", "heartbeat", "--port", "/dev/ttyACM0", "--crc-mode", "safe", "--verify-rx-crc"},
            0, factory, ov);
        assert(j.at("data").at("heartbeat_bits").text == "0x00029003");
        assert(j.at("data").at("heartbeat_flags").items.size() == 18u);
        assert(j.at("data").at("heartbeat_flags").items[0].at("set").text == "true");
        assert(j.at("data").at("heartbeat_flags").items[5].at("set").text == "false");
        assert(mockCryo->openedPort == "/dev/ttyACM0");
    }

    // heartbeat with corrupted RX CRC -> -EBADMSG
    mockCryo->corruptRxCrc = true;
    {
        const auto j = runAndParse(
            {"r9-cryo-cooler", "heartbeat", "--port", "/dev/ttyACM0", "--verify-rx-crc"},
            3, factory, ov);
        assert(j.at("error").text == std::to_string(-EBADMSG));
    }
    mockCryo->corruptRxCrc = false;

    // telemetry (legacy CRC mode)
    mockCryo->replyCrcMode = R8CryoCrcMode::LegacySignedCharQuirk;
    {
        const auto j = runAndParse(
            {"r9-cryo-cooler", "telemetry", "--port", "/dev/ttyACM0", "--crc-mode", "legacy", "--verify-rx-crc"},
            0, factory, ov);
        assert(j.at("data").at("crc_mode").text == "legacy");
        assert(j.at("data").at("hw_version").text == "3");
        assert(j.at("data").at("fw_version").text == "2.012");
        assert(j.at("data").at("power_level").text == "200");
        assert(std::fabs(std::strtod(j.at("data").at("tec_temp_c").text.c_str(), nullptr) - (-12.5)) < 1e-4);
        assert(std::fabs(std::strtod(j.at("data").at("tec_voltage_v").text.c_str(), nullptr) - 10.0) < 1e-5);
    }
    mockCryo->replyCrcMode = R8CryoCrcMode::SafeUnsigned;

    // apply custom settings with --apply
    mockCryo->sentLog.clear();
    {
        const auto j = runAndParse(
            {"r9-cryo-cooler", "apply", "--port", "/dev/ttyACM0", "--apply",
             "--power-level", "180", "--target-temp", "12.5", "--setpoint-offset", "-4.5",
             "--p-coef", "95", "--i-coef", "1.5", "--d-coef", "0.25",
             "--thermistor-coef", "1.1", "--low-power-mode", "1", "--temp-sensor-mode", "1"},
            0, factory, ov);
        assert(j.at("data").at("applied").text == "true");
        assert(j.at("data").at("mode").text == "custom");
        assert(j.at("data").at("power_level").text == "180");
        assert(mockCryo->sentLog.size() == 9u);
        // D02-05 regression: SetPowerLevel (0x1D) MUST be sent LAST after setpoint/PID/modes!
        assert(mockCryo->sentLog[0].first == static_cast<std::uint8_t>(R8CryoCmd::SetSetpointOffset));
        assert(mockCryo->sentLog[8].first == static_cast<std::uint8_t>(R8CryoCmd::SetPowerLevel));
        assert(mockCryo->sentLog[8].second == 180u);
    }

    // apply --unregulated --apply
    mockCryo->sentLog.clear();
    {
        const auto j = runAndParse(
            {"r9-cryo-cooler", "apply", "--port", "/dev/ttyACM0", "--unregulated", "--apply"},
            0, factory, ov);
        assert(j.at("data").at("mode").text == "unregulated");
        assert(j.at("data").at("power_level").text == "255");
        assert(mockCryo->sentLog.size() == 9u);
        assert(mockCryo->sentLog[8].second == 255u);
    }

    // apply --enable-cryo true/false --apply
    mockCryo->sentLog.clear();
    {
        const auto j = runAndParse(
            {"r9-cryo-cooler", "apply", "--port", "/dev/ttyACM0", "--enable-cryo", "true", "--apply"},
            0, factory, ov);
        assert(j.at("data").at("mode").text == "enable_cryo");
        assert(j.at("data").at("p_coef").text == "100");
        assert(mockCryo->sentLog.size() == 3u);
    }
    mockCryo->sentLog.clear();
    {
        const auto j = runAndParse(
            {"r9-cryo-cooler", "apply", "--port", "/dev/ttyACM0", "--enable-cryo", "false", "--apply"},
            0, factory, ov);
        assert(j.at("data").at("mode").text == "disable_cryo");
        assert(j.at("data").at("p_coef").text == "0");
        assert(mockCryo->sentLog.size() == 3u);
    }

    // reset --apply
    mockCryo->sentLog.clear();
    {
        const auto j = runAndParse(
            {"r9-cryo-cooler", "reset", "--port", "/dev/ttyACM0", "--apply"},
            0, factory, ov);
        assert(j.at("data").at("reset_sent").text == "true");
        assert(mockCryo->sentLog.size() == 1u);
        assert(mockCryo->sentLog[0].first == static_cast<std::uint8_t>(R8CryoCmd::ResetBoard));
    }

    // openDevice error propagation
    mockCryo->openErr = -EACCES;
    {
        const auto j = runAndParse(
            {"r9-cryo-cooler", "telemetry", "--port", "/dev/ttyACM0"}, 3, factory, ov);
        assert(j.at("error").text == std::to_string(-EACCES));
    }
    mockCryo->openErr = 0;

    // Offline capture replay (ZERO additional device calls)
    const unsigned cryoBeforeOffline = cryoCalls;
    TempFile capPoll(
        "cryo-poll",
        "{\"schema\":1,\"board\":\"global\",\"action\":\"cryo-cooler-poll\",\"pci_vendor\":32902,"
        "\"inputs\":{\"connected\":true,\"heartbeat_bits\":4099,\"tec_voltage_raw\":211,"
        "\"tec_current_raw\":47,\"fw_version_raw\":1281}}");
    {
        const auto j = runAndParse({"r9-cryo-cooler", "telemetry", "--capture", capPoll.path()}, 0, factory, ov);
        assert(j.at("data").at("offline").text == "true");
        assert(j.at("data").at("hardware_accessed").text == "false");
        assert(j.at("data").at("fields").items[0].at("display").text == "1.005");
    }
    TempFile capApply(
        "cryo-apply",
        "{\"schema\":1,\"board\":\"global\",\"action\":\"cryo-cooler-apply\",\"pci_vendor\":32902,"
        "\"inputs\":{\"mode\":\"unregulated\"}}");
    {
        const auto j = runAndParse({"r9-cryo-cooler", "apply", "--capture", capApply.path()}, 0, factory, ov);
        assert(j.at("data").at("offline").text == "true");
        assert(j.at("data").at("fields").items[1].at("display").text == "255");
    }
    assert(cryoCalls == cryoBeforeOffline && factoryCalls == 0u);
}

// ===========================================================================
// 3. r9-serial-monitor tests
// ===========================================================================
void testSerialMonitor() {
    unsigned factoryCalls = 0u;
    unsigned serialCalls = 0u;
    BackendFactory factory = [&]() -> std::unique_ptr<HardwareBackend> {
        ++factoryCalls;
        return std::unique_ptr<HardwareBackend>(new MockHardwareBackend());
    };

    auto mockSerial = std::make_shared<MockSerialTransport>();
    mockSerial->ports = {"/dev/ttyS0", "/dev/ttyUSB0"};

    R9D02DeviceOverrides ov;
    ov.makeSerial = [&]() -> std::shared_ptr<R8SerialTransport> {
        ++serialCalls;
        return mockSerial;
    };

    // Validation & --apply gates BEFORE device calls
    const std::vector<std::vector<std::string>> badCases = {
        {"r9-serial-monitor"},
        {"r9-serial-monitor", "unknown"},
        {"r9-serial-monitor", "ports", "--apply"},
        {"r9-serial-monitor", "send", "--port", "/dev/ttyUSB0", "--data", "PING"},
        {"r9-serial-monitor", "send", "--apply", "--port", "/dev/ttyUSB0"},
        {"r9-serial-monitor", "send", "--apply", "--data", "PING"},
        {"r9-serial-monitor", "send", "--apply", "--port", "/dev/../ttyUSB0", "--data", "PING"},
        {"r9-serial-monitor", "send", "--apply", "--port", "/dev/ttyUSB0", "--data", "PING", "--baud", "0"},
        {"r9-serial-monitor", "send", "--apply", "--port", "/dev/ttyUSB0", "--data", "PING",
         "--baud", "115200", "--tx-baud", "9600"},
        {"r9-serial-monitor", "record"},
        {"r9-serial-monitor", "record", "--port", "/dev/ttyUSB0", "--pack-size", "0"},
        {"r9-serial-monitor", "svi-decode"},
        {"r9-serial-monitor", "svi-decode", "--file", "a.csv", "--capture", "b.json"},
        {"r9-serial-monitor", "slew-rate"},
        {"r9-serial-monitor", "slew-rate", "--file", "a.bin", "--port", "/dev/ttyUSB0"},
        {"r9-serial-monitor", "slew-rate", "--file", "a.bin", "--baud", "115200"},
        {"r9-serial-monitor", "slew-rate", "--port", "/dev/ttyUSB0", "--pack-size", "1"}
    };
    for (std::size_t i = 0; i < badCases.size(); ++i) {
        const auto j = runAndParse(badCases[i], 2, factory, ov);
        assert(j.at("error").text == std::to_string(-EINVAL));
    }
    assert(factoryCalls == 0u && serialCalls == 0u && mockSerial->openCalls == 0u);

    // ports (strictly read-only enumeration: MUST NOT open any tty)
    {
        const auto j = runAndParse({"r9-serial-monitor", "ports"}, 0, factory, ov);
        assert(j.at("data").at("port_count").text == "2");
        assert(j.at("data").at("ports").items[1].text == "/dev/ttyUSB0");
        assert(mockSerial->openCalls == 0u);
    }

    // send --apply --read-reply (targets requested port directly, never opens /dev/ttyS0)
    mockSerial->rxQueue = {'O', 'K', '\n'};
    {
        const auto j = runAndParse(
            {"r9-serial-monitor", "send", "--port", "/dev/ttyUSB0", "--baud", "115200",
             "--data", "PING", "--read-reply", "--apply"},
            0, factory, ov);
        assert(j.at("data").at("bytes_sent").text == "4");
        assert(j.at("data").at("reply_text").text == "OK\n");
        assert(mockSerial->openedPort == "/dev/ttyUSB0");
        assert(mockSerial->openedTx == 115200u && mockSerial->openedRx == 115200u);
        assert(mockSerial->writtenBytes.size() == 4u);
        assert(mockSerial->closeCalls == 1u);
    }

    // send write failure -> exit 3
    mockSerial->writeErr = -EIO;
    {
        const auto j = runAndParse(
            {"r9-serial-monitor", "send", "--port", "/dev/ttyUSB0", "--data", "AT", "--apply"},
            3, factory, ov);
        assert(j.at("error").text == std::to_string(-EIO));
    }
    mockSerial->writeErr = 0;

    // record (live capture + truncation check)
    mockSerial->boundCapture = {10u, 20u, 30u, 40u};
    {
        const auto j = runAndParse(
            {"r9-serial-monitor", "record", "--port", "/dev/ttyUSB0",
             "--tx-baud", "115200", "--rx-baud", "230400", "--pack-size", "4", "--max-samples", "2"},
            0, factory, ov);
        assert(mockSerial->lastPackSize == 4u);
        assert(mockSerial->openedTx == 115200u && mockSerial->openedRx == 230400u);
        assert(j.at("data").at("sample_count").text == "4");
        assert(j.at("data").at("csv_truncated").text == "true");
        assert(j.at("data").at("record_csv").text == "10,\n20,\n");
        assert(j.at("data").at("dialog_message").text == "record.csv Saved!");
    }

    // slew-rate live
    mockSerial->boundCapture = {0x34u, 0x12u, 0xCDu, 0xABu};
    {
        const auto j = runAndParse(
            {"r9-serial-monitor", "slew-rate", "--port", "/dev/ttyUSB0",
             "--pack-size", "4", "--max-samples", "1"},
            0, factory, ov);
        assert(mockSerial->lastPackSize == 4u);
        assert(j.at("data").at("sample_count").text == "2");
        assert(j.at("data").at("samples_returned").text == "1");
        assert(j.at("data").at("samples_truncated").text == "true");
        assert(j.at("data").at("samples").items[0].at("time_ns").text == "440");
        assert(j.at("data").at("samples").items[0].at("raw_code").text == "4660");
    }

    // Offline svi-decode --file FILE (ZERO device / factory calls!) — real 3-wire SVI3 Write packet
    const unsigned serialBeforeOffline = serialCalls;
    auto mirrorU8 = [](std::uint8_t v, int bits) -> std::uint8_t {
        unsigned out = 0u;
        unsigned cur = static_cast<unsigned>(v);
        for (int i = 0; i < bits; ++i) {
            out = (out << 1u) | (cur & 1u);
            cur >>= 1u;
        }
        return static_cast<std::uint8_t>(out & 0xFFu);
    };
    std::ostringstream sviCsv;
    auto pushClk = [&](int svd, int svt) {
        const int low = (svd & 1) | ((svt & 1) << 1);
        sviCsv << low << ",\n" << (low | 4) << ",\n"; // SVC = bit 2
    };
    pushClk(0, 1);
    pushClk(1, 1); // Start bit
    const std::uint8_t wireCmd = static_cast<std::uint8_t>(mirrorU8(2u, 3) << 2u); // Write Cmd
    const std::uint8_t wireReg = mirrorU8(0x27u, 8); // OCP_THRESH
    const std::uint8_t wireData = mirrorU8(0xA5u, 8);
    const std::uint8_t wireCrc = mirrorU8(0x05u, 3);
    const std::uint8_t wireEnd = mirrorU8(0x01u, 2);
    const std::uint8_t wireAck = mirrorU8(0x01u, 2); // Completed Ack
    for (int b = 0; b < 8; ++b) pushClk((wireCmd >> b) & 1, 1);
    for (int b = 0; b < 8; ++b) pushClk((wireReg >> b) & 1, 1);
    for (int b = 0; b < 8; ++b) pushClk((wireData >> b) & 1, 1);
    for (int b = 0; b < 3; ++b) pushClk((wireCrc >> b) & 1, 1);
    for (int b = 0; b < 2; ++b) pushClk((wireEnd >> b) & 1, 1);
    pushClk(0, 0);
    pushClk(0, 0); // Slave Ack
    pushClk(0, wireAck & 1);
    pushClk(0, (wireAck >> 1) & 1);

    TempFile sviFile("svi-ok", sviCsv.str());
    {
        const auto j = runAndParse({"r9-serial-monitor", "svi-decode", "--file", sviFile.path()},
                                   0, factory, ov);
        assert(j.at("data").at("offline").text == "true");
        assert(j.at("data").at("hardware_accessed").text == "false");
        assert(j.at("data").at("packet_count").text == "1");
        const auto &p0 = j.at("data").at("packets").items[0];
        assert(p0.at("cmd_type").text == "Write Cmd");
        assert(p0.at("reg_index").text == "0x27");
        assert(p0.at("reg_name").text == "OCP_THRESH");
        assert(p0.at("data").text == "0xa5");
        assert(p0.at("crc").text == "0x05");
        assert(p0.at("end_packet").text == "0x01");
        assert(p0.at("slave_ack").text == "true");
        assert(p0.at("ack_status").text == "Completed Ack");
        assert(j.at("data").at("dialog_message").text == "svi_d Saved!");
    }

    TempFile sviEmpty("svi-empty", "not_numbers\n");
    {
        const auto j = runAndParse({"r9-serial-monitor", "svi-decode", "--file", sviEmpty.path()},
                                   3, factory, ov);
        assert(j.at("error").text == std::to_string(-ENODATA));
    }

    // Offline slew-rate --file FILE (ZERO device / factory calls!)
    TempFile slewFile("slew-ok", std::vector<std::uint8_t>{0x34u, 0x12u, 0xCDu, 0xABu});
    {
        const auto j = runAndParse({"r9-serial-monitor", "slew-rate", "--file", slewFile.path()},
                                   0, factory, ov);
        assert(j.at("data").at("offline").text == "true");
        assert(j.at("data").at("hardware_accessed").text == "false");
        assert(j.at("data").at("sample_count").text == "2");
        assert(j.at("data").at("samples_truncated").text == "false");
        assert(j.at("data").at("min_code").text == "4660");
        assert(j.at("data").at("max_code").text == "43981");
        assert(j.at("data").at("samples").items[1].at("time_ns").text == "880");
    }

    TempFile slewShort("slew-short", std::vector<std::uint8_t>{0x01u});
    {
        const auto j = runAndParse({"r9-serial-monitor", "slew-rate", "--file", slewShort.path()},
                                   3, factory, ov);
        assert(j.at("error").text == std::to_string(-ENODATA));
    }

    // Offline --capture FILE for record / slew-rate
    TempFile recCap(
        "serial-rec-cap",
        "{\"schema\":1,\"board\":\"global\",\"action\":\"serial-mon-record\",\"pci_vendor\":32902,"
        "\"inputs\":{\"samples\":[1,2,3]}}");
    {
        const auto j = runAndParse({"r9-serial-monitor", "record", "--capture", recCap.path()},
                                   0, factory, ov);
        assert(j.at("data").at("offline").text == "true");
        assert(j.at("data").at("fields").items[1].at("display").text == "3");
    }

    assert(serialCalls == serialBeforeOffline && factoryCalls == 0u);
}

// ===========================================================================
// 4. r9-whea-monitor tests
// ===========================================================================
void testWheaMonitor() {
    unsigned factoryCalls = 0u;
    unsigned wheaCalls = 0u;
    BackendFactory factory = [&]() -> std::unique_ptr<HardwareBackend> {
        ++factoryCalls;
        return std::unique_ptr<HardwareBackend>(new MockHardwareBackend());
    };

    auto mockWhea = std::make_shared<MockWheaSource>();
    R9D02DeviceOverrides ov;
    ov.makeWhea = [&](std::shared_ptr<R8LowLevelBus> bus) -> std::shared_ptr<R8WheaLogSource> {
        ++wheaCalls;
        mockWhea->observedBus = std::move(bus);
        return mockWhea;
    };

    // Validation failures BEFORE factory / whea access
    const std::vector<std::vector<std::string>> badCases = {
        {"r9-whea-monitor"},
        {"r9-whea-monitor", "unknown"},
        {"r9-whea-monitor", "poll", "--apply"},
        {"r9-whea-monitor", "poll", "--file", "a.xml"},
        {"r9-whea-monitor", "parse"},
        {"r9-whea-monitor", "parse", "--apply"},
        {"r9-whea-monitor", "parse", "--file", "a.xml", "--capture", "b.json"},
        {"r9-whea-monitor", "parse", "--file", "a.xml", "positional"}
    };
    for (std::size_t i = 0; i < badCases.size(); ++i) {
        const auto j = runAndParse(badCases[i], 2, factory, ov);
        assert(j.at("error").text == std::to_string(-EINVAL));
    }
    assert(factoryCalls == 0u && wheaCalls == 0u);

    // Live poll: empty XML + no MCE + no backend -> no_boot_event
    {
        const auto j = runAndParse({"r9-whea-monitor", "poll"}, 0, BackendFactory(), ov);
        assert(j.at("data").at("status").text == "no_boot_event");
        assert(j.at("data").at("has_boot_event").text == "false");
        assert(mockWhea->observedBus == nullptr);
    }

    // Live poll with BackendFactory -> lowLevel bus propagated for MSR 0x179 fallback
    {
        const auto j = runAndParse({"r9-whea-monitor", "poll"}, 0, factory, ov);
        assert(factoryCalls == 1u);
        assert(mockWhea->observedBus != nullptr);
        assert(j.at("data").at("status").text == "linux_mce_fallback");
        assert(j.at("data").at("linux_mce_fallback_used").text == "true");
        assert(j.at("data").at("formatted_text").text.find("msr_mcg_cap banks=8") != std::string::npos);
    }

    // Live poll: Linux sysfs MCE fallback (legacy mock without RAS -> linux_ras == null)
    mockWhea->mceLines = {"mce: [Hardware Error]: CPU 4: Bank 5"};
    {
        const auto j = runAndParse({"r9-whea-monitor", "poll"}, 0, BackendFactory(), ov);
        assert(j.at("data").at("status").text == "linux_mce_fallback");
        assert(j.at("data").at("linux_ras").kind == capture_json::Json::Null);
        assert(j.at("data").at("formatted_text").text.find("Bank 5") != std::string::npos);
    }
    mockWhea->mceLines.clear();

    // R16 Live poll: Hermetic populated EDAC sysfs temp tree + EL8 skx_edac "0 CE" + APEI /dev/kmsg
    {
        TempDirTree tree("edac-kmsg");
        tree.writeFile("devices/system/machinecheck/machinecheck0/check_interval", "300\n");
        tree.writeFile("devices/system/machinecheck/machinecheck0/tolerant", "1\n");
        tree.writeFile("devices/system/edac/mc/mc0/mc_name", "Intel_10nm Socket#0 IMC#0\n");
        tree.writeFile("devices/system/edac/mc/mc0/ce_count", "0\n");
        tree.writeFile("devices/system/edac/mc/mc0/ue_count", "0\n");
        tree.writeFile("devices/system/edac/mc/mc0/ce_noinfo_count", "0\n");
        tree.writeFile("devices/system/edac/mc/mc0/ue_noinfo_count", "0\n");
        tree.writeFile("devices/system/edac/mc/mc0/seconds_since_reset", "11400\n");
        tree.writeFile("devices/system/edac/mc/mc0/size_mb", "32768\n");
        tree.writeFile("devices/system/edac/mc/mc0/dimm0/dimm_label", "CPU_SrcID#0_MC#0_Chan#0_DIMM#0\n");
        tree.writeFile("devices/system/edac/mc/mc0/dimm0/dimm_location", "channel 0 slot 0\n");
        tree.writeFile("devices/system/edac/mc/mc0/dimm0/dimm_mem_type", "Unbuffered-DDR5\n");
        tree.writeFile("devices/system/edac/mc/mc0/dimm0/dimm_edac_mode", "SECDED\n");
        tree.writeFile("devices/system/edac/mc/mc0/dimm0/size", "32768\n");
        tree.writeFile("devices/system/edac/mc/mc0/dimm0/dimm_ce_count", "0\n");
        tree.writeFile("devices/system/edac/mc/mc0/dimm0/dimm_ue_count", "0\n");

        // Also test rank* and csrow* fallback paths on mc1 and mc2
        tree.writeFile("devices/system/edac/mc/mc1/mc_name", "Intel_10nm Socket#0 IMC#1\n");
        tree.writeFile("devices/system/edac/mc/mc1/ce_count", "0\n");
        tree.writeFile("devices/system/edac/mc/mc1/ue_count", "0\n");
        tree.writeFile("devices/system/edac/mc/mc1/rank0/dimm_label", "RANK_B0\n");
        tree.writeFile("devices/system/edac/mc/mc1/rank0/size", "16384\n");

        tree.writeFile("devices/system/edac/mc/mc2/mc_name", "amd64_edac\n");
        tree.writeFile("devices/system/edac/mc/mc2/ce_count", "0\n");
        tree.writeFile("devices/system/edac/mc/mc2/ue_count", "0\n");
        tree.writeFile("devices/system/edac/mc/mc2/csrow0/ch0_dimm_label", "CSROW_C0\n");
        tree.writeFile("devices/system/edac/mc/mc2/csrow0/mem_type", "Unbuffered-DDR5\n");
        tree.writeFile("devices/system/edac/mc/mc2/csrow0/edac_mode", "SECDED\n");
        tree.writeFile("devices/system/edac/mc/mc2/csrow0/size_mb", "32768\n");

        const std::string kmsgContent =
            "7,46360,643060638,-;EDAC skx MC0: HANDLING MCE MEMORY ERROR\n"
            " SUBSYSTEM=edac\n"
            "7,46361,643060638,-;EDAC skx MC0: CPU 0: Machine Check Event: 0x0 Bank 255: 0x940000000000009f\n"
            "7,46362,643060639,-;EDAC skx MC0: TSC 0x0 \n"
            "7,46363,643060639,-;EDAC skx MC0: ADDR 0x349fe9a80 \n"
            "7,46364,643060639,-;EDAC skx MC0: MISC 0x0 \n"
            "7,46365,643060640,-;EDAC skx MC0: PROCESSOR 0:0x806f8 TIME 1798868177 SOCKET 0 APIC 0x0\n"
            "4,46366,643060641,-;EDAC MC0: 0 CE memory read error on CPU_SrcID#0_MC#0_Chan#0_DIMM#0 "
            "(channel:0 slot:0 page:0x349fe9 offset:0xa80 grain:32 syndrome:0x0 -  err_code:0x0000:0x009f  SystemAddress:0x349fe9a80)\n"
            "6,46370,643098000,-;{129}[Hardware Error]: Hardware error from APEI Generic Hardware Error Source: 0\n"
            "6,46371,643098001,-;{129}[Hardware Error]: event severity: corrected\n"
            "6,46372,643098002,-;{129}[Hardware Error]:   physical_address: 0x0000000300d1cf80\n"
            "6,46373,643098003,-;{129}[Hardware Error]:   error_type: 13, scrub corrected error\n"
            "6,46374,643098004,-;{129}[Hardware Error]:   DIMM location: NODE 0 CPU0_DIMM_A1 \n"
            "4,46375,643098010,-;core: [Hardware Error]: Machine check events logged\n"
            "4,46376,643098100,-;EDAC MC0: 0 CE memory read error on CPU_SrcID#0_MC#0_Chan#0_DIMM#0 "
            "(channel:0 slot:0 page:0x300d1c offset:0xf80 grain:32 syndrome:0x0 -  SystemAddress:0x300d1cf80)\n";
        TempFile kmsgFile("kmsg-el8", kmsgContent);

        R9D02DeviceOverrides rasOv;
        rasOv.makeWhea = [&](std::shared_ptr<R8LowLevelBus> bus) {
            return octool::platform::makeLinuxSysfsWheaSource(std::move(bus), tree.root(), kmsgFile.path());
        };
        const auto j = runAndParse({"r9-whea-monitor", "poll"}, 0, BackendFactory(), rasOv);
        assert(j.at("data").at("status").text == "linux_mce_fallback");
        assert(j.at("data").at("linux_mce_fallback_used").text == "true");
        assert(j.at("data").at("total_recent_boot_errors").text == "2");

        const auto &ras = j.at("data").at("linux_ras");
        assert(ras.kind == capture_json::Json::Object);
        assert(ras.at("populated").text == "true");
        assert(ras.at("kmsg_accessible").text == "true");
        assert(ras.at("kmsg_error").text == "0");
        assert(ras.at("kmsg_records_scanned").text == "14");
        assert(ras.at("edac_sysfs_ce_total").text == "0");
        assert(ras.at("kmsg_apei_corrected_count").text == "1");
        assert(ras.at("kmsg_edac_ce_events").text == "2");
        assert(ras.at("kmsg_edac_ce_count_sum").text == "2");
        assert(ras.at("kmsg_mce_events").text == "1");
        assert(ras.at("total_ce_errors").text == "2");
        assert(ras.at("total_ue_errors").text == "0");
        assert(ras.at("memory_controller_count").text == "3");
        assert(ras.at("memory_controllers").items[0].at("id").text == "mc0");
        assert(ras.at("memory_controllers").items[0].at("seconds_since_reset").text == "11400");
        assert(ras.at("memory_controllers").items[0].at("dimms").items[0].at("label").text ==
               "CPU_SrcID#0_MC#0_Chan#0_DIMM#0");
        assert(ras.at("memory_controllers").items[1].at("dimms").items[0].at("id").text == "rank0");
        assert(ras.at("memory_controllers").items[2].at("dimms").items[0].at("id").text == "csrow0");
        assert(ras.at("dimm_labels_with_errors").items.size() == 2u);
        assert(ras.at("recent_event_count").text == "4");
        assert(ras.at("recent_events").items[0].at("source").text == "edac");
        assert(ras.at("recent_events").items[0].at("phys_addr").text == "0x300d1cf80");
        assert(j.at("data").at("formatted_text").text.find("Linux RAS / EDAC / kmsg Summary:") !=
               std::string::npos);
        assert(j.at("data").at("formatted_text").text.find("edac/mc0") != std::string::npos);

        // Missing/inaccessible kmsg still returns EDAC sysfs counters!
        tree.writeFile("devices/system/edac/mc/mc0/ce_count", "7\n");
        tree.writeFile("devices/system/edac/mc/mc0/dimm0/dimm_ce_count", "7\n");
        R9D02DeviceOverrides noKmsgOv;
        noKmsgOv.makeWhea = [&](std::shared_ptr<R8LowLevelBus> bus) {
            return octool::platform::makeLinuxSysfsWheaSource(
                std::move(bus), tree.root(), kmsgFile.path() + ".missing");
        };
        const auto jNoKmsg = runAndParse({"r9-whea-monitor", "poll"}, 0, BackendFactory(), noKmsgOv);
        assert(jNoKmsg.at("data").at("total_recent_boot_errors").text == "7");
        const auto &rasNoKmsg = jNoKmsg.at("data").at("linux_ras");
        assert(rasNoKmsg.at("populated").text == "true");
        assert(rasNoKmsg.at("kmsg_accessible").text == "false");
        assert(rasNoKmsg.at("kmsg_error").text != "0");
        assert(rasNoKmsg.at("edac_sysfs_ce_total").text == "7");
        assert(rasNoKmsg.at("total_ce_errors").text == "7");
        assert(rasNoKmsg.at("dimm_labels_with_errors").items.size() == 1u);
        assert(rasNoKmsg.at("dimm_labels_with_errors").items[0].text == "CPU_SrcID#0_MC#0_Chan#0_DIMM#0");

#ifdef __linux__
        // Linux-only: FIFO rejection with -EINVAL (ZERO blocking!)
        const std::string fifoPath = tree.root() + "/fake_kmsg.fifo";
        if (::mkfifo(fifoPath.c_str(), 0600) == 0) {
            tree.trackFile(fifoPath);
            R9D02DeviceOverrides fifoOv;
            fifoOv.makeWhea = [&](std::shared_ptr<R8LowLevelBus> bus) {
                return octool::platform::makeLinuxSysfsWheaSource(std::move(bus), tree.root(), fifoPath);
            };
            const auto jFifo = runAndParse({"r9-whea-monitor", "poll"}, 0, BackendFactory(), fifoOv);
            assert(jFifo.at("data").at("linux_ras").at("kmsg_accessible").text == "false");
            assert(jFifo.at("data").at("linux_ras").at("kmsg_error").text == std::to_string(-EINVAL));
            assert(jFifo.at("data").at("total_recent_boot_errors").text == "7");
        }
#endif
    }

    // Live poll: full EVTX XML with APIC/PID resolution, caps & dedup
    mockWhea->apicMap[8u] = 4;
    mockWhea->pidMap[1234u] = "stress_app";
    mockWhea->xmlLines = {
        "<Event><System><EventID>12</EventID><TimeCreated SystemTime='2026-12-26T10:00:00.000Z'/></System></Event>",
        "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-26T09:00:01.000Z' 'ApicId'>8< Execution ProcessID='1234'</Event>",
        "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-26T09:00:01.000Z' 'ApicId'>8< Execution ProcessID='1234'</Event>",
        "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-26T09:00:02.000Z' 'ApicId'>99< Execution ProcessID='9999'</Event>",
        "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-26T10:05:01.000Z' 'ApicId'>8< Execution ProcessID='1234'</Event>",
        "<Event>Microsoft-Windows-WHEA-Logger SystemTime='BAD' 'ApicId'>8< Execution ProcessID='1'</Event>"
    };
    {
        const auto j = runAndParse({"r9-whea-monitor", "poll"}, 0, BackendFactory(), ov);
        assert(j.at("data").at("status").text == "ok");
        assert(j.at("data").at("has_boot_event").text == "true");
        assert(j.at("data").at("total_recent_boot_errors").text == "1");
        assert(j.at("data").at("recent_boot_count").text == "1");
        assert(j.at("data").at("previous_boot_count").text == "2");
        assert(j.at("data").at("malformed_records_skipped").text == "1");
        assert(j.at("data").at("recent_boot").items[0].at("thread_id").text == "4");
        assert(j.at("data").at("recent_boot").items[0].at("process_name").text == "stress_app");
        // D02-07: newest-first ordering -> 09:00:02 (Unknown 9999) is items[0]!
        assert(j.at("data").at("previous_boot").items[0].at("process_name").text == "Unknown (9999)");
    }

    // Live poll error propagation
    mockWhea->fetchErr = -EACCES;
    {
        const auto j = runAndParse({"r9-whea-monitor", "poll"}, 3, BackendFactory(), ov);
        assert(j.at("error").text == std::to_string(-EACCES));
    }
    mockWhea->fetchErr = 0;

    // Offline parse --file FILE (CRLF + LF mixed, ZERO factory / whea calls!)
    const unsigned wheaBeforeOffline = wheaCalls;
    const unsigned factoryBeforeOffline = factoryCalls;
    TempFile wheaFile(
        "whea-xml",
        "<Event><System><EventID>12</EventID><TimeCreated SystemTime='2026-12-26T10:00:00.000Z'/></System></Event>\r\n"
        "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-26T09:50:00.000Z' 'ApicId'>2< Execution ProcessID='42'</Event>\r\n"
        "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-26T10:01:00.000Z' 'ApicId'>2< Execution ProcessID='42'</Event>\n"
        "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-26T10:02:00.000Z' 'ApicId'>4< Execution ProcessID='77'</Event>\n"
        "<Event>Microsoft-Windows-WHEA-Logger SystemTime='INVALID' 'ApicId'>4< Execution ProcessID='77'</Event>\n");
    {
        const auto j = runAndParse({"r9-whea-monitor", "parse", "--file", wheaFile.path()},
                                   0, factory, ov);
        assert(j.at("data").at("offline").text == "true");
        assert(j.at("data").at("hardware_accessed").text == "false");
        assert(j.at("data").at("status").text == "ok");
        assert(j.at("data").at("total_recent_boot_errors").text == "2");
        assert(j.at("data").at("recent_boot_count").text == "2");
        assert(j.at("data").at("previous_boot_count").text == "1");
        assert(j.at("data").at("malformed_records_skipped").text == "1");
    }

    TempFile wheaEmpty("whea-empty", std::string());
    {
        const auto j = runAndParse({"r9-whea-monitor", "parse", "--file", wheaEmpty.path()},
                                   0, factory, ov);
        assert(j.at("data").at("status").text == "no_boot_event");
    }

    {
        const auto j = runAndParse({"r9-whea-monitor", "parse", "--file", wheaFile.path() + ".missing"},
                                   3, factory, ov);
        assert(j.at("error").text == std::to_string(-ENOENT));
    }

    TempFile wheaCap(
        "whea-cap",
        "{\"schema\":1,\"board\":\"global\",\"action\":\"whea-monitor-parse\",\"pci_vendor\":32902,"
        "\"inputs\":{\"xml_lines\":[]}}");
    {
        const auto j = runAndParse({"r9-whea-monitor", "parse", "--capture", wheaCap.path()},
                                   0, factory, ov);
        assert(j.at("data").at("offline").text == "true");
        assert(j.at("data").at("panel").text == "whea_monitor");
        assert(j.at("data").at("fields").items[0].at("display").text == "no_boot_event");
    }

    // Production 3-arg runR9D02Command offline parse & missing --apply verification
    {
        std::ostringstream oss;
        assert(runR9D02Command({"r9-whea-monitor", "parse", "--file", wheaFile.path()}, oss, factory) == 0);
        const auto j = capture_json::Parser(oss.str(), 65536u).parse();
        assert(j.at("ok").text == "true");
        assert(j.at("data").at("offline").text == "true");
        assert(j.at("data").at("total_recent_boot_errors").text == "2");
    }
    {
        std::ostringstream oss;
        assert(runR9D02Command({"r9-cryo-cooler", "apply", "--port", "/dev/ttyACM0"}, oss, factory) == 2);
        const auto j = capture_json::Parser(oss.str(), 65536u).parse();
        assert(j.at("ok").text == "false");
        assert(j.at("error").text == std::to_string(-EINVAL));
    }
    {
        std::ostringstream oss;
        assert(runR9D02Command({"r9-serial-monitor", "send", "--port", "/dev/ttyUSB0", "--data", "X"},
                               oss, factory) == 2);
        const auto j = capture_json::Parser(oss.str(), 65536u).parse();
        assert(j.at("ok").text == "false");
        assert(j.at("error").text == std::to_string(-EINVAL));
    }

    assert(wheaCalls == wheaBeforeOffline && factoryCalls == factoryBeforeOffline);
}

} // namespace

int main() {
    testCatalogParity();
    testArcMonitor();
    testCryoCooler();
    testSerialMonitor();
    testWheaMonitor();
    std::cout << "r9_d02_cli_test: ALL PASS (4 commands, 14 subcommands, offline & live seams)\n";
    return 0;
}
