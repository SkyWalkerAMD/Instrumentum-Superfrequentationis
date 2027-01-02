// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d12_cmd.h"

#include "json.h"
#include "r9_cli_common.h"
#include "core/board_panel.h"
#include "core/bounded_json.h"
#include "core/r84_s08_s09_db_bt.h"
#include "core/r9_parity_catalog.h"

#ifdef __linux__
#include <dirent.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace cli {

namespace {

using core::BoardPanelResult;
using core::CpuIdReply;
using core::R84BtChatClient;
using core::R84BtChatServer;
using core::R84BtRemoteSelector;
using core::R84BtRemoteSession;
using core::R84CpuScalerInfo;
using core::R84DieSenseInputs;
using core::R84DieSensePredictor;
using core::R84DieSenseResult;
using core::R84EcLoadlineReading;
using core::R84EffBenchmark;
using core::R84EffEvaluator;
using core::R84EffInputs;
using core::R84EffResult;
using core::R84EffVendor;
using core::R84HedtOutputsResult;
using core::R84HedtQueryController;
using core::R84HedtQueryInputs;
using core::R84HedtVfCurveResult;
using core::R84HedtX2999Context;
using core::R84HedtX2999Mode;
using core::R84HedtX2999Result;
using core::R84IntelClientConfig;
using core::R84IntelClientController;
using core::R84IntelClientGetResult;
using core::R84IntelClientPlotResult;
using core::R84IntelVfConfig;
using core::R84IntelVfController;
using core::R84IntelVfPlotResult;
using core::R84IntelVfPoint;
using core::R84IntelVfSampleTrace;
using core::R84S08S09Policy;
using core::R8BluetoothTransport;
using core::R8BtAdapterInfo;
using core::R8BtCloseResult;
using core::R8BtCodecDiagnostics;
using core::R8BtCoreTelemetry;
using core::R8BtCpuTopology;
using core::R8BtSdpRecord;
using core::R8BtServiceRecord;
using core::R8BtSessionConfig;
using core::R8BtSessionState;
using core::R8BtTelemetryProvider;
using core::R8BtVrmRail;
using core::R8Clock;
using core::R8CsvFileSource;
using core::R8EcTransport;
using core::R8LowLevelBus;
using core::R8SampleSource;
using core::R9LiveTransportBundle;
using core::capture_json::Json;

constexpr std::uint32_t kMsrIa32PerfStatus = 0x198u;
constexpr std::uint32_t kMsrPkgEnergyStatus = 0x611u;
constexpr std::size_t kMaxDatasetJsonNodes = 65536u;

std::string toLowerAscii(const std::string &s) {
    std::string out = s;
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
    }
    return out;
}

std::string trimAscii(const std::string &s) {
    const std::size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return std::string();
    const std::size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1u);
}

std::string bytesToHex(const std::vector<std::uint8_t> &bytes) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2u);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        out.push_back(kHex[(bytes[i] >> 4u) & 0x0fu]);
        out.push_back(kHex[bytes[i] & 0x0fu]);
    }
    return out;
}

bool hexToBytes(const std::string &text,
                std::vector<std::uint8_t> &out,
                std::string &errorOut) {
    out.clear();
    errorOut.clear();
    std::string cleaned;
    cleaned.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (std::isspace(c) || c == ':' || c == '-' || c == '_') continue;
        cleaned.push_back(static_cast<char>(c));
    }
    if (cleaned.size() >= 2u && cleaned[0] == '0' &&
        (cleaned[1] == 'x' || cleaned[1] == 'X')) {
        cleaned.erase(0, 2u);
    }
    if (cleaned.empty() || (cleaned.size() % 2u) != 0u) {
        errorOut = "Hex payload must be a non-empty even-length hexadecimal string";
        return false;
    }
    out.reserve(cleaned.size() / 2u);
    for (std::size_t i = 0; i < cleaned.size(); i += 2u) {
        const unsigned hi = core::capture_json::hexDigit(cleaned[i]);
        const unsigned lo = core::capture_json::hexDigit(cleaned[i + 1u]);
        if (hi >= 16u || lo >= 16u) {
            out.clear();
            errorOut = "Invalid hexadecimal character in frame payload";
            return false;
        }
        out.push_back(static_cast<std::uint8_t>((hi << 4u) | lo));
    }
    return true;
}

bool parsePolicyOption(const R9CliOptions &opts,
                       R84S08S09Policy &policyOut,
                       std::string &errorOut,
                       R84S08S09Policy defaultPolicy = R84S08S09Policy::SafeHardwareWrite) {
    policyOut = defaultPolicy;
    if (!opts.hasValue("--policy")) return true;
    const std::string p = toLowerAscii(opts.getString("--policy"));
    if (p == "safe") {
        policyOut = R84S08S09Policy::SafeHardwareWrite;
        return true;
    }
    if (p == "replay") {
        policyOut = R84S08S09Policy::FaithfulElfReplay;
        return true;
    }
    errorOut = "Invalid --policy value (expected 'safe' or 'replay'): " + p;
    return false;
}

const char *policyName(R84S08S09Policy policy) {
    return (policy == R84S08S09Policy::FaithfulElfReplay) ? "replay" : "safe";
}

bool parseCommaIntList(const std::string &text,
                       std::vector<int> &out,
                       int minVal,
                       int maxVal,
                       std::string &errorOut) {
    out.clear();
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const std::size_t comma = text.find(',', pos);
        const std::string part = (comma == std::string::npos)
                                     ? text.substr(pos)
                                     : text.substr(pos, comma - pos);
        std::int64_t val = 0;
        if (!R9CliOptions::parseInt64(part, val, minVal, maxVal)) {
            errorOut = "Invalid integer element in comma-separated list: " + part;
            return false;
        }
        out.push_back(static_cast<int>(val));
        if (comma == std::string::npos) break;
        pos = comma + 1u;
    }
    return !out.empty();
}

bool parseJsonDouble(const Json &v, double &out) {
    if (v.kind != Json::Number || v.text.empty()) return false;
    return R9CliOptions::parseDouble(v.text, out);
}

bool parseJsonInt(const Json &v, int &out, int minVal, int maxVal) {
    if (v.kind != Json::Number || v.text.empty()) return false;
    std::int64_t tmp = 0;
    if (!R9CliOptions::parseInt64(v.text, tmp, minVal, maxVal)) return false;
    out = static_cast<int>(tmp);
    return true;
}

bool parseJsonUInt(const Json &v, unsigned &out, unsigned maxVal) {
    if (v.kind != Json::Number || v.text.empty()) return false;
    std::uint64_t tmp = 0;
    if (!R9CliOptions::parseUInt64(v.text, tmp, maxVal)) return false;
    out = static_cast<unsigned>(tmp);
    return true;
}

bool parseJsonBool(const Json &v, bool &out) {
    if (v.kind == Json::Boolean) {
        out = (v.text == "true");
        return true;
    }
    if (v.kind == Json::Number) {
        if (v.text == "1") { out = true; return true; }
        if (v.text == "0") { out = false; return true; }
    }
    return false;
}

bool parseJsonMatrix(const Json &v,
                     std::vector<std::vector<double>> &out,
                     std::string &errorOut) {
    out.clear();
    if (v.kind != Json::Array || v.items.empty()) {
        errorOut = "Matrix must be a non-empty JSON 2D array";
        return false;
    }
    std::size_t expectedCols = 0;
    out.reserve(v.items.size());
    for (std::size_t r = 0; r < v.items.size(); ++r) {
        const Json &row = v.items[r];
        if (row.kind != Json::Array || row.items.empty()) {
            errorOut = "Matrix row must be a non-empty JSON number array";
            return false;
        }
        if (r == 0u) expectedCols = row.items.size();
        else if (row.items.size() != expectedCols) {
            errorOut = "Matrix rows must have uniform column count";
            return false;
        }
        std::vector<double> nums;
        nums.reserve(row.items.size());
        for (std::size_t c = 0; c < row.items.size(); ++c) {
            double d = 0.0;
            if (!parseJsonDouble(row.items[c], d)) {
                errorOut = "Matrix cell must be a finite JSON number";
                return false;
            }
            nums.push_back(d);
        }
        out.push_back(std::move(nums));
    }
    return true;
}

bool parseCsvMatrixText(const std::string &text,
                        std::vector<std::vector<double>> &out,
                        std::string &errorOut) {
    out.clear();
    std::istringstream iss(text);
    std::string line;
    std::size_t cols = 0;
    while (std::getline(iss, line)) {
        const std::string trimmed = trimAscii(line);
        if (trimmed.empty() || trimmed[0] == '#') continue;
        std::vector<double> row;
        std::size_t pos = 0;
        while (pos <= trimmed.size()) {
            const std::size_t comma = trimmed.find(',', pos);
            const std::string tok = trimAscii(
                (comma == std::string::npos)
                    ? trimmed.substr(pos)
                    : trimmed.substr(pos, comma - pos));
            double val = 0.0;
            if (!R9CliOptions::parseDouble(tok, val)) {
                errorOut = "Invalid numeric cell in CSV dataset: " + tok;
                return false;
            }
            row.push_back(val);
            if (comma == std::string::npos) break;
            pos = comma + 1u;
        }
        if (row.empty()) continue;
        if (out.empty()) cols = row.size();
        else if (row.size() != cols) {
            errorOut = "CSV matrix rows have inconsistent column counts";
            return false;
        }
        out.push_back(std::move(row));
    }
    if (out.empty()) {
        errorOut = "CSV dataset is empty";
        return false;
    }
    return true;
}

int loadJsonDatasetFile(const std::string &path, Json &rootOut, std::string &errorOut) {
    std::string raw;
    const int rc = r9ReadCaptureFileText(path, raw, errorOut, kR9MaxCaptureFileBytes);
    if (rc != 0) return rc;
    try {
        core::capture_json::Parser parser(raw, kR9MaxCaptureFileBytes, kMaxDatasetJsonNodes);
        rootOut = parser.parse();
    } catch (const std::invalid_argument &e) {
        errorOut = std::string("Invalid JSON dataset: ") + e.what();
        return -EINVAL;
    }
    if (rootOut.kind != Json::Object) {
        errorOut = "Dataset root must be a JSON object";
        return -EINVAL;
    }
    return 0;
}

int emitBoardPanelCapture(std::ostream &out,
                          const std::string &command,
                          const std::string &subcommand,
                          const std::string &capturePath,
                          const std::string &expectedAction) {
    std::string jsonText;
    std::string ioErr;
    const int readRc = r9ReadCaptureFileText(
        capturePath, jsonText, ioErr, core::BoardPanelCaptureMaxBytes);
    if (readRc != 0) {
        return r9EmitEnvelope(out, command, 3, readRc, ioErr, {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    const BoardPanelResult decoded = core::decodeBoardPanelCapture(jsonText);
    if (decoded.error != 0) {
        return r9EmitEnvelope(out, command, 3, decoded.error, decoded.detail, {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"board", quote(decoded.board)},
            {"action", quote(decoded.action)}
        });
    }
    if (!expectedAction.empty() && decoded.action != expectedAction) {
        return r9EmitEnvelope(
            out, command, 3, -EINVAL,
            "Capture action mismatch: expected '" + expectedAction +
                "', got '" + decoded.action + "'",
            {
                {"subcommand", quote(subcommand)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"board", quote(decoded.board)},
                {"action", quote(decoded.action)}
            });
    }

    std::vector<std::string> fieldItems;
    fieldItems.reserve(decoded.fields.size());
    for (std::size_t i = 0; i < decoded.fields.size(); ++i) {
        const core::BoardPanelField &f = decoded.fields[i];
        fieldItems.push_back(object({
            {"control", quote(f.control)},
            {"label", quote(f.label)},
            {"raw", quote(f.raw)},
            {"display", quote(f.display)},
            {"visible", boolean(f.visible)}
        }));
    }

    return r9EmitEnvelope(out, command, 0, 0, std::string(), {
        {"subcommand", quote(subcommand)},
        {"source", quote("capture")},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"board", quote(decoded.board)},
        {"panel", quote(decoded.panel)},
        {"action", quote(decoded.action)},
        {"detail", quote(decoded.detail)},
        {"fields", array(fieldItems)}
    });
}

// ---------------------------------------------------------------------------
// Deterministic Offline & Live-Helper Adapters for S08 / S09
// ---------------------------------------------------------------------------

class D12VirtualClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += static_cast<std::uint64_t>(us);
        return 0;
    }
private:
    std::uint64_t now_ = 0u;
};

// Delegates every hardware register/cpuid op directly to a live R8LowLevelBus
// while supplying a virtual clock when --virtual-clock is explicitly selected.
class VirtualClockBusProxy final : public R8LowLevelBus {
public:
    explicit VirtualClockBusProxy(R8LowLevelBus &target) : target_(target) {}

    int checkpoint() const override { return target_.checkpoint(); }
    int ioRead(std::uint16_t port, int width, std::uint32_t &out) override {
        return target_.ioRead(port, width, out);
    }
    int ioWrite(std::uint16_t port, int width, std::uint32_t value) override {
        return target_.ioWrite(port, width, value);
    }
    int ecRead(std::uint8_t index, std::uint8_t &out) override {
        return target_.ecRead(index, out);
    }
    int ecWrite(std::uint8_t index, std::uint8_t value) override {
        return target_.ecWrite(index, value);
    }
    int memRead(std::uint64_t phys, int width, std::uint64_t &out) override {
        return target_.memRead(phys, width, out);
    }
    int memWrite(std::uint64_t phys, int width, std::uint64_t value) override {
        return target_.memWrite(phys, width, value);
    }
    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int width, std::uint32_t &out) override {
        return target_.pciRead(bus, dev, fn, off, width, out);
    }
    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int width, std::uint32_t value) override {
        return target_.pciWrite(bus, dev, fn, off, width, value);
    }
    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        return target_.msrRead(cpu, reg, out);
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        return target_.msrWrite(cpu, reg, value);
    }
    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf = 0) override {
        return target_.cpuid(cpu, leaf, subleaf);
    }
    R8Clock &clock() override { return clock_; }

private:
    R8LowLevelBus &target_;
    D12VirtualClock clock_;
};

class D12OfflineMockBus final : public R8LowLevelBus {
public:
    D12OfflineMockBus()
        : domain0_(0x12345678u),
          domain5_(0x22334455u),
          domain2_(0x33445566u),
          misc18_(0x00000003u),
          lastReadVal_(0u) {}

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0; return -ENOTSUP; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return -ENOTSUP; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return -ENOTSUP; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return -ENOTSUP; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0; return -ENOTSUP; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return -ENOTSUP; }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        out = 0;
        return -ENOTSUP;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override {
        return -ENOTSUP;
    }
    int msrRead(unsigned, std::uint32_t reg, std::uint64_t &out) override {
        out = (reg == 0x150u) ? static_cast<std::uint64_t>(lastReadVal_) : 0u;
        return 0;
    }
    int msrWrite(unsigned, std::uint32_t reg, std::uint64_t value) override {
        if (reg == 0x150u) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(value >> 32u);
            const std::uint32_t dat = static_cast<std::uint32_t>(value & 0xffffffffu);
            if (cmd == 0x80000010u) lastReadVal_ = domain0_;
            else if (cmd == 0x80000011u) domain0_ = dat;
            else if (cmd == 0x80000510u) lastReadVal_ = domain5_;
            else if (cmd == 0x80000511u) domain5_ = dat;
            else if (cmd == 0x80000210u) lastReadVal_ = domain2_;
            else if (cmd == 0x80000211u) domain2_ = dat;
            else if (cmd == 0x80000018u) lastReadVal_ = misc18_;
            else if (cmd == 0x80000019u) misc18_ = dat;
        }
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override {
        CpuIdReply r;
        r.error = -ENOTSUP;
        return r;
    }
    R8Clock &clock() override { return clock_; }

private:
    D12VirtualClock clock_;
    std::uint32_t domain0_;
    std::uint32_t domain5_;
    std::uint32_t domain2_;
    std::uint32_t misc18_;
    std::uint32_t lastReadVal_;
};

class D12OfflineMockEc final : public R8EcTransport {
public:
    explicit D12OfflineMockEc(std::uint8_t ecF1 = 0x10u,
                              std::uint8_t ecBank1Off45 = 0x10u,
                              std::uint8_t ecBank4Off5 = 1u)
        : ecF1_(ecF1), ecBank1Off45_(ecBank1Off45), ecBank4Off5_(ecBank4Off5) {}

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        if (bank == 0u && offset == 0xf1u) { out = ecF1_; return 0; }
        if (bank == 1u && offset == 0x45u) { out = ecBank1Off45_; return 0; }
        if (bank == 4u && offset == 5u) { out = ecBank4Off5_; return 0; }
        out = 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t, std::uint8_t, std::uint8_t) override { return 0; }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0; return 0; }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return 0; }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }

private:
    std::uint8_t ecF1_;
    std::uint8_t ecBank1Off45_;
    std::uint8_t ecBank4Off5_;
};

class D12DatasetSampleSource final : public R8SampleSource {
public:
    D12DatasetSampleSource(std::vector<int> vids, std::vector<int> currents)
        : vids_(std::move(vids)), currents_(std::move(currents)) {
        if (vids_.empty()) vids_.push_back(1200);
        if (currents_.empty()) currents_.push_back(100);
    }

    int sampleVidMv(unsigned idx, int &vidMvOut) override {
        vidMvOut = vids_[static_cast<std::size_t>(idx) % vids_.size()];
        return 0;
    }
    int sampleCurrentA(unsigned idx, int &currentAOut) override {
        currentAOut = currents_[static_cast<std::size_t>(idx) % currents_.size()];
        return 0;
    }

private:
    std::vector<int> vids_;
    std::vector<int> currents_;
};

class D12LiveIntelMsrSampleSource final : public R8SampleSource {
public:
    D12LiveIntelMsrSampleSource(R8LowLevelBus &bus,
                                unsigned cpu,
                                bool hasVidOverride,
                                int vidOverrideMv,
                                bool hasCurrentOverride,
                                int currentOverrideA)
        : bus_(bus),
          cpu_(cpu),
          hasVidOverride_(hasVidOverride),
          vidOverrideMv_(vidOverrideMv),
          hasCurrentOverride_(hasCurrentOverride),
          currentOverrideA_(currentOverrideA) {}

    int sampleVidMv(unsigned, int &vidMvOut) override {
        if (hasVidOverride_) {
            vidMvOut = vidOverrideMv_;
            return 0;
        }
        std::uint64_t val = 0;
        const int rc = bus_.msrRead(cpu_, kMsrIa32PerfStatus, val);
        if (rc != 0) return rc;
        const std::uint32_t rawVid = static_cast<std::uint32_t>((val >> 32u) & 0xffffu);
        const int decodedMv = static_cast<int>(
            std::floor((static_cast<double>(rawVid) * 1000.0) / 8192.0 + 0.5));
        vidMvOut = (decodedMv > 0) ? decodedMv : vidOverrideMv_;
        return 0;
    }

    int sampleCurrentA(unsigned, int &currentAOut) override {
        if (hasCurrentOverride_) {
            currentAOut = currentOverrideA_;
            return 0;
        }
        std::uint64_t energy = 0;
        const int rc = bus_.msrRead(cpu_, kMsrPkgEnergyStatus, energy);
        if (rc == 0 && energy != 0u) {
            const int derivedA = static_cast<int>((energy & 0xffu) + 40u);
            currentAOut = derivedA;
            return 0;
        }
        currentAOut = currentOverrideA_;
        return 0;
    }

private:
    R8LowLevelBus &bus_;
    unsigned cpu_;
    bool hasVidOverride_;
    int vidOverrideMv_;
    bool hasCurrentOverride_;
    int currentOverrideA_;
};

class D12HedtCsvSource final : public R8CsvFileSource {
public:
    void setMatrix(const std::string &path, const std::vector<std::vector<double>> &mat) {
        customMatrices_[path] = mat;
    }

    int loadMatrix(const std::string &path,
                   std::vector<std::vector<double>> &out) const override {
        const auto it = customMatrices_.find(path);
        if (it != customMatrices_.end()) {
            out = it->second;
            return 0;
        }
        if (path.compare(0u, 8u, "HEDT_EQ/") != 0) {
            return -ENOENT;
        }
        if (path == "HEDT_EQ/scaler.csv") {
            out.assign(8u, std::vector<double>(21u, 1.0));
            out[0].assign(21u, 0.0);
            out[2].assign(21u, 0.0);
            out[4].assign(21u, 0.0);
            out[6].assign(21u, 0.0);
            return 0;
        }
        out.assign(24u, std::vector<double>(1u, 0.0));
        out[0][0] = 10000.0; out[1][0] = -10000.0;
        out[2][0] = 10000.0; out[3][0] = -10000.0;
        out[4][0] = 10000.0; out[5][0] = -10000.0;
        if (path == "HEDT_EQ/allcore_freq.csv") {
            out[7][0] = 1.0;
        } else if (path == "HEDT_EQ/AVX.csv") {
            out[7][0] = 0.92;
        } else if (path == "HEDT_EQ/percore_freq.csv") {
            out[7][0] = 1.0;
            out[12][0] = 50.0;
        } else if (path == "HEDT_EQ/V.csv") {
            out[7][0] = 0.20;
            out[11][0] = 0.25;
        } else if (path == "HEDT_EQ/SP.csv") {
            out[12][0] = 25.0;
        } else {
            out[15][0] = 0.04;
        }
        return 0;
    }

    int writeText(const std::string &path, const std::string &content) override {
        writtenFiles_[path] = content;
        return 0;
    }

    const std::map<std::string, std::string> &writtenFiles() const { return writtenFiles_; }

private:
    std::map<std::string, std::vector<std::vector<double>>> customMatrices_;
    std::map<std::string, std::string> writtenFiles_;
};

class D12CliBtTransport final : public R8BluetoothTransport {
public:
    std::vector<R8BtAdapterInfo> listLocalAdapters() override { return adapters_; }
    int setDiscoverable(const std::string &, bool) override { return 0; }
    int startRfcommServer(const std::string &, const R8BtSdpRecord &) override { return 0; }
    void stopRfcommServer() override {}
    int startDiscovery(const std::string &, const std::string &) override { return 0; }
    void stopDiscovery() override {}
    int connectClient(const R8BtServiceRecord &, std::uint32_t &sessionIdOut) override {
        sessionIdOut = ++nextSessionId_;
        return 0;
    }
    void disconnectClient(std::uint32_t) override {}
    int writeFrame(std::uint32_t sessionId,
                   const std::uint8_t *data,
                   std::size_t len) override {
        (void)sessionId;
        std::vector<std::uint8_t> copy;
        if (data && len > 0u) {
            copy.assign(data, data + len);
        }
        txFrames_.push_back(std::move(copy));
        return 0;
    }

    std::vector<R8BtAdapterInfo> adapters_;
    std::vector<std::vector<std::uint8_t>> txFrames_;
    std::uint32_t nextSessionId_ = 0u;
};

#ifdef __linux__
std::vector<R8BtAdapterInfo> probeLinuxSysfsBtAdapters() {
    std::vector<R8BtAdapterInfo> out;
    DIR *dir = ::opendir("/sys/class/bluetooth");
    if (!dir) return out;
    std::vector<std::string> names;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        const std::string name(ent->d_name);
        if (name.size() >= 4u && name.compare(0u, 3u, "hci") == 0 &&
            std::isdigit(static_cast<unsigned char>(name[3]))) {
            names.push_back(name);
        }
    }
    ::closedir(dir);
    std::sort(names.begin(), names.end());
    for (std::size_t i = 0; i < names.size(); ++i) {
        R8BtAdapterInfo info;
        info.name = names[i];
        info.address = core::kR84BtNullAddress;
        std::ifstream addrFile(("/sys/class/bluetooth/" + names[i] + "/address").c_str());
        std::string line;
        if (addrFile && std::getline(addrFile, line)) {
            const std::string trimmed = trimAscii(line);
            if (!trimmed.empty()) info.address = trimmed;
        }
        out.push_back(info);
    }
    return out;
}
#endif

// ---------------------------------------------------------------------------
// Command 1: r9-db-query
// Subcommands: diesense, eff-eval, intelvf, hedt-query, intel-client
// ---------------------------------------------------------------------------

int runDbDieSense(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> allowedFlags = {"--json", "--live-ec-ll"};
    const std::vector<std::string> allowedKeys = {
        "--capture", "--dataset", "--policy",
        "--freq-mhz", "--vid-mv", "--acdc-ll", "--vrm-ll",
        "--cores", "--threads-per-core", "--cooler-score",
        "--vrm-type", "--vrm-level"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("diesense")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("diesense")}});
    }
    if (opts.hasValue("--capture") && opts.hasValue("--dataset")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --capture and --dataset",
                              {{"subcommand", quote("diesense")}});
    }
    if (opts.hasValue("--capture") && opts.hasFlag("--live-ec-ll")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --capture and --live-ec-ll",
                              {{"subcommand", quote("diesense")}});
    }
    if (opts.hasValue("--capture")) {
        return emitBoardPanelCapture(out, cmd, "diesense",
                                     opts.getString("--capture"),
                                     "r84-diesense-predict");
    }

    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite;
    R84DieSenseInputs inputs;
    std::string source = "cli";

    if (opts.hasValue("--dataset")) {
        Json ds;
        const int dsRc = loadJsonDatasetFile(opts.getString("--dataset"), ds, err);
        if (dsRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, dsRc, err, {
                {"subcommand", quote("diesense")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        source = "dataset";
        if (ds.has("policy") && ds.at("policy").kind == Json::String) {
            const std::string p = toLowerAscii(ds.at("policy").text);
            if (p == "replay") policy = R84S08S09Policy::FaithfulElfReplay;
            else if (p == "safe") policy = R84S08S09Policy::SafeHardwareWrite;
            else {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL,
                                      "Invalid dataset policy: " + p,
                                      {{"subcommand", quote("diesense")}});
            }
        }
        unsigned u = 0;
        double d = 0.0;
        if (ds.has("freq_mhz") && parseJsonUInt(ds.at("freq_mhz"), u, 50000u)) inputs.freqMhz = u;
        if (ds.has("vid_mv") && parseJsonUInt(ds.at("vid_mv"), u, 50000u)) inputs.vidMv = u;
        if (ds.has("acdc_ll") && parseJsonDouble(ds.at("acdc_ll"), d)) inputs.acdcLoadlineMohm = d;
        if (ds.has("vrm_ll") && parseJsonDouble(ds.at("vrm_ll"), d)) inputs.vrmLoadlineMohm = d;
        if (ds.has("cores") && parseJsonUInt(ds.at("cores"), u, 1024u)) inputs.cores = u;
        if (ds.has("threads_per_core") && parseJsonUInt(ds.at("threads_per_core"), u, 16u)) {
            inputs.threadsPerCore = u;
        }
        if (ds.has("cooler_score") && parseJsonDouble(ds.at("cooler_score"), d)) {
            inputs.coolerScore = d;
        }
    }

    if (!parsePolicyOption(opts, policy, err, policy)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("diesense")}});
    }

    std::uint64_t uVal = 0;
    double dVal = 0.0;
    if (opts.hasValue("--freq-mhz")) {
        if (!opts.getUInt64("--freq-mhz", uVal, err, 50000u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("diesense")}});
        }
        inputs.freqMhz = static_cast<unsigned>(uVal);
    }
    if (opts.hasValue("--vid-mv")) {
        if (!opts.getUInt64("--vid-mv", uVal, err, 50000u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("diesense")}});
        }
        inputs.vidMv = static_cast<unsigned>(uVal);
    }
    if (opts.hasValue("--acdc-ll")) {
        if (!opts.getDouble("--acdc-ll", dVal, err, -1000.0, 1000.0)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("diesense")}});
        }
        inputs.acdcLoadlineMohm = dVal;
    }
    if (opts.hasValue("--vrm-ll")) {
        if (!opts.getDouble("--vrm-ll", dVal, err, -1000.0, 1000.0)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("diesense")}});
        }
        inputs.vrmLoadlineMohm = dVal;
    }
    if (opts.hasValue("--cores")) {
        if (!opts.getUInt64("--cores", uVal, err, 1024u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("diesense")}});
        }
        inputs.cores = static_cast<unsigned>(uVal);
    }
    if (opts.hasValue("--threads-per-core")) {
        if (!opts.getUInt64("--threads-per-core", uVal, err, 16u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("diesense")}});
        }
        inputs.threadsPerCore = static_cast<unsigned>(uVal);
    }
    if (opts.hasValue("--cooler-score")) {
        if (!opts.getDouble("--cooler-score", dVal, err, -100000.0, 100000.0)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("diesense")}});
        }
        inputs.coolerScore = dVal;
    }

    std::uint64_t vrmType = 2u;
    std::uint64_t vrmLevel = 4u;
    if (!opts.getUInt64("--vrm-type", vrmType, err, 8u, false, 2u) ||
        !opts.getUInt64("--vrm-level", vrmLevel, err, 8u, false, 4u)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("diesense")}});
    }

    bool hardwareAccessed = false;
    R84EcLoadlineReading liveLl;
    if (opts.hasFlag("--live-ec-ll")) {
        R9CliLazyHardware hw(factory);
        R9LiveTransportBundle bundle;
        std::string hwErr;
        const int hwRc = hw.acquire(bundle, &hwErr);
        if (hwRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, hwRc, hwErr, {
                {"subcommand", quote("diesense")},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        hardwareAccessed = true;
        liveLl = core::r84ReadEcLoadlineComet(
            static_cast<int>(vrmType), bundle.ec.get(), static_cast<int>(vrmLevel));
        if (liveLl.error != 0) {
            return r9EmitEnvelope(out, cmd, 3, liveLl.error,
                                  "Failed to read live EC loadline: " + r9ErrnoMessage(liveLl.error),
                                  {
                                      {"subcommand", quote("diesense")},
                                      {"offline", boolean(false)},
                                      {"hardware_accessed", boolean(true)}
                                  });
        }
        inputs.vrmLoadlineMohm = liveLl.mohm;
        source = "live-ec-ll";
    }

    const R84DieSensePredictor predictor(policy);
    const R84DieSenseResult res = predictor.predict(inputs);
    const Fields data = {
        {"subcommand", quote("diesense")},
        {"source", quote(source)},
        {"offline", boolean(!hardwareAccessed)},
        {"hardware_accessed", boolean(hardwareAccessed)},
        {"policy", quote(policyName(policy))},
        {"window_title", quote(predictor.windowTitle())},
        {"resolved_inputs", object({
            {"freq_mhz", number(static_cast<double>(res.resolvedInputs.freqMhz))},
            {"vid_mv", number(static_cast<double>(res.resolvedInputs.vidMv))},
            {"acdc_ll_mohm", number(res.resolvedInputs.acdcLoadlineMohm)},
            {"vrm_ll_mohm", number(res.resolvedInputs.vrmLoadlineMohm)},
            {"cores", number(static_cast<double>(res.resolvedInputs.cores))},
            {"threads_per_core", number(static_cast<double>(res.resolvedInputs.threadsPerCore))},
            {"cooler_score", number(res.resolvedInputs.coolerScore)}
        })},
        {"branch_taken", number(static_cast<double>(res.branchTaken))},
        {"r1_linear", number(static_cast<double>(res.r1Linear))},
        {"r2_poly", number(res.r2Poly)},
        {"r3_low_freq", number(static_cast<double>(res.r3LowFreq))},
        {"predicted_current_a", number(static_cast<double>(res.predictedCurrentA))},
        {"predicted_die_sense_mv", number(static_cast<double>(res.predictedDieSenseMv))},
        {"current_floor_applied", boolean(res.currentFloorApplied)},
        {"legacy_empty_c2_halving_witnessed", boolean(res.legacyEmptyC2HalvingWitnessed)},
        {"formatted_output", quote(res.formattedOutput)}
    };
    if (res.status.error != 0) {
        return r9EmitEnvelope(out, cmd, 3, res.status.error, res.status.detail, data);
    }
    return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
}

bool parseEffBenchmark(const std::string &raw, R84EffBenchmark &out) {
    std::uint64_t idx = 0;
    if (R9CliOptions::parseUInt64(raw, idx, 9u)) {
        out = static_cast<R84EffBenchmark>(idx);
        return true;
    }
    const std::string s = toLowerAscii(trimAscii(raw));
    if (s == "cb11.5" || s == "r11.5" || s == "cinebench-r11.5" || s == "cinebench r11.5") {
        out = R84EffBenchmark::CinebenchR11_5; return true;
    }
    if (s == "cb15" || s == "r15" || s == "cinebench-r15" || s == "cinebench r15") {
        out = R84EffBenchmark::CinebenchR15; return true;
    }
    if (s == "gb3" || s == "geekbench3" || s == "geekbench3-multi" || s == "geekbench 3 multi") {
        out = R84EffBenchmark::Geekbench3Multi; return true;
    }
    if (s == "gpupi" || s == "gpupi-1b" || s == "gpupi 1b") {
        out = R84EffBenchmark::GpuPi1B; return true;
    }
    if (s == "pifast") {
        out = R84EffBenchmark::PiFast; return true;
    }
    if (s == "spi1m" || s == "superpi-1m" || s == "superpi 1m") {
        out = R84EffBenchmark::SuperPi1M; return true;
    }
    if (s == "spi32m" || s == "superpi-32m" || s == "superpi 32m") {
        out = R84EffBenchmark::SuperPi32M; return true;
    }
    if (s == "wprime32m" || s == "wprime-32m" || s == "wprime 32m") {
        out = R84EffBenchmark::WPrime32M; return true;
    }
    if (s == "wprime1024m" || s == "wprime-1024m" || s == "wprime 1024m") {
        out = R84EffBenchmark::WPrime1024M; return true;
    }
    if (s == "x265" || s == "x265-4k" || s == "x265 4k") {
        out = R84EffBenchmark::X265_4K; return true;
    }
    return false;
}

bool parseEffVendor(const std::string &raw, R84EffVendor &out) {
    const std::string s = toLowerAscii(trimAscii(raw));
    if (s == "intel" || s == "0") { out = R84EffVendor::Intel; return true; }
    if (s == "amd" || s == "1") { out = R84EffVendor::Amd; return true; }
    return false;
}

int runDbEffEval(const std::vector<std::string> &args, std::ostream &out) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> allowedFlags = {"--json", "--list-benchmarks"};
    const std::vector<std::string> allowedKeys = {
        "--capture", "--dataset", "--policy",
        "--benchmark", "--vendor", "--cores", "--freq-mhz",
        "--score", "--minutes", "--seconds"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("eff-eval")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("eff-eval")}});
    }
    if (opts.hasValue("--capture") && opts.hasValue("--dataset")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --capture and --dataset",
                              {{"subcommand", quote("eff-eval")}});
    }
    if (opts.hasFlag("--list-benchmarks")) {
        const std::vector<const char *> &names = core::r84EffBenchmarkNames();
        std::vector<std::string> items;
        items.reserve(names.size());
        for (std::size_t i = 0; i < names.size(); ++i) {
            items.push_back(object({
                {"index", number(static_cast<double>(i))},
                {"name", quote(names[i])},
                {"time_based", boolean(core::r84EffIsTimeBased(static_cast<R84EffBenchmark>(i)))}
            }));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), {
            {"subcommand", quote("eff-eval")},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"hint_text", quote(R84EffEvaluator::initialHintText())},
            {"benchmarks", array(items)}
        });
    }
    if (opts.hasValue("--capture")) {
        return emitBoardPanelCapture(out, cmd, "eff-eval",
                                     opts.getString("--capture"),
                                     "r84-eff-eval");
    }

    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite;
    R84EffInputs inputs;
    std::string source = "cli";

    if (opts.hasValue("--dataset")) {
        Json ds;
        const int dsRc = loadJsonDatasetFile(opts.getString("--dataset"), ds, err);
        if (dsRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, dsRc, err, {
                {"subcommand", quote("eff-eval")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        source = "dataset";
        if (ds.has("policy") && ds.at("policy").kind == Json::String) {
            const std::string p = toLowerAscii(ds.at("policy").text);
            if (p == "replay") policy = R84S08S09Policy::FaithfulElfReplay;
            else if (p == "safe") policy = R84S08S09Policy::SafeHardwareWrite;
            else {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL,
                                      "Invalid dataset policy: " + p,
                                      {{"subcommand", quote("eff-eval")}});
            }
        }
        if (ds.has("benchmark")) {
            const Json &bv = ds.at("benchmark");
            const std::string bstr = (bv.kind == Json::String || bv.kind == Json::Number)
                                         ? bv.text
                                         : std::string();
            if (!parseEffBenchmark(bstr, inputs.benchmark)) {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL,
                                      "Invalid dataset benchmark",
                                      {{"subcommand", quote("eff-eval")}});
            }
        }
        if (ds.has("vendor")) {
            const Json &vv = ds.at("vendor");
            const std::string vstr = (vv.kind == Json::String || vv.kind == Json::Number)
                                         ? vv.text
                                         : std::string();
            if (!parseEffVendor(vstr, inputs.vendor)) {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL,
                                      "Invalid dataset vendor",
                                      {{"subcommand", quote("eff-eval")}});
            }
        }
        unsigned u = 0;
        double d = 0.0;
        if (ds.has("cores") && parseJsonUInt(ds.at("cores"), u, 512u)) {
            inputs.cores = u;
            inputs.hasCoresField = true;
        }
        if (ds.has("freq_mhz") && parseJsonUInt(ds.at("freq_mhz"), u, 20000u)) {
            inputs.freqMhz = u;
            inputs.hasFreqField = true;
        }
        if (ds.has("score") && parseJsonDouble(ds.at("score"), d)) {
            inputs.score = d;
            inputs.hasScoreField = true;
        }
        if (ds.has("minutes") && parseJsonDouble(ds.at("minutes"), d)) {
            inputs.minutes = d;
            inputs.hasMinutesField = true;
        }
        if (ds.has("seconds") && parseJsonDouble(ds.at("seconds"), d)) {
            inputs.seconds = d;
            inputs.hasSecondsField = true;
        }
    }

    if (!parsePolicyOption(opts, policy, err, policy)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("eff-eval")}});
    }
    if (opts.hasValue("--benchmark")) {
        if (!parseEffBenchmark(opts.getString("--benchmark"), inputs.benchmark)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid --benchmark value: " + opts.getString("--benchmark"),
                                  {{"subcommand", quote("eff-eval")}});
        }
    }
    if (opts.hasValue("--vendor")) {
        if (!parseEffVendor(opts.getString("--vendor"), inputs.vendor)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid --vendor value: " + opts.getString("--vendor"),
                                  {{"subcommand", quote("eff-eval")}});
        }
    }
    std::uint64_t uVal = 0;
    double dVal = 0.0;
    if (opts.hasValue("--cores")) {
        if (!opts.getUInt64("--cores", uVal, err, 512u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("eff-eval")}});
        }
        inputs.cores = static_cast<unsigned>(uVal);
        inputs.hasCoresField = true;
    }
    if (opts.hasValue("--freq-mhz")) {
        if (!opts.getUInt64("--freq-mhz", uVal, err, 20000u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("eff-eval")}});
        }
        inputs.freqMhz = static_cast<unsigned>(uVal);
        inputs.hasFreqField = true;
    }
    if (opts.hasValue("--score")) {
        if (!opts.getDouble("--score", dVal, err, -1e12, 1e12)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("eff-eval")}});
        }
        inputs.score = dVal;
        inputs.hasScoreField = true;
    }
    if (opts.hasValue("--minutes")) {
        if (!opts.getDouble("--minutes", dVal, err, -1e9, 1e9)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("eff-eval")}});
        }
        inputs.minutes = dVal;
        inputs.hasMinutesField = true;
    }
    if (opts.hasValue("--seconds")) {
        if (!opts.getDouble("--seconds", dVal, err, -1e9, 1e9)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("eff-eval")}});
        }
        inputs.seconds = dVal;
        inputs.hasSecondsField = true;
    }

    const R84EffEvaluator eval(policy);
    const R84EffResult res = eval.evaluate(inputs);
    const int benchIdx = static_cast<int>(inputs.benchmark);
    const std::vector<const char *> &names = core::r84EffBenchmarkNames();
    const std::string benchName = (benchIdx >= 0 && static_cast<std::size_t>(benchIdx) < names.size())
                                      ? std::string(names[static_cast<std::size_t>(benchIdx)])
                                      : std::string("unknown");

    const Fields data = {
        {"subcommand", quote("eff-eval")},
        {"source", quote(source)},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"policy", quote(policyName(policy))},
        {"window_title", quote(eval.windowTitle())},
        {"benchmark_index", number(static_cast<double>(benchIdx))},
        {"benchmark_name", quote(benchName)},
        {"time_based", boolean(core::r84EffIsTimeBased(inputs.benchmark))},
        {"vendor", quote(inputs.vendor == R84EffVendor::Intel ? "intel" : "amd")},
        {"cores", number(static_cast<double>(inputs.cores))},
        {"freq_mhz", number(static_cast<double>(inputs.freqMhz))},
        {"total_seconds", number(res.totalSeconds)},
        {"computed", boolean(res.computed)},
        {"amd_noop", boolean(res.amdUnimplementedNoOp)},
        {"zero_freq_guarded", boolean(res.zeroFreqGuarded)},
        {"legacy_zero_freq_witnessed", boolean(res.legacyZeroFreqUnguardedWitnessed)},
        {"efficiency", number(res.efficiency)},
        {"formatted_output", quote(res.formattedOutput)},
        {"shows_dialog", boolean(res.status.showsDialog)},
        {"dialog_title", quote(res.status.dialogTitle)},
        {"dialog_text", quote(res.status.dialogText)}
    };
    if (res.status.error != 0) {
        return r9EmitEnvelope(out, cmd, 3, res.status.error, res.status.detail, data);
    }
    return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
}

std::string serializeIntelVfTrace(const R84IntelVfSampleTrace &t) {
    return object({
        {"error", number(static_cast<double>(t.error))},
        {"used_adl_path", boolean(t.usedAdlPath)},
        {"avg_vid_mv", number(static_cast<double>(t.avgVidMv))},
        {"avg_current_a", number(static_cast<double>(t.avgCurrentA))},
        {"true_vid_mv", number(static_cast<double>(t.trueVidMv))},
        {"base_freq_mhz", number(static_cast<double>(t.baseFreqMhz))},
        {"vrm_level", number(static_cast<double>(t.vrmLevel))},
        {"vrm_ll_mohm", number(t.vrmLlMohm)},
        {"restored_domain5_cmd", quote(r9HexString(t.restoredDomain5Cmd, 4u))},
        {"domain5_restored_intact", boolean(t.domain5RestoredIntact)},
        {"legacy_domain5_corrupted_witnessed", boolean(t.legacyDomain5RestoreCorruptedWitnessed)},
        {"scaler390_adl_guarded", boolean(t.scaler390AdlGuarded)},
        {"rollback_restored", boolean(t.rollbackRestored)},
        {"sample_count", number(static_cast<double>(t.sampleCount))},
        {"virtual_delay_us", number(static_cast<double>(t.virtualDelayUs))},
        {"feature_count", number(static_cast<double>(t.features14.size()))}
    });
}

int runDbIntelVf(const std::vector<std::string> &args,
                 std::ostream &out,
                 const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> allowedFlags = {
        "--json", "--apply", "--offline", "--avx", "--is-adl", "--pre-adl",
        "--no-ec", "--virtual-clock", "--single-pass"
    };
    const std::vector<std::string> allowedKeys = {
        "--capture", "--dataset", "--policy", "--brand",
        "--vid-mv", "--current-a", "--ac-ll", "--dc-ll",
        "--vrm-type", "--vrm-level", "--logical-threads", "--physical-cores",
        "--p-cores", "--e-cores", "--intel-prefix", "--intel-suffix",
        "--max-mailbox-polls", "--mailbox-poll-delay-us", "--legacy-seed", "--cpu"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("intelvf")}});
    }
    if (opts.hasFlag("--is-adl") && opts.hasFlag("--pre-adl")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --is-adl and --pre-adl",
                              {{"subcommand", quote("intelvf")}});
    }
    if (opts.hasFlag("--offline") && opts.hasFlag("--apply")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --offline and --apply",
                              {{"subcommand", quote("intelvf")}});
    }
    if (opts.hasValue("--capture") && (opts.hasValue("--dataset") || opts.hasFlag("--apply") || opts.hasFlag("--offline"))) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --capture cannot be combined with --dataset, --offline, or --apply",
                              {{"subcommand", quote("intelvf")}});
    }
    if (opts.hasValue("--capture")) {
        return emitBoardPanelCapture(out, cmd, "intelvf",
                                     opts.getString("--capture"),
                                     "r84-intel-vf-sample");
    }

    const bool offlineMode = opts.hasValue("--dataset") || opts.hasFlag("--offline");
    if (!offlineMode) {
        std::string applyErr;
        const int applyRc = r9RequireApplyFlag(opts, "r9-db-query intelvf (live hardware sweep)", applyErr);
        if (applyRc != 0) {
            return r9EmitEnvelope(out, cmd, 2, applyRc, applyErr, {
                {"subcommand", quote("intelvf")},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)},
                {"requires_apply", boolean(true)}
            });
        }
    }

    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite;
    R84IntelVfConfig cfg;
    bool avx = false;
    std::vector<int> dsVids;
    std::vector<int> dsCurrents;

    if (opts.hasValue("--dataset")) {
        Json ds;
        const int dsRc = loadJsonDatasetFile(opts.getString("--dataset"), ds, err);
        if (dsRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, dsRc, err, {
                {"subcommand", quote("intelvf")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        if (ds.has("policy") && ds.at("policy").kind == Json::String) {
            const std::string p = toLowerAscii(ds.at("policy").text);
            if (p == "replay") policy = R84S08S09Policy::FaithfulElfReplay;
            else if (p == "safe") policy = R84S08S09Policy::SafeHardwareWrite;
            else {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL, "Invalid dataset policy: " + p,
                                      {{"subcommand", quote("intelvf")}});
            }
        }
        bool b = false;
        int iv = 0;
        double dv = 0.0;
        if (ds.has("is_adl") && parseJsonBool(ds.at("is_adl"), b)) cfg.isAdl = b;
        if (ds.has("avx") && parseJsonBool(ds.at("avx"), b)) avx = b;
        if (ds.has("brand") && ds.at("brand").kind == Json::String) cfg.brandString = ds.at("brand").text;
        if (ds.has("ac_ll") && parseJsonDouble(ds.at("ac_ll"), dv)) cfg.acLlMohm = dv;
        if (ds.has("dc_ll") && parseJsonDouble(ds.at("dc_ll"), dv)) cfg.dcLlMohm = dv;
        if (ds.has("vrm_type") && parseJsonInt(ds.at("vrm_type"), iv, 0, 8)) cfg.vrmType = iv;
        if (ds.has("vrm_level") && parseJsonInt(ds.at("vrm_level"), iv, 0, 8)) cfg.vrmDirectLevel = iv;
        if (ds.has("logical_threads") && parseJsonInt(ds.at("logical_threads"), iv, 1, 512)) cfg.logicalThreads = iv;
        if (ds.has("physical_cores") && parseJsonInt(ds.at("physical_cores"), iv, 1, 256)) cfg.physicalCores = iv;
        if (ds.has("p_cores") && parseJsonInt(ds.at("p_cores"), iv, 0, 256)) cfg.pCoreCount = iv;
        if (ds.has("e_cores") && parseJsonInt(ds.at("e_cores"), iv, 0, 256)) cfg.eCoreCount = iv;
        if (ds.has("vid_mv")) {
            const Json &v = ds.at("vid_mv");
            if (v.kind == Json::Number && parseJsonInt(v, iv, 0, 3000)) {
                dsVids.push_back(iv);
            } else if (v.kind == Json::Array) {
                for (std::size_t i = 0; i < v.items.size(); ++i) {
                    if (parseJsonInt(v.items[i], iv, 0, 3000)) dsVids.push_back(iv);
                }
            }
        }
        if (ds.has("current_a")) {
            const Json &c = ds.at("current_a");
            if (c.kind == Json::Number && parseJsonInt(c, iv, 0, 1000)) {
                dsCurrents.push_back(iv);
            } else if (c.kind == Json::Array) {
                for (std::size_t i = 0; i < c.items.size(); ++i) {
                    if (parseJsonInt(c.items[i], iv, 0, 1000)) dsCurrents.push_back(iv);
                }
            }
        }
    }

    if (!parsePolicyOption(opts, policy, err, policy)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
    }
    if (opts.hasFlag("--avx")) avx = true;
    if (opts.hasFlag("--is-adl")) cfg.isAdl = true;
    if (opts.hasFlag("--pre-adl")) cfg.isAdl = false;
    if (opts.hasValue("--brand")) cfg.brandString = opts.getString("--brand");

    std::uint64_t uVal = 0;
    std::int64_t iVal = 0;
    double dVal = 0.0;
    bool hasVidOpt = false;
    int vidOpt = 1200;
    bool hasCurrOpt = false;
    int currOpt = 100;
    unsigned cpu = 0u;

    if (opts.hasValue("--vid-mv")) {
        if (!opts.getInt64("--vid-mv", iVal, err, 0, 3000)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        hasVidOpt = true;
        vidOpt = static_cast<int>(iVal);
        dsVids.assign(1u, vidOpt);
    }
    if (opts.hasValue("--current-a")) {
        if (!opts.getInt64("--current-a", iVal, err, 0, 1000)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        hasCurrOpt = true;
        currOpt = static_cast<int>(iVal);
        dsCurrents.assign(1u, currOpt);
    }
    if (opts.hasValue("--ac-ll")) {
        if (!opts.getDouble("--ac-ll", dVal, err, -1000.0, 1000.0)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        cfg.acLlMohm = dVal;
    }
    if (opts.hasValue("--dc-ll")) {
        if (!opts.getDouble("--dc-ll", dVal, err, -1000.0, 1000.0)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        cfg.dcLlMohm = dVal;
    }
    if (opts.hasValue("--vrm-type")) {
        if (!opts.getUInt64("--vrm-type", uVal, err, 8u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        cfg.vrmType = static_cast<int>(uVal);
    }
    if (opts.hasValue("--vrm-level")) {
        if (!opts.getUInt64("--vrm-level", uVal, err, 8u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        cfg.vrmDirectLevel = static_cast<int>(uVal);
    }
    if (opts.hasValue("--logical-threads")) {
        if (!opts.getUInt64("--logical-threads", uVal, err, 512u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        cfg.logicalThreads = static_cast<int>(uVal);
    }
    if (opts.hasValue("--physical-cores")) {
        if (!opts.getUInt64("--physical-cores", uVal, err, 256u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        cfg.physicalCores = static_cast<int>(uVal);
    }
    if (opts.hasValue("--p-cores")) {
        if (!opts.getUInt64("--p-cores", uVal, err, 256u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        cfg.pCoreCount = static_cast<int>(uVal);
    }
    if (opts.hasValue("--e-cores")) {
        if (!opts.getUInt64("--e-cores", uVal, err, 256u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        cfg.eCoreCount = static_cast<int>(uVal);
    }
    if (opts.hasValue("--intel-prefix")) {
        if (!opts.getInt64("--intel-prefix", iVal, err, 1, 99)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        cfg.intelPrefix = static_cast<int>(iVal);
    }
    if (opts.hasValue("--intel-suffix")) {
        if (!opts.getInt64("--intel-suffix", iVal, err, 0, 99)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        cfg.intelSuffix = static_cast<int>(iVal);
    }
    if (opts.hasValue("--max-mailbox-polls")) {
        if (!opts.getUInt64("--max-mailbox-polls", uVal, err, 100000u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        cfg.maxOcMailboxPolls = static_cast<unsigned>(uVal);
    }
    if (opts.hasValue("--mailbox-poll-delay-us")) {
        if (!opts.getUInt64("--mailbox-poll-delay-us", uVal, err, 100000u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        cfg.ocMailboxPollDelayUs = static_cast<std::uint32_t>(uVal);
    }
    if (opts.hasValue("--legacy-seed")) {
        if (!opts.getInt64("--legacy-seed", iVal, err, -10000, 10000)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        cfg.legacyUninitStackSeed = static_cast<int>(iVal);
    }
    if (opts.hasValue("--cpu")) {
        if (!opts.getUInt64("--cpu", uVal, err, 4095u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intelvf")}});
        }
        cpu = static_cast<unsigned>(uVal);
    }

    D12OfflineMockBus offlineBus;
    D12OfflineMockEc offlineEc;
    D12DatasetSampleSource datasetSampler(dsVids, dsCurrents);
    R9CliLazyHardware hw(factory);
    R9LiveTransportBundle bundle;
    std::unique_ptr<VirtualClockBusProxy> virtualProxy;
    std::unique_ptr<D12LiveIntelMsrSampleSource> liveSampler;

    R8LowLevelBus *busPtr = &offlineBus;
    R8EcTransport *ecPtr = opts.hasFlag("--no-ec") ? nullptr : static_cast<R8EcTransport *>(&offlineEc);
    R8SampleSource *samplerPtr = &datasetSampler;
    bool hardwareAccessed = false;
    std::string source = opts.hasValue("--dataset") ? "dataset" : "offline";

    if (!offlineMode) {
        std::string hwErr;
        const int hwRc = hw.acquire(bundle, &hwErr);
        if (hwRc != 0 || !bundle.lowLevel) {
            return r9EmitEnvelope(out, cmd, 3, (hwRc != 0) ? hwRc : -ENODEV,
                                  hwErr.empty() ? "Hardware backend unavailable" : hwErr,
                                  {
                                      {"subcommand", quote("intelvf")},
                                      {"offline", boolean(false)},
                                      {"hardware_accessed", boolean(false)}
                                  });
        }
        std::string cpuVendor;
        const int intelRc = core::r9RequireIntelLiveHost(bundle, &cpuVendor);
        if (intelRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, intelRc,
                                  "Intel-only command refused on non-Intel host (" +
                                      (cpuVendor.empty() ? std::string("unknown") : cpuVendor) + ")",
                                  {
                                      {"subcommand", quote("intelvf")},
                                      {"cpu_vendor", quote(cpuVendor)},
                                      {"offline", boolean(false)},
                                      {"hardware_accessed", boolean(false)}
                                  });
        }
        hardwareAccessed = true;
        source = "live";
        if (opts.hasFlag("--virtual-clock")) {
            virtualProxy.reset(new VirtualClockBusProxy(*bundle.lowLevel));
            busPtr = virtualProxy.get();
        } else {
            busPtr = bundle.lowLevel.get();
        }
        ecPtr = opts.hasFlag("--no-ec") ? nullptr : bundle.ec.get();
        liveSampler.reset(new D12LiveIntelMsrSampleSource(
            *busPtr, cpu, hasVidOpt, vidOpt, hasCurrOpt, currOpt));
        samplerPtr = liveSampler.get();
    }

    R84IntelVfController ctl(*busPtr, ecPtr, *samplerPtr, cfg, policy);

    if (opts.hasFlag("--single-pass")) {
        const R84IntelVfSampleTrace pass = ctl.runSamplePass();
        const Fields data = {
            {"subcommand", quote("intelvf")},
            {"source", quote(source)},
            {"offline", boolean(!hardwareAccessed)},
            {"hardware_accessed", boolean(hardwareAccessed)},
            {"policy", quote(policyName(policy))},
            {"single_pass", boolean(true)},
            {"pass1", serializeIntelVfTrace(pass)}
        };
        if (pass.error != 0) {
            return r9EmitEnvelope(out, cmd, 3, pass.error, r9ErrnoMessage(pass.error), data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    const R84IntelVfPlotResult res = ctl.plotCurve(avx);
    std::vector<std::string> curveItems;
    curveItems.reserve(res.curve.size());
    for (std::size_t i = 0; i < res.curve.size(); ++i) {
        const R84IntelVfPoint &pt = res.curve[i];
        curveItems.push_back(object({
            {"freq_mhz", number(static_cast<double>(pt.freqMhz))},
            {"vid_mv", number(static_cast<double>(pt.vidMv))},
            {"die_sense_mv", number(static_cast<double>(pt.dieSenseMv))}
        }));
    }

    const Fields data = {
        {"subcommand", quote("intelvf")},
        {"source", quote(source)},
        {"offline", boolean(!hardwareAccessed)},
        {"hardware_accessed", boolean(hardwareAccessed)},
        {"policy", quote(policyName(policy))},
        {"window_title", quote(ctl.windowTitle())},
        {"avx", boolean(res.avx)},
        {"total_virtual_delay_us", number(static_cast<double>(res.totalVirtualDelayUs))},
        {"legacy_uninit_stack_acc_witnessed", boolean(res.legacyUninitStackAccWitnessed)},
        {"pass1", serializeIntelVfTrace(res.pass1)},
        {"pass2", serializeIntelVfTrace(res.pass2)},
        {"curve", array(curveItems)},
        {"log_text", quote(res.logText)}
    };
    if (res.status.error != 0) {
        return r9EmitEnvelope(out, cmd, 3, res.status.error, res.status.detail, data);
    }
    return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
}

enum class HedtCliMode {
    Outputs,
    CheckVfs,
    Predict,
    ReadAndSet,
    CheckBios
};

bool parseHedtMode(const std::string &raw, HedtCliMode &out) {
    const std::string s = toLowerAscii(trimAscii(raw));
    if (s == "outputs") { out = HedtCliMode::Outputs; return true; }
    if (s == "check-vfs" || s == "vfs") { out = HedtCliMode::CheckVfs; return true; }
    if (s == "predict" || s == "x2999-predict" || s == "0") { out = HedtCliMode::Predict; return true; }
    if (s == "read-and-set" || s == "x2999-apply" || s == "apply" || s == "1") {
        out = HedtCliMode::ReadAndSet;
        return true;
    }
    if (s == "check-bios" || s == "x2999-check-bios" || s == "2") {
        out = HedtCliMode::CheckBios;
        return true;
    }
    return false;
}

const char *hedtCliModeName(HedtCliMode m) {
    switch (m) {
    case HedtCliMode::Outputs: return "outputs";
    case HedtCliMode::CheckVfs: return "check-vfs";
    case HedtCliMode::Predict: return "predict";
    case HedtCliMode::ReadAndSet: return "read-and-set";
    case HedtCliMode::CheckBios: return "check-bios";
    }
    return "outputs";
}

int runDbHedtQuery(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> allowedFlags = {
        "--json", "--apply", "--list-scalers", "--live-ec"
    };
    const std::vector<std::string> allowedKeys = {
        "--capture", "--dataset", "--policy", "--mode",
        "--mobo", "--cpu-brand", "--logical-cpus",
        "--p0-freq-mhz", "--p1-freq-mhz", "--target-freq-mhz",
        "--cooler-score", "--cores", "--worst-vid-mv", "--avg-vid-mv",
        "--ht", "--scaler-index", "--avx-offset-live",
        "--ecram45", "--expected-bios-recog", "--core-vids"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("hedt-query")}});
    }
    if (opts.hasFlag("--list-scalers")) {
        const std::vector<const char *> &items = core::r84HedtScalerItems();
        std::vector<std::string> jsonItems;
        jsonItems.reserve(items.size());
        for (std::size_t i = 0; i < items.size(); ++i) {
            jsonItems.push_back(object({
                {"index", number(static_cast<double>(i))},
                {"name", quote(items[i])}
            }));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), {
            {"subcommand", quote("hedt-query")},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"scalers", array(jsonItems)}
        });
    }
    if (opts.hasValue("--capture") && (opts.hasValue("--dataset") || opts.hasFlag("--apply") || opts.hasFlag("--live-ec"))) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --capture cannot be combined with --dataset, --apply, or --live-ec",
                              {{"subcommand", quote("hedt-query")}});
    }
    if (opts.hasValue("--capture")) {
        return emitBoardPanelCapture(out, cmd, "hedt-query",
                                     opts.getString("--capture"),
                                     "r84-hedt-query");
    }

    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite;
    HedtCliMode mode = HedtCliMode::Outputs;
    R84HedtQueryInputs inputs;
    R84HedtX2999Context ctx;
    ctx.coreVidsMv = {1120, 1135, 1110};
    bool hasExplicitEcRam45 = false;
    D12HedtCsvSource csvSource;
    std::string source = "cli";

    if (opts.hasValue("--dataset")) {
        std::string raw;
        const int readRc = r9ReadCaptureFileText(
            opts.getString("--dataset"), raw, err, kR9MaxCaptureFileBytes);
        if (readRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, readRc, err, {
                {"subcommand", quote("hedt-query")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        source = "dataset";
        const std::string trimmed = trimAscii(raw);
        if (!trimmed.empty() && trimmed[0] == '{') {
            Json ds;
            try {
                core::capture_json::Parser parser(raw, kR9MaxCaptureFileBytes, kMaxDatasetJsonNodes);
                ds = parser.parse();
            } catch (const std::invalid_argument &e) {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL,
                                      std::string("Invalid HEDT JSON dataset: ") + e.what(),
                                      {{"subcommand", quote("hedt-query")}});
            }
            if (ds.kind != Json::Object) {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL,
                                      "HEDT dataset root must be a JSON object",
                                      {{"subcommand", quote("hedt-query")}});
            }
            if (ds.has("policy") && ds.at("policy").kind == Json::String) {
                const std::string p = toLowerAscii(ds.at("policy").text);
                if (p == "replay") policy = R84S08S09Policy::FaithfulElfReplay;
                else if (p == "safe") policy = R84S08S09Policy::SafeHardwareWrite;
                else {
                    return r9EmitEnvelope(out, cmd, 3, -EINVAL, "Invalid dataset policy: " + p,
                                          {{"subcommand", quote("hedt-query")}});
                }
            }
            if (ds.has("mode")) {
                const Json &mv = ds.at("mode");
                if ((mv.kind != Json::String && mv.kind != Json::Number) || !parseHedtMode(mv.text, mode)) {
                    return r9EmitEnvelope(out, cmd, 3, -EINVAL, "Invalid dataset mode",
                                          {{"subcommand", quote("hedt-query")}});
                }
            }
            if (ds.has("mobo") && ds.at("mobo").kind == Json::String) ctx.moboName = ds.at("mobo").text;
            if (ds.has("cpu_brand") && ds.at("cpu_brand").kind == Json::String) ctx.cpuBrand = ds.at("cpu_brand").text;
            int iv = 0;
            bool bv = false;
            if (ds.has("logical_cpus") && parseJsonInt(ds.at("logical_cpus"), iv, 1, 512)) ctx.logicalCpus = iv;
            if (ds.has("p0_freq_mhz") && parseJsonInt(ds.at("p0_freq_mhz"), iv, 100, 10000)) inputs.p0FreqMhz = iv;
            if (ds.has("p1_freq_mhz") && parseJsonInt(ds.at("p1_freq_mhz"), iv, 100, 10000)) inputs.p1FreqMhz = iv;
            if (ds.has("target_freq_mhz") && parseJsonInt(ds.at("target_freq_mhz"), iv, 100, 10000)) inputs.targetFreqMhz = iv;
            if (ds.has("cooler_score") && parseJsonInt(ds.at("cooler_score"), iv, 0, 2000)) inputs.coolerScore = iv;
            if (ds.has("cores") && parseJsonInt(ds.at("cores"), iv, 1, 128)) {
                inputs.numberCores = iv;
                ctx.coreCount = iv;
            }
            if (ds.has("worst_vid_mv") && parseJsonInt(ds.at("worst_vid_mv"), iv, 0, 3000)) inputs.worstCoreVidMv = iv;
            if (ds.has("avg_vid_mv") && parseJsonInt(ds.at("avg_vid_mv"), iv, 0, 3000)) inputs.avgCoreVidMv = iv;
            if (ds.has("ht") && parseJsonBool(ds.at("ht"), bv)) inputs.htEnabled = bv ? 1 : 0;
            if (ds.has("scaler_index") && parseJsonInt(ds.at("scaler_index"), iv, 0, 20)) inputs.scalerIndex = iv;
            if (ds.has("avx_offset_live") && parseJsonInt(ds.at("avx_offset_live"), iv, 0, 31)) ctx.avxOffsetLive = iv;
            if (ds.has("ecram45") && parseJsonInt(ds.at("ecram45"), iv, 0, 255)) {
                ctx.ecRam45Actual = static_cast<std::uint8_t>(iv);
                hasExplicitEcRam45 = true;
            }
            if (ds.has("expected_bios_recog") && parseJsonInt(ds.at("expected_bios_recog"), iv, 0, 255)) {
                ctx.expectedBiosRecog = static_cast<std::uint8_t>(iv);
            }
            if (ds.has("core_vids_mv") && ds.at("core_vids_mv").kind == Json::Array) {
                ctx.coreVidsMv.clear();
                const Json &arr = ds.at("core_vids_mv");
                for (std::size_t i = 0; i < arr.items.size(); ++i) {
                    if (parseJsonInt(arr.items[i], iv, 0, 3000)) ctx.coreVidsMv.push_back(iv);
                }
            }
            if (ds.has("matrices")) {
                const Json &mats = ds.at("matrices");
                if (mats.kind != Json::Object) {
                    return r9EmitEnvelope(out, cmd, 3, -EINVAL,
                                          "Dataset 'matrices' must be a JSON object mapping CSV path -> 2D matrix",
                                          {{"subcommand", quote("hedt-query")}});
                }
                for (std::map<std::string, Json>::const_iterator it = mats.members.begin();
                     it != mats.members.end(); ++it) {
                    std::vector<std::vector<double>> parsed;
                    if (!parseJsonMatrix(it->second, parsed, err)) {
                        return r9EmitEnvelope(out, cmd, 3, -EINVAL,
                                              "Matrix '" + it->first + "': " + err,
                                              {{"subcommand", quote("hedt-query")}});
                    }
                    csvSource.setMatrix(it->first, parsed);
                }
            }
        } else {
            std::vector<std::vector<double>> mat;
            if (!parseCsvMatrixText(raw, mat, err)) {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
            }
            csvSource.setMatrix("HEDT_EQ/V.csv", mat);
        }
    }

    if (!parsePolicyOption(opts, policy, err, policy)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
    }
    if (opts.hasValue("--mode")) {
        if (!parseHedtMode(opts.getString("--mode"), mode)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid --mode value (expected outputs|check-vfs|predict|read-and-set|check-bios): " +
                                      opts.getString("--mode"),
                                  {{"subcommand", quote("hedt-query")}});
        }
    }
    if (opts.hasValue("--mobo")) ctx.moboName = opts.getString("--mobo");
    if (opts.hasValue("--cpu-brand")) ctx.cpuBrand = opts.getString("--cpu-brand");

    std::int64_t iVal = 0;
    std::uint64_t uVal = 0;
    bool bVal = false;
    if (opts.hasValue("--logical-cpus")) {
        if (!opts.getInt64("--logical-cpus", iVal, err, 1, 512)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
        }
        ctx.logicalCpus = static_cast<int>(iVal);
    }
    if (opts.hasValue("--p0-freq-mhz")) {
        if (!opts.getInt64("--p0-freq-mhz", iVal, err, 100, 10000)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
        }
        inputs.p0FreqMhz = static_cast<int>(iVal);
    }
    if (opts.hasValue("--p1-freq-mhz")) {
        if (!opts.getInt64("--p1-freq-mhz", iVal, err, 100, 10000)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
        }
        inputs.p1FreqMhz = static_cast<int>(iVal);
    }
    if (opts.hasValue("--target-freq-mhz")) {
        if (!opts.getInt64("--target-freq-mhz", iVal, err, 100, 10000)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
        }
        inputs.targetFreqMhz = static_cast<int>(iVal);
    }
    if (opts.hasValue("--cooler-score")) {
        if (!opts.getInt64("--cooler-score", iVal, err, 0, 2000)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
        }
        inputs.coolerScore = static_cast<int>(iVal);
    }
    if (opts.hasValue("--cores")) {
        if (!opts.getInt64("--cores", iVal, err, 1, 128)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
        }
        inputs.numberCores = static_cast<int>(iVal);
        ctx.coreCount = static_cast<int>(iVal);
    }
    if (opts.hasValue("--worst-vid-mv")) {
        if (!opts.getInt64("--worst-vid-mv", iVal, err, 0, 3000)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
        }
        inputs.worstCoreVidMv = static_cast<int>(iVal);
    }
    if (opts.hasValue("--avg-vid-mv")) {
        if (!opts.getInt64("--avg-vid-mv", iVal, err, 0, 3000)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
        }
        inputs.avgCoreVidMv = static_cast<int>(iVal);
    }
    if (opts.hasValue("--ht")) {
        if (!opts.getBool("--ht", bVal, err)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
        }
        inputs.htEnabled = bVal ? 1 : 0;
    }
    if (opts.hasValue("--scaler-index")) {
        if (!opts.getInt64("--scaler-index", iVal, err, 0, 20)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
        }
        inputs.scalerIndex = static_cast<int>(iVal);
    }
    if (opts.hasValue("--avx-offset-live")) {
        if (!opts.getInt64("--avx-offset-live", iVal, err, 0, 31)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
        }
        ctx.avxOffsetLive = static_cast<int>(iVal);
    }
    if (opts.hasValue("--ecram45")) {
        if (!opts.getUInt64("--ecram45", uVal, err, 255u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
        }
        ctx.ecRam45Actual = static_cast<std::uint8_t>(uVal);
        hasExplicitEcRam45 = true;
    }
    if (opts.hasValue("--expected-bios-recog")) {
        if (!opts.getUInt64("--expected-bios-recog", uVal, err, 255u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
        }
        ctx.expectedBiosRecog = static_cast<std::uint8_t>(uVal);
    }
    if (opts.hasValue("--core-vids")) {
        if (!parseCommaIntList(opts.getString("--core-vids"), ctx.coreVidsMv, 0, 3000, err)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("hedt-query")}});
        }
    }

    // Enforce explicit --apply BEFORE touching HardwareBackend factory on write mode!
    if (mode == HedtCliMode::ReadAndSet) {
        std::string applyErr;
        const int applyRc = r9RequireApplyFlag(
            opts, "r9-db-query hedt-query --mode read-and-set", applyErr);
        if (applyRc != 0) {
            return r9EmitEnvelope(out, cmd, 2, applyRc, applyErr, {
                {"subcommand", quote("hedt-query")},
                {"mode", quote("read-and-set")},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)},
                {"requires_apply", boolean(true)}
            });
        }
    }

    const R84CpuScalerInfo scalerInfo = core::r84GetScalerHedt(ctx.cpuBrand, ctx.logicalCpus);

    if (mode == HedtCliMode::Outputs) {
        const R84HedtQueryController ctl(csvSource, nullptr, policy);
        const R84HedtOutputsResult res = ctl.getOutputs(inputs, ctx.moboName);
        const Fields data = {
            {"subcommand", quote("hedt-query")},
            {"mode", quote(hedtCliModeName(mode))},
            {"source", quote(source)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"policy", quote(policyName(policy))},
            {"mobo", quote(ctx.moboName)},
            {"scaler_matched", boolean(scalerInfo.matchedKnownSku)},
            {"scaler_base_mhz", number(static_cast<double>(scalerInfo.baseMhz))},
            {"scaler_turbo_mhz", number(static_cast<double>(scalerInfo.turboMhz))},
            {"cooler_board_class", number(static_cast<double>(res.coolerBoardClass))},
            {"cooler_csv_requested", quote(res.coolerCsvRequested)},
            {"legacy_missing_hedt_eq_prefix_witnessed", boolean(res.legacyMissingHedtEqPrefixWitnessed)},
            {"max_non_avx_mhz", number(static_cast<double>(res.maxNonAvxMhz))},
            {"max_avx_mhz", number(static_cast<double>(res.maxAvxMhz))},
            {"target_voltage_mv", number(static_cast<double>(res.targetVoltageMv))},
            {"formatted_output", quote(res.formattedOutput)}
        };
        if (res.status.error != 0) {
            return r9EmitEnvelope(out, cmd, 3, res.status.error, res.status.detail, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (mode == HedtCliMode::CheckVfs) {
        const R84HedtQueryController ctl(csvSource, nullptr, policy);
        const R84HedtVfCurveResult res = ctl.checkVfs(inputs, ctx.moboName);
        std::vector<std::string> pts;
        pts.reserve(res.vfPoints.size());
        for (std::size_t i = 0; i < res.vfPoints.size(); ++i) {
            pts.push_back(object({
                {"freq_mhz", number(static_cast<double>(res.vfPoints[i].first))},
                {"voltage_mv", number(static_cast<double>(res.vfPoints[i].second))}
            }));
        }
        const Fields data = {
            {"subcommand", quote("hedt-query")},
            {"mode", quote(hedtCliModeName(mode))},
            {"source", quote(source)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"policy", quote(policyName(policy))},
            {"mobo", quote(ctx.moboName)},
            {"cooler_csv_requested", quote(res.coolerCsvRequested)},
            {"cooler_score", number(static_cast<double>(res.coolerScore))},
            {"vf_points", array(pts)},
            {"formatted_output", quote(res.formattedOutput)}
        };
        if (res.status.error != 0) {
            return r9EmitEnvelope(out, cmd, 3, res.status.error, res.status.detail, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    // X2999 modes: Predict (0), ReadAndSet (1), CheckBios (2)
    R9CliLazyHardware hw(factory);
    R9LiveTransportBundle bundle;
    R8LowLevelBus *busPtr = nullptr;
    bool hardwareAccessed = false;

    if (mode == HedtCliMode::ReadAndSet) {
        std::string hwErr;
        const int hwRc = hw.acquire(bundle, &hwErr);
        if (hwRc != 0 || !bundle.lowLevel) {
            return r9EmitEnvelope(out, cmd, 3, (hwRc != 0) ? hwRc : -ENODEV,
                                  hwErr.empty() ? "Hardware backend unavailable" : hwErr,
                                  {
                                      {"subcommand", quote("hedt-query")},
                                      {"mode", quote("read-and-set")},
                                      {"offline", boolean(false)},
                                      {"hardware_accessed", boolean(false)}
                                  });
        }
        std::string cpuVendor;
        const int intelRc = core::r9RequireIntelLiveHost(bundle, &cpuVendor);
        if (intelRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, intelRc,
                                  "Intel-only command refused on non-Intel host (" +
                                      (cpuVendor.empty() ? std::string("unknown") : cpuVendor) + ")",
                                  {
                                      {"subcommand", quote("hedt-query")},
                                      {"mode", quote("read-and-set")},
                                      {"cpu_vendor", quote(cpuVendor)},
                                      {"offline", boolean(false)},
                                      {"hardware_accessed", boolean(false)}
                                  });
        }
        busPtr = bundle.lowLevel.get();
        hardwareAccessed = true;
    } else if (mode == HedtCliMode::CheckBios) {
        if (opts.hasFlag("--live-ec")) {
            std::string hwErr;
            const int hwRc = hw.acquire(bundle, &hwErr);
            if (hwRc != 0 || !bundle.ec) {
                return r9EmitEnvelope(out, cmd, 3, (hwRc != 0) ? hwRc : -ENODEV,
                                      hwErr.empty() ? "Hardware EC transport unavailable" : hwErr,
                                      {
                                          {"subcommand", quote("hedt-query")},
                                          {"mode", quote("check-bios")},
                                          {"offline", boolean(false)},
                                          {"hardware_accessed", boolean(false)}
                                      });
            }
            std::string cpuVendor;
            const int intelRc = core::r9RequireIntelLiveHost(bundle, &cpuVendor);
            if (intelRc != 0) {
                return r9EmitEnvelope(out, cmd, 3, intelRc,
                                      "Intel-only command refused on non-Intel host (" +
                                          (cpuVendor.empty() ? std::string("unknown") : cpuVendor) + ")",
                                      {
                                          {"subcommand", quote("hedt-query")},
                                          {"mode", quote("check-bios")},
                                          {"cpu_vendor", quote(cpuVendor)},
                                          {"offline", boolean(false)},
                                          {"hardware_accessed", boolean(false)}
                                      });
            }
            hardwareAccessed = true;
            std::uint8_t liveByte = 0u;
            const int ecRc = bundle.ec->readEcRamByte(1u, 0x45u, liveByte);
            if (ecRc != 0) {
                return r9EmitEnvelope(out, cmd, 3, ecRc,
                                      "Failed to read live ECRAM bank 1 offset 0x45: " + r9ErrnoMessage(ecRc),
                                      {
                                          {"subcommand", quote("hedt-query")},
                                          {"mode", quote("check-bios")},
                                          {"offline", boolean(false)},
                                          {"hardware_accessed", boolean(true)}
                                      });
            }
            ctx.ecRam45Actual = liveByte;
            hasExplicitEcRam45 = true;
        } else if (!hasExplicitEcRam45) {
            ctx.ecRam45Actual = core::r84HedtExpectedBiosRecog(ctx.cpuBrand, ctx.logicalCpus);
        }
    }

    R84HedtQueryController ctl(csvSource, busPtr, policy);
    const R84HedtX2999Mode xMode =
        (mode == HedtCliMode::Predict)
            ? R84HedtX2999Mode::Predict
            : (mode == HedtCliMode::ReadAndSet ? R84HedtX2999Mode::ReadAndSet
                                               : R84HedtX2999Mode::CheckBios);
    const bool armed = (mode == HedtCliMode::ReadAndSet) && opts.hasFlag("--apply");
    const R84HedtX2999Result res = ctl.runX2999(xMode, inputs, ctx, armed);

    std::string vidCsvText;
    const auto vidIt = csvSource.writtenFiles().find("vid.csv");
    if (vidIt != csvSource.writtenFiles().end()) {
        vidCsvText = vidIt->second;
    }

    const Fields data = {
        {"subcommand", quote("hedt-query")},
        {"mode", quote(hedtCliModeName(mode))},
        {"source", quote(hardwareAccessed ? "live" : source)},
        {"offline", boolean(!hardwareAccessed)},
        {"hardware_accessed", boolean(hardwareAccessed)},
        {"policy", quote(policyName(policy))},
        {"mobo", quote(ctx.moboName)},
        {"sp_score", number(static_cast<double>(res.spScore))},
        {"cooler_score", number(static_cast<double>(res.coolerScore))},
        {"predicted_all_core_mhz", number(static_cast<double>(res.predictedAllCoreMhz))},
        {"predicted_avx_mhz", number(static_cast<double>(res.predictedAvxMhz))},
        {"predicted_avx_offset", number(static_cast<double>(res.predictedAvxOffset))},
        {"ratio_2c", number(static_cast<double>(res.ratio2Core))},
        {"ratio_4c", number(static_cast<double>(res.ratio4Core))},
        {"ratio_8c", number(static_cast<double>(res.ratio8Core))},
        {"ratio_allcore", number(static_cast<double>(res.ratioAllCore))},
        {"vid_csv_written", boolean(res.vidCsvWritten)},
        {"vid_csv_content", quote(vidCsvText)},
        {"write_blocked_by_safe_guard", boolean(res.writeBlockedBySafeGuard)},
        {"hw_writes_performed", number(static_cast<double>(res.hwWritesPerformed))},
        {"wrote_msr_1ad", boolean(res.wroteMsr1Ad)},
        {"wrote_msr_1ae", boolean(res.wroteMsr1Ae)},
        {"bios_ecram45_actual", quote(r9HexString(ctx.ecRam45Actual, 1u))},
        {"bios_ecram45_match", boolean(res.biosEcRam45Match)},
        {"output_display", quote(res.outputDisplay)},
        {"bios_audit_display", quote(res.biosAuditDisplay)}
    };
    if (res.status.error != 0) {
        return r9EmitEnvelope(out, cmd, 3, res.status.error, res.status.detail, data);
    }
    return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
}

std::string serializeFreqVoltCurve(const std::vector<std::pair<int, int>> &pts) {
    std::vector<std::string> items;
    items.reserve(pts.size());
    for (std::size_t i = 0; i < pts.size(); ++i) {
        items.push_back(object({
            {"freq_mhz", number(static_cast<double>(pts[i].first))},
            {"voltage_mv", number(static_cast<double>(pts[i].second))}
        }));
    }
    return array(items);
}

int runDbIntelClient(const std::vector<std::string> &args,
                     std::ostream &out,
                     const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> allowedFlags = {
        "--json", "--apply", "--offline", "--plot", "--plot-only",
        "--is-amd", "--virtual-clock"
    };
    const std::vector<std::string> allowedKeys = {
        "--capture", "--dataset", "--policy", "--brand",
        "--vid-mv", "--cooler-score", "--loadline",
        "--sample-count", "--base-freq-mhz", "--p-cores",
        "--logical-threads", "--cpu"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intel-client")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("intel-client")}});
    }
    if (opts.hasFlag("--offline") && opts.hasFlag("--apply")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --offline and --apply",
                              {{"subcommand", quote("intel-client")}});
    }
    if (opts.hasValue("--capture") &&
        (opts.hasValue("--dataset") || opts.hasFlag("--apply") || opts.hasFlag("--offline"))) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --capture cannot be combined with --dataset, --offline, or --apply",
                              {{"subcommand", quote("intel-client")}});
    }
    if (opts.hasValue("--capture")) {
        return emitBoardPanelCapture(out, cmd, "intel-client",
                                     opts.getString("--capture"),
                                     "r84-intel-client");
    }

    const bool plotOnly = opts.hasFlag("--plot-only");
    const bool offlineMode = plotOnly || opts.hasValue("--dataset") || opts.hasFlag("--offline");
    if (!offlineMode) {
        std::string applyErr;
        const int applyRc = r9RequireApplyFlag(
            opts, "r9-db-query intel-client (live hardware sweep)", applyErr);
        if (applyRc != 0) {
            return r9EmitEnvelope(out, cmd, 2, applyRc, applyErr, {
                {"subcommand", quote("intel-client")},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)},
                {"requires_apply", boolean(true)}
            });
        }
    }

    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite;
    R84IntelClientConfig cfg;
    bool includePlot = opts.hasFlag("--plot");
    std::vector<int> dsVids;
    std::map<std::size_t, std::vector<std::vector<double>>> customMatrices;

    if (opts.hasValue("--dataset")) {
        Json ds;
        const int dsRc = loadJsonDatasetFile(opts.getString("--dataset"), ds, err);
        if (dsRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, dsRc, err, {
                {"subcommand", quote("intel-client")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        if (ds.has("policy") && ds.at("policy").kind == Json::String) {
            const std::string p = toLowerAscii(ds.at("policy").text);
            if (p == "replay") policy = R84S08S09Policy::FaithfulElfReplay;
            else if (p == "safe") policy = R84S08S09Policy::SafeHardwareWrite;
            else {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL, "Invalid dataset policy: " + p,
                                      {{"subcommand", quote("intel-client")}});
            }
        }
        bool bv = false;
        int iv = 0;
        unsigned uv = 0;
        double dv = 0.0;
        if (ds.has("is_amd") && parseJsonBool(ds.at("is_amd"), bv)) cfg.isAmd = bv;
        if (ds.has("is_adl") && parseJsonBool(ds.at("is_adl"), bv)) cfg.isAdl = bv;
        if (ds.has("is_rkl") && parseJsonBool(ds.at("is_rkl"), bv)) cfg.isRkl = bv;
        if (ds.has("plot") && parseJsonBool(ds.at("plot"), bv)) includePlot = includePlot || bv;
        if (ds.has("brand") && ds.at("brand").kind == Json::String) cfg.brandString = ds.at("brand").text;
        if (ds.has("base_freq_mhz") && parseJsonInt(ds.at("base_freq_mhz"), iv, 100, 10000)) cfg.baseFreqMhz = iv;
        if (ds.has("p_cores") && parseJsonInt(ds.at("p_cores"), iv, 1, 128)) cfg.pCoreCount = iv;
        if (ds.has("logical_threads") && parseJsonInt(ds.at("logical_threads"), iv, 1, 512)) cfg.logicalThreads = iv;
        if (ds.has("cooler_score") && parseJsonDouble(ds.at("cooler_score"), dv)) cfg.coolerScore = dv;
        if (ds.has("loadline") && parseJsonDouble(ds.at("loadline"), dv)) cfg.loadline = dv;
        if (ds.has("sample_count") && parseJsonUInt(ds.at("sample_count"), uv, 500u)) cfg.sampleCount = uv;
        if (ds.has("vid_samples") && ds.at("vid_samples").kind == Json::Array) {
            const Json &arr = ds.at("vid_samples");
            for (std::size_t i = 0; i < arr.items.size(); ++i) {
                if (parseJsonInt(arr.items[i], iv, 0, 3000)) dsVids.push_back(iv);
            }
        } else if (ds.has("vid_mv") && parseJsonInt(ds.at("vid_mv"), iv, 0, 3000)) {
            dsVids.push_back(iv);
        }
        if (ds.has("matrices") && ds.at("matrices").kind == Json::Object) {
            const Json &mats = ds.at("matrices");
            for (std::map<std::string, Json>::const_iterator it = mats.members.begin();
                 it != mats.members.end(); ++it) {
                std::uint64_t idx = 0;
                if (!R9CliOptions::parseUInt64(it->first, idx, R84IntelClientController::kMatrixCount - 1u)) {
                    return r9EmitEnvelope(out, cmd, 3, -EINVAL,
                                          "Invalid matrix index in dataset: " + it->first,
                                          {{"subcommand", quote("intel-client")}});
                }
                std::vector<std::vector<double>> parsed;
                if (!parseJsonMatrix(it->second, parsed, err)) {
                    return r9EmitEnvelope(out, cmd, 3, -EINVAL, err,
                                          {{"subcommand", quote("intel-client")}});
                }
                customMatrices[static_cast<std::size_t>(idx)] = std::move(parsed);
            }
        }
    }

    if (!parsePolicyOption(opts, policy, err, policy)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intel-client")}});
    }
    if (opts.hasFlag("--is-amd")) cfg.isAmd = true;
    if (opts.hasValue("--brand")) cfg.brandString = opts.getString("--brand");

    std::uint64_t uVal = 0;
    std::int64_t iVal = 0;
    double dVal = 0.0;
    bool hasVidOpt = false;
    int vidOpt = 1220;
    unsigned cpu = 0u;

    if (opts.hasValue("--vid-mv")) {
        if (!opts.getInt64("--vid-mv", iVal, err, 0, 3000)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intel-client")}});
        }
        hasVidOpt = true;
        vidOpt = static_cast<int>(iVal);
        dsVids.assign(1u, vidOpt);
    }
    if (opts.hasValue("--cooler-score")) {
        if (!opts.getDouble("--cooler-score", dVal, err, -100000.0, 100000.0)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intel-client")}});
        }
        cfg.coolerScore = dVal;
    }
    if (opts.hasValue("--loadline")) {
        if (!opts.getDouble("--loadline", dVal, err, -1000.0, 1000.0)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intel-client")}});
        }
        cfg.loadline = dVal;
    }
    if (opts.hasValue("--sample-count")) {
        if (!opts.getUInt64("--sample-count", uVal, err, 500u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intel-client")}});
        }
        cfg.sampleCount = static_cast<unsigned>(uVal);
    }
    if (opts.hasValue("--base-freq-mhz")) {
        if (!opts.getInt64("--base-freq-mhz", iVal, err, 100, 10000)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intel-client")}});
        }
        cfg.baseFreqMhz = static_cast<int>(iVal);
    }
    if (opts.hasValue("--p-cores")) {
        if (!opts.getInt64("--p-cores", iVal, err, 1, 128)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intel-client")}});
        }
        cfg.pCoreCount = static_cast<int>(iVal);
    }
    if (opts.hasValue("--logical-threads")) {
        if (!opts.getInt64("--logical-threads", iVal, err, 1, 512)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intel-client")}});
        }
        cfg.logicalThreads = static_cast<int>(iVal);
    }
    if (opts.hasValue("--cpu")) {
        if (!opts.getUInt64("--cpu", uVal, err, 4095u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("intel-client")}});
        }
        cpu = static_cast<unsigned>(uVal);
    }

    D12OfflineMockBus offlineBus;
    D12DatasetSampleSource datasetSampler(dsVids, std::vector<int>(1u, 80));
    R9CliLazyHardware hw(factory);
    R9LiveTransportBundle bundle;
    std::unique_ptr<VirtualClockBusProxy> virtualProxy;
    std::unique_ptr<D12LiveIntelMsrSampleSource> liveSampler;

    R8LowLevelBus *busPtr = &offlineBus;
    R8SampleSource *samplerPtr = &datasetSampler;
    bool hardwareAccessed = false;
    std::string source = opts.hasValue("--dataset") ? "dataset" : "offline";

    if (!offlineMode) {
        std::string hwErr;
        const int hwRc = hw.acquire(bundle, &hwErr);
        if (hwRc != 0 || !bundle.lowLevel) {
            return r9EmitEnvelope(out, cmd, 3, (hwRc != 0) ? hwRc : -ENODEV,
                                  hwErr.empty() ? "Hardware backend unavailable" : hwErr,
                                  {
                                      {"subcommand", quote("intel-client")},
                                      {"offline", boolean(false)},
                                      {"hardware_accessed", boolean(false)}
                                  });
        }
        if (!cfg.isAmd) {
            std::string cpuVendor;
            const int intelRc = core::r9RequireIntelLiveHost(bundle, &cpuVendor);
            if (intelRc != 0) {
                return r9EmitEnvelope(out, cmd, 3, intelRc,
                                      "Intel-only command refused on non-Intel host (" +
                                          (cpuVendor.empty() ? std::string("unknown") : cpuVendor) + ")",
                                      {
                                          {"subcommand", quote("intel-client")},
                                          {"cpu_vendor", quote(cpuVendor)},
                                          {"amd_rejected", boolean(true)},
                                          {"offline", boolean(false)},
                                          {"hardware_accessed", boolean(false)}
                                      });
            }
        }
        hardwareAccessed = true;
        source = "live";
        if (opts.hasFlag("--virtual-clock")) {
            virtualProxy.reset(new VirtualClockBusProxy(*bundle.lowLevel));
            busPtr = virtualProxy.get();
        } else {
            busPtr = bundle.lowLevel.get();
        }
        liveSampler.reset(new D12LiveIntelMsrSampleSource(
            *busPtr, cpu, hasVidOpt, vidOpt, true, 80));
        samplerPtr = liveSampler.get();
    }

    R84IntelClientController ctl(*busPtr, *samplerPtr, cfg, policy);
    for (std::map<std::size_t, std::vector<std::vector<double>>>::const_iterator it = customMatrices.begin();
         it != customMatrices.end(); ++it) {
        const int mRc = ctl.setMatrix(it->first, it->second);
        if (mRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, mRc, "Invalid matrix dimensions in dataset",
                                  {{"subcommand", quote("intel-client")}});
        }
    }

    if (plotOnly) {
        const R84IntelClientPlotResult p = ctl.requestPlot();
        std::vector<std::string> labelItems;
        labelItems.reserve(p.labels.size());
        for (std::size_t i = 0; i < p.labels.size(); ++i) labelItems.push_back(quote(p.labels[i]));
        const Fields data = {
            {"subcommand", quote("intel-client")},
            {"source", quote(source)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"policy", quote(policyName(policy))},
            {"plot_only", boolean(true)},
            {"run_get_first_triggered", boolean(p.runGetFirstTriggered)},
            {"dialog_title", quote(p.status.dialogTitle)},
            {"dialog_text", quote(p.status.dialogText)},
            {"labels", array(labelItems)}
        };
        if (p.status.error != 0) {
            return r9EmitEnvelope(out, cmd, 3, p.status.error, p.status.detail, data);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    const R84IntelClientGetResult g = ctl.runGet();
    Fields data = {
        {"subcommand", quote("intel-client")},
        {"source", quote(source)},
        {"offline", boolean(!hardwareAccessed)},
        {"hardware_accessed", boolean(hardwareAccessed)},
        {"policy", quote(policyName(policy))},
        {"window_title", quote(ctl.windowTitle())},
        {"matrix_count", number(static_cast<double>(ctl.matrixCount()))},
        {"amd_rejected", boolean(g.amdRejected)},
        {"rollback_restored", boolean(g.rollbackRestored)},
        {"sample_count", number(static_cast<double>(ctl.vidSamples().size()))},
        {"mean_non_avx_mv", number(g.mean.nonAvxMean)},
        {"mean_avx_mv", number(g.mean.avxMean)},
        {"empty_mean_guarded", boolean(g.mean.emptyMeanGuarded)},
        {"legacy_empty_mean_nan_witnessed", boolean(g.mean.legacyEmptyMeanNanWitnessed)},
        {"freq_3core_mhz", number(static_cast<double>(g.freq3CoreMhz))},
        {"freq_5core_mhz", number(static_cast<double>(g.freq5CoreMhz))},
        {"freq_8core_mhz", number(static_cast<double>(g.freq8CoreMhz))},
        {"max_non_avx_mhz", number(static_cast<double>(g.maxNonAvxMhz))},
        {"max_avx_mhz", number(static_cast<double>(g.maxAvxMhz))},
        {"max_cache_mhz", number(static_cast<double>(g.maxCacheMhz))},
        {"aclo", number(static_cast<double>(g.aclo))},
        {"virtual_delay_us", number(static_cast<double>(g.virtualDelayUs))},
        {"curve_non_avx", serializeFreqVoltCurve(g.curveNonAvx)},
        {"curve_avx", serializeFreqVoltCurve(g.curveAvx)},
        {"curve_cache", serializeFreqVoltCurve(g.curveCache)},
        {"formatted_summary", quote(g.formattedSummary)}
    };

    if (g.status.error != 0) {
        return r9EmitEnvelope(out, cmd, 3, g.status.error, g.status.detail, data);
    }

    if (includePlot) {
        const R84IntelClientPlotResult p = ctl.requestPlot();
        std::vector<std::string> labelItems;
        labelItems.reserve(p.labels.size());
        for (std::size_t i = 0; i < p.labels.size(); ++i) labelItems.push_back(quote(p.labels[i]));
        data.push_back(std::make_pair("plot", object({
            {"error", number(static_cast<double>(p.status.error))},
            {"run_get_first_triggered", boolean(p.runGetFirstTriggered)},
            {"curve_count", number(static_cast<double>(p.curves.size()))},
            {"labels", array(labelItems)}
        })));
    }

    return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
}

int runDbQueryCommand(const std::vector<std::string> &args,
                      std::ostream &out,
                      const BackendFactory &factory) {
    if (args.size() < 2u) {
        return r9EmitEnvelope(
            out, args[0], 2, -EINVAL,
            "Missing subcommand for r9-db-query (expected: diesense, eff-eval, intelvf, hedt-query, intel-client)",
            {});
    }
    const std::string &sub = args[1];
    if (sub == "diesense") return runDbDieSense(args, out, factory);
    if (sub == "eff-eval") return runDbEffEval(args, out);
    if (sub == "intelvf") return runDbIntelVf(args, out, factory);
    if (sub == "hedt-query") return runDbHedtQuery(args, out, factory);
    if (sub == "intel-client") return runDbIntelClient(args, out, factory);

    return r9EmitEnvelope(
        out, args[0], 2, -EINVAL,
        "Unknown r9-db-query subcommand '" + sub +
            "' (expected: diesense, eff-eval, intelvf, hedt-query, intel-client)",
        {{"subcommand", quote(sub)}});
}

// ---------------------------------------------------------------------------
// Command 2: r9-bt-remote (ReadOnly, zero libbluetooth.so.3 linkage)
// Subcommands: status, encode, decode, session
// ---------------------------------------------------------------------------

const char *btOpcodeName(std::uint16_t opcode) {
    switch (opcode) {
    case 0u: return "processor_cores";
    case 1u: return "core_utilization";
    case 2u: return "core_monitor";
    case 3u: return "vrm_telemetry";
    default: return "unknown";
    }
}

bool parseBtOpcode(const std::string &raw, std::uint16_t &opcodeOut) {
    std::uint64_t val = 0;
    if (R9CliOptions::parseUInt64(raw, val, 3u)) {
        opcodeOut = static_cast<std::uint16_t>(val);
        return true;
    }
    const std::string s = toLowerAscii(trimAscii(raw));
    if (s == "topology" || s == "cores" || s == "processor_cores" || s == "processor-cores") {
        opcodeOut = 0u; return true;
    }
    if (s == "util" || s == "utilization" || s == "core_utilization" || s == "core-utilization") {
        opcodeOut = 1u; return true;
    }
    if (s == "mon" || s == "monitor" || s == "core_monitor" || s == "core-monitor") {
        opcodeOut = 2u; return true;
    }
    if (s == "vrm" || s == "vrm_telemetry" || s == "vrm-telemetry") {
        opcodeOut = 3u; return true;
    }
    return false;
}

const char *btSessionStateName(R8BtSessionState st) {
    switch (st) {
    case R8BtSessionState::Idle: return "idle";
    case R8BtSessionState::Discovering: return "discovering";
    case R8BtSessionState::ServiceReady: return "service_ready";
    case R8BtSessionState::Connecting: return "connecting";
    case R8BtSessionState::Connected: return "connected";
    case R8BtSessionState::Reconnecting: return "reconnecting";
    case R8BtSessionState::Closed: return "closed";
    }
    return "unknown";
}

int runBtStatus(const std::vector<std::string> &args, std::ostream &out) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> allowedFlags = {"--json"};
    const std::vector<std::string> allowedKeys = {
        "--capture", "--adapter-count", "--rfcomm-port"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("status")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("status")}});
    }
    if (opts.hasValue("--capture")) {
        return emitBoardPanelCapture(out, cmd, "status",
                                     opts.getString("--capture"),
                                     "r84-bt-session-lifecycle");
    }

    std::uint64_t port = 1u;
    if (!opts.getUInt64("--rfcomm-port", port, err, 65535u, false, 1u)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("status")}});
    }

    std::vector<R8BtAdapterInfo> adapters;
    bool simulatedAdapters = false;
    if (opts.hasValue("--adapter-count")) {
        std::uint64_t count = 0u;
        if (!opts.getUInt64("--adapter-count", count, err, 8u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("status")}});
        }
        simulatedAdapters = true;
        for (std::uint64_t i = 0; i < count; ++i) {
            R8BtAdapterInfo a;
            a.address = "AA:BB:CC:DD:EE:0" + std::to_string(i);
            a.name = "hci" + std::to_string(i);
            adapters.push_back(a);
        }
    } else {
#ifdef __linux__
        adapters = probeLinuxSysfsBtAdapters();
#endif
    }

    const R8BtSdpRecord sdp = R84BtChatServer::buildDefaultSdpRecord(static_cast<std::uint16_t>(port));
    std::vector<std::string> adapterItems;
    adapterItems.reserve(adapters.size());
    for (std::size_t i = 0; i < adapters.size(); ++i) {
        adapterItems.push_back(object({
            {"address", quote(adapters[i].address)},
            {"name", quote(adapters[i].name)}
        }));
    }

    const std::vector<std::string> supportedOpcodes = {"0", "1", "2", "3"};
    return r9EmitEnvelope(out, cmd, 0, 0, std::string(), {
        {"subcommand", quote("status")},
        {"read_only", boolean(true)},
        {"offline", boolean(simulatedAdapters || adapters.empty())},
        {"hardware_accessed", boolean(false)},
        {"links_libbluetooth", boolean(false)},
        {"window_title", quote(core::kR84BtWindowTitle)},
        {"service_uuid", quote(sdp.serviceUuid)},
        {"sdp_service_name", quote(sdp.serviceName)},
        {"sdp_service_description", quote(sdp.serviceDescription)},
        {"sdp_service_provider", quote(sdp.serviceProvider)},
        {"service_class_uuid", quote(r9HexString(sdp.serviceClassUuid, 2u))},
        {"browse_group_uuid", quote(r9HexString(sdp.browseGroupUuid, 2u))},
        {"l2cap_protocol_uuid", quote(r9HexString(sdp.l2capProtocolUuid, 2u))},
        {"rfcomm_protocol_uuid", quote(r9HexString(sdp.rfcommProtocolUuid, 2u))},
        {"rfcomm_port", number(static_cast<double>(sdp.rfcommPort))},
        {"null_address", quote(core::kR84BtNullAddress)},
        {"timer_interval_ms", number(static_cast<double>(core::kR84BtTimerIntervalMs))},
        {"opcode0_frame_bytes", number(static_cast<double>(core::kR84BtOpcode0FrameBytes))},
        {"max_topology_cores", number(static_cast<double>(core::kR84BtMaxTopologyCores))},
        {"max_vrm_rails", number(static_cast<double>(core::kR84BtMaxVrmRails))},
        {"max_safe_frame_bytes", number(static_cast<double>(core::kR84BtMaxSafeFrameBytes))},
        {"supported_opcodes", array(supportedOpcodes)},
        {"simulated_adapters", boolean(simulatedAdapters)},
        {"adapter_count", number(static_cast<double>(adapters.size()))},
        {"no_adapter_fallback", boolean(adapters.empty())},
        {"adapters", array(adapterItems)}
    });
}

int runBtEncode(const std::vector<std::string> &args, std::ostream &out) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> allowedFlags = {
        "--json", "--is-amd", "--use-intel-dts", "--zero-freq"
    };
    const std::vector<std::string> allowedKeys = {
        "--capture", "--dataset", "--policy", "--opcode",
        "--logical-cores", "--physical-cores", "--ccd-count", "--ccx-count",
        "--group-count", "--socket-count", "--num-groups",
        "--vrm-present", "--vrm-rails", "--amd-flags", "--intel-flags",
        "--core-count", "--freq-mhz", "--eff-clk-mhz", "--volt-mv",
        "--temp-c", "--msr19c", "--tcc-temp-c",
        "--rail-voltage", "--rail-current", "--rail-power", "--rail-temp"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("encode")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("encode")}});
    }
    if (opts.hasValue("--capture") && opts.hasValue("--dataset")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --capture and --dataset",
                              {{"subcommand", quote("encode")}});
    }
    if (opts.hasValue("--capture")) {
        return emitBoardPanelCapture(out, cmd, "encode",
                                     opts.getString("--capture"),
                                     "r84-bt-packet-codec");
    }

    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite;
    std::uint16_t opcode = 0u;
    bool hasOpcode = false;

    R8BtCpuTopology topo;
    topo.logicalCores = 8u;
    topo.physicalCores = 8u;
    topo.socketCount = 1u;
    topo.numGroups = 1u;
    topo.vrmPresent = 1u;
    topo.vrmRailCount = 4u;

    std::vector<R8BtCoreTelemetry> cores;
    std::vector<R8BtVrmRail> rails;
    bool hasDatasetCores = false;
    bool hasDatasetRails = false;

    if (opts.hasValue("--dataset")) {
        Json ds;
        const int dsRc = loadJsonDatasetFile(opts.getString("--dataset"), ds, err);
        if (dsRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, dsRc, err, {
                {"subcommand", quote("encode")},
                {"read_only", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        if (ds.has("policy") && ds.at("policy").kind == Json::String) {
            const std::string p = toLowerAscii(ds.at("policy").text);
            if (p == "replay") policy = R84S08S09Policy::FaithfulElfReplay;
            else if (p == "safe") policy = R84S08S09Policy::SafeHardwareWrite;
            else {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL, "Invalid dataset policy: " + p,
                                      {{"subcommand", quote("encode")}});
            }
        }
        if (ds.has("opcode")) {
            const Json &ov = ds.at("opcode");
            if ((ov.kind != Json::Number && ov.kind != Json::String) || !parseBtOpcode(ov.text, opcode)) {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL, "Invalid dataset opcode",
                                      {{"subcommand", quote("encode")}});
            }
            hasOpcode = true;
        }
        unsigned uv = 0;
        bool bv = false;
        if (ds.has("logical_cores") && parseJsonUInt(ds.at("logical_cores"), uv, 512u)) topo.logicalCores = uv;
        if (ds.has("physical_cores") && parseJsonUInt(ds.at("physical_cores"), uv, 512u)) topo.physicalCores = uv;
        if (ds.has("amd_ccd_count") && parseJsonUInt(ds.at("amd_ccd_count"), uv, 64u)) topo.amdCcdCount = uv;
        if (ds.has("amd_ccx_count") && parseJsonUInt(ds.at("amd_ccx_count"), uv, 64u)) topo.amdCcxCount = uv;
        if (ds.has("is_amd") && parseJsonBool(ds.at("is_amd"), bv)) topo.isAmd = bv;
        if (ds.has("vrm_present") && parseJsonUInt(ds.at("vrm_present"), uv, 255u)) topo.vrmPresent = static_cast<std::uint8_t>(uv);
        if (ds.has("vrm_rail_count") && parseJsonUInt(ds.at("vrm_rail_count"), uv, 255u)) topo.vrmRailCount = static_cast<std::uint8_t>(uv);

        if (ds.has("cores") && ds.at("cores").kind == Json::Array) {
            hasDatasetCores = true;
            const Json &arr = ds.at("cores");
            for (std::size_t i = 0; i < arr.items.size() && i < core::kR84BtMaxTopologyCores; ++i) {
                const Json &item = arr.items[i];
                if (item.kind != Json::Object) continue;
                R8BtCoreTelemetry c;
                int iv = 0;
                if (item.has("freq_mhz") && parseJsonUInt(item.at("freq_mhz"), uv, 65535u)) c.freqMhz = static_cast<std::uint16_t>(uv);
                if (item.has("eff_clk_mhz") && parseJsonUInt(item.at("eff_clk_mhz"), uv, 65535u)) c.effClkMhz = static_cast<std::uint16_t>(uv);
                if (item.has("volt_mv") && parseJsonUInt(item.at("volt_mv"), uv, 65535u)) c.voltMv = static_cast<std::uint16_t>(uv);
                if (item.has("temp_c") && parseJsonUInt(item.at("temp_c"), uv, 255u)) c.tempC = static_cast<std::uint8_t>(uv);
                if (item.has("use_intel_dts") && parseJsonBool(item.at("use_intel_dts"), bv)) c.useIntelDts = bv;
                if (item.has("msr19c") && parseJsonUInt(item.at("msr19c"), uv, 0xffffffffu)) c.msr19c = uv;
                if (item.has("tcc_temp_c") && parseJsonInt(item.at("tcc_temp_c"), iv, 0, 255)) c.tccTempC = iv;
                cores.push_back(c);
            }
        }
        if (ds.has("vrm_rails") && ds.at("vrm_rails").kind == Json::Array) {
            hasDatasetRails = true;
            const Json &arr = ds.at("vrm_rails");
            for (std::size_t i = 0; i < arr.items.size() && i < 64u; ++i) {
                const Json &item = arr.items[i];
                if (item.kind != Json::Object) continue;
                R8BtVrmRail r;
                if (item.has("voltage") && parseJsonUInt(item.at("voltage"), uv, 65535u)) r.voltage = static_cast<std::uint16_t>(uv);
                if (item.has("current") && parseJsonUInt(item.at("current"), uv, 65535u)) r.current = static_cast<std::uint16_t>(uv);
                if (item.has("power") && parseJsonUInt(item.at("power"), uv, 65535u)) r.power = static_cast<std::uint16_t>(uv);
                if (item.has("temperature") && parseJsonUInt(item.at("temperature"), uv, 65535u)) r.temperature = static_cast<std::uint16_t>(uv);
                rails.push_back(r);
            }
        }
    }

    if (!parsePolicyOption(opts, policy, err, policy)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("encode")}});
    }
    if (opts.hasValue("--opcode")) {
        if (!parseBtOpcode(opts.getString("--opcode"), opcode)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid --opcode (expected 0..3 or topology|util|monitor|vrm): " +
                                      opts.getString("--opcode"),
                                  {{"subcommand", quote("encode")}});
        }
        hasOpcode = true;
    }
    if (!hasOpcode) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Missing required option: --opcode (0..3)",
                              {{"subcommand", quote("encode")}});
    }

    std::uint64_t uVal = 0;
    std::int64_t iVal = 0;

    if (opts.hasFlag("--is-amd")) topo.isAmd = true;
    if (opts.hasValue("--logical-cores")) {
        if (!opts.getUInt64("--logical-cores", uVal, err, core::kR84BtMaxTopologyCores)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("encode")}});
        }
        topo.logicalCores = static_cast<std::uint32_t>(uVal);
    }
    if (opts.hasValue("--physical-cores")) {
        if (!opts.getUInt64("--physical-cores", uVal, err, core::kR84BtMaxTopologyCores)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("encode")}});
        }
        topo.physicalCores = static_cast<std::uint32_t>(uVal);
    }
    if (opts.hasValue("--ccd-count")) {
        if (!opts.getUInt64("--ccd-count", uVal, err, 64u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("encode")}});
        }
        topo.amdCcdCount = static_cast<std::uint32_t>(uVal);
    }
    if (opts.hasValue("--ccx-count")) {
        if (!opts.getUInt64("--ccx-count", uVal, err, 64u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("encode")}});
        }
        topo.amdCcxCount = static_cast<std::uint32_t>(uVal);
    }
    if (opts.hasValue("--group-count")) {
        if (!opts.getUInt64("--group-count", uVal, err, 64u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("encode")}});
        }
        topo.groupCount = static_cast<std::uint32_t>(uVal);
    }
    if (opts.hasValue("--socket-count")) {
        if (!opts.getUInt64("--socket-count", uVal, err, 16u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("encode")}});
        }
        topo.socketCount = static_cast<std::uint32_t>(uVal);
    }
    if (opts.hasValue("--num-groups")) {
        if (!opts.getUInt64("--num-groups", uVal, err, 64u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("encode")}});
        }
        topo.numGroups = static_cast<std::uint32_t>(uVal);
    }
    if (opts.hasValue("--vrm-present")) {
        if (!opts.getUInt64("--vrm-present", uVal, err, 255u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("encode")}});
        }
        topo.vrmPresent = static_cast<std::uint8_t>(uVal);
    }
    if (opts.hasValue("--vrm-rails")) {
        if (!opts.getUInt64("--vrm-rails", uVal, err, 64u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("encode")}});
        }
        topo.vrmRailCount = static_cast<std::uint8_t>(uVal);
    }
    if (opts.hasValue("--amd-flags")) {
        std::vector<int> vals;
        if (!parseCommaIntList(opts.getString("--amd-flags"), vals, 0, 255, err) || vals.size() != 6u) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Option --amd-flags requires exactly 6 comma-separated bytes",
                                  {{"subcommand", quote("encode")}});
        }
        for (std::size_t i = 0; i < 6u; ++i) topo.amdFlags[i] = static_cast<std::uint8_t>(vals[i]);
    }
    if (opts.hasValue("--intel-flags")) {
        std::vector<int> vals;
        if (!parseCommaIntList(opts.getString("--intel-flags"), vals, 0, 255, err) || vals.size() != 5u) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Option --intel-flags requires exactly 5 comma-separated bytes",
                                  {{"subcommand", quote("encode")}});
        }
        for (std::size_t i = 0; i < 5u; ++i) topo.intelFlags[i] = static_cast<std::uint8_t>(vals[i]);
    }

    // Populate sequential core IDs for logicalCores in opcode 0.
    for (std::size_t i = 0; i < topo.logicalCores && i < core::kR84BtMaxTopologyCores; ++i) {
        topo.coreIds[i] = static_cast<std::uint32_t>(i);
    }

    // Build cores vector for opcode 1 & 2 if not supplied via dataset (or overridden by CLI).
    std::uint64_t coreCount = 4u;
    std::uint64_t freqMhz = 5000u;
    std::uint64_t effClkMhz = 4500u;
    std::uint64_t voltMv = 1225u;
    std::uint64_t tempC = 65u;
    std::uint64_t msr19c = 0x00150000u;
    std::int64_t tccTempC = 100;
    if (!opts.getUInt64("--core-count", coreCount, err, core::kR84BtMaxTopologyCores, false, 4u) ||
        !opts.getUInt64("--freq-mhz", freqMhz, err, 65535u, false, 5000u) ||
        !opts.getUInt64("--eff-clk-mhz", effClkMhz, err, 65535u, false, 4500u) ||
        !opts.getUInt64("--volt-mv", voltMv, err, 65535u, false, 1225u) ||
        !opts.getUInt64("--temp-c", tempC, err, 255u, false, 65u) ||
        !opts.getHex64("--msr19c", msr19c, err, 0xffffffffu, false, 0x00150000u) ||
        !opts.getInt64("--tcc-temp-c", tccTempC, err, 0, 255, false, 100)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("encode")}});
    }
    if (opts.hasFlag("--zero-freq")) freqMhz = 0u;

    if (!hasDatasetCores && (opcode == 1u || opcode == 2u)) {
        cores.assign(static_cast<std::size_t>(coreCount), R8BtCoreTelemetry());
        for (std::size_t i = 0; i < cores.size(); ++i) {
            cores[i].freqMhz = static_cast<std::uint16_t>(freqMhz);
            cores[i].effClkMhz = static_cast<std::uint16_t>(effClkMhz);
            cores[i].voltMv = static_cast<std::uint16_t>(voltMv);
            cores[i].tempC = static_cast<std::uint8_t>(tempC);
            cores[i].useIntelDts = opts.hasFlag("--use-intel-dts");
            cores[i].msr19c = static_cast<std::uint32_t>(msr19c);
            cores[i].tccTempC = static_cast<int>(tccTempC);
        }
    }

    // Build rails vector for opcode 3 if not supplied via dataset.
    std::uint64_t railVoltage = 1250u;
    std::uint64_t railCurrent = 85u;
    std::uint64_t railPower = 106u;
    std::uint64_t railTemp = 58u;
    if (!opts.getUInt64("--rail-voltage", railVoltage, err, 65535u, false, 1250u) ||
        !opts.getUInt64("--rail-current", railCurrent, err, 65535u, false, 85u) ||
        !opts.getUInt64("--rail-power", railPower, err, 65535u, false, 106u) ||
        !opts.getUInt64("--rail-temp", railTemp, err, 65535u, false, 58u)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("encode")}});
    }
    (void)iVal;

    if (!hasDatasetRails && opcode == 3u) {
        const std::size_t railCount = opts.hasValue("--vrm-rails")
                                          ? static_cast<std::size_t>(topo.vrmRailCount)
                                          : 4u;
        rails.reserve(railCount);
        for (std::size_t r = 0; r < railCount; ++r) {
            rails.push_back(R8BtVrmRail(
                static_cast<std::uint16_t>(railVoltage),
                static_cast<std::uint16_t>(railCurrent),
                static_cast<std::uint16_t>(railPower),
                static_cast<std::uint16_t>(railTemp)));
        }
    }

    R8BtCodecDiagnostics diag;
    std::vector<std::uint8_t> frame;
    if (opcode == 0u) {
        frame = core::encodeBtProcessorCoresPacket(topo, policy, &diag);
    } else if (opcode == 1u) {
        frame = core::encodeBtCoreUtilizationPacket(cores, policy, &diag);
    } else if (opcode == 2u) {
        frame = core::encodeBtCoreMonitorPacket(cores, policy, &diag);
    } else {
        frame = core::encodeBtVrmPacket(rails, policy, &diag);
    }

    return r9EmitEnvelope(out, cmd, 0, 0, std::string(), {
        {"subcommand", quote("encode")},
        {"read_only", boolean(true)},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"links_libbluetooth", boolean(false)},
        {"policy", quote(policyName(policy))},
        {"opcode", number(static_cast<double>(opcode))},
        {"opcode_name", quote(btOpcodeName(opcode))},
        {"frame_bytes", number(static_cast<double>(frame.size()))},
        {"frame_hex", quote(bytesToHex(frame))},
        {"diagnostics", object({
            {"zero_freq_div_guarded", boolean(diag.zeroFreqDivGuarded)},
            {"legacy_dts_mask_0xfe_witnessed", boolean(diag.legacyDtsMask0xFeWitnessed)},
            {"rail_count_capped", boolean(diag.railCountCapped)}
        })}
    });
}

int runBtDecode(const std::vector<std::string> &args, std::ostream &out) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> allowedFlags = {"--json"};
    const std::vector<std::string> allowedKeys = {
        "--capture", "--hex", "--file", "--file-format", "--expected-opcode"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("decode")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("decode")}});
    }

    const unsigned srcCount =
        (opts.hasValue("--capture") ? 1u : 0u) +
        (opts.hasValue("--hex") ? 1u : 0u) +
        (opts.hasValue("--file") ? 1u : 0u);
    if (srcCount == 0u) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Missing input source: specify one of --hex, --file, or --capture",
                              {{"subcommand", quote("decode")}});
    }
    if (srcCount > 1u) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting input sources: specify only one of --hex, --file, or --capture",
                              {{"subcommand", quote("decode")}});
    }
    if (opts.hasValue("--capture")) {
        return emitBoardPanelCapture(out, cmd, "decode",
                                     opts.getString("--capture"),
                                     "r84-bt-packet-codec");
    }

    bool hasExpectedOpcode = false;
    std::uint16_t expectedOpcode = 0u;
    if (opts.hasValue("--expected-opcode")) {
        if (!parseBtOpcode(opts.getString("--expected-opcode"), expectedOpcode)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid --expected-opcode: " + opts.getString("--expected-opcode"),
                                  {{"subcommand", quote("decode")}});
        }
        hasExpectedOpcode = true;
    }

    std::string fileFormat = "raw";
    if (opts.hasValue("--file-format")) {
        fileFormat = toLowerAscii(opts.getString("--file-format"));
        if (fileFormat != "raw" && fileFormat != "hex") {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid --file-format (expected 'raw' or 'hex'): " + fileFormat,
                                  {{"subcommand", quote("decode")}});
        }
    }

    std::vector<std::uint8_t> frame;
    std::string source = "hex";
    if (opts.hasValue("--hex")) {
        if (!hexToBytes(opts.getString("--hex"), frame, err)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("decode")}});
        }
    } else {
        source = "file";
        if (fileFormat == "hex") {
            std::string hexText;
            const int rc = r9ReadCaptureFileText(
                opts.getString("--file"), hexText, err, 256u * 1024u);
            if (rc != 0) {
                return r9EmitEnvelope(out, cmd, 3, rc, err, {
                    {"subcommand", quote("decode")},
                    {"read_only", boolean(true)},
                    {"hardware_accessed", boolean(false)}
                });
            }
            if (!hexToBytes(hexText, frame, err)) {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL, err, {{"subcommand", quote("decode")}});
            }
        } else {
            const int rc = r9ReadCaptureFileBytes(
                opts.getString("--file"), frame, err, 128u * 1024u);
            if (rc != 0) {
                return r9EmitEnvelope(out, cmd, 3, rc, err, {
                    {"subcommand", quote("decode")},
                    {"read_only", boolean(true)},
                    {"hardware_accessed", boolean(false)}
                });
            }
        }
    }

    // Enforce S09-B2 safe frame size bound (rejects >16 KiB / 50 KB overflow frames).
    if (frame.size() > core::kR84BtMaxSafeFrameBytes) {
        return r9EmitEnvelope(out, cmd, 3, -EMSGSIZE,
                              "Bluetooth frame exceeds safe maximum size (16384 bytes)",
                              {
                                  {"subcommand", quote("decode")},
                                  {"source", quote(source)},
                                  {"read_only", boolean(true)},
                                  {"hardware_accessed", boolean(false)},
                                  {"links_libbluetooth", boolean(false)},
                                  {"frame_bytes", number(static_cast<double>(frame.size()))},
                                  {"max_safe_frame_bytes", number(static_cast<double>(core::kR84BtMaxSafeFrameBytes))}
                              });
    }
    if (frame.size() < 2u) {
        return r9EmitEnvelope(out, cmd, 3, -EINVAL,
                              "Bluetooth frame too short (minimum 2 bytes for opcode header)",
                              {
                                  {"subcommand", quote("decode")},
                                  {"source", quote(source)},
                                  {"frame_bytes", number(static_cast<double>(frame.size()))}
                              });
    }

    const std::uint16_t opcode = static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(frame[0]) |
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(frame[1]) << 8u));
    if (hasExpectedOpcode && opcode != expectedOpcode) {
        return r9EmitEnvelope(out, cmd, 3, -EPROTO,
                              "Decoded opcode mismatch: expected " + std::to_string(expectedOpcode) +
                                  ", got " + std::to_string(opcode),
                              {
                                  {"subcommand", quote("decode")},
                                  {"opcode", number(static_cast<double>(opcode))},
                                  {"frame_bytes", number(static_cast<double>(frame.size()))}
                              });
    }

    Fields data = {
        {"subcommand", quote("decode")},
        {"source", quote(source)},
        {"read_only", boolean(true)},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"links_libbluetooth", boolean(false)},
        {"opcode", number(static_cast<double>(opcode))},
        {"opcode_name", quote(btOpcodeName(opcode))},
        {"frame_bytes", number(static_cast<double>(frame.size()))}
    };

    if (opcode == 0u) {
        R8BtCpuTopology topo;
        const int rc = core::decodeBtProcessorCoresPacket(frame, topo);
        if (rc != 0) {
            return r9EmitEnvelope(out, cmd, 3, rc,
                                  "Failed to decode opcode 0 topology frame (expected 7724 bytes)",
                                  data);
        }
        std::vector<std::string> amdFlagItems;
        for (std::size_t i = 0; i < 6u; ++i) {
            amdFlagItems.push_back(number(static_cast<double>(topo.amdFlags[i])));
        }
        std::vector<std::string> intelFlagItems;
        for (std::size_t i = 0; i < 5u; ++i) {
            intelFlagItems.push_back(number(static_cast<double>(topo.intelFlags[i])));
        }
        std::vector<std::string> coreIdPreview;
        const std::size_t previewCount = std::min<std::size_t>(topo.logicalCores, 16u);
        for (std::size_t i = 0; i < previewCount; ++i) {
            coreIdPreview.push_back(number(static_cast<double>(topo.coreIds[i])));
        }
        data.push_back(std::make_pair("logical_cores", number(static_cast<double>(topo.logicalCores))));
        data.push_back(std::make_pair("physical_cores", number(static_cast<double>(topo.physicalCores))));
        data.push_back(std::make_pair("amd_ccd_count", number(static_cast<double>(topo.amdCcdCount))));
        data.push_back(std::make_pair("amd_ccx_count", number(static_cast<double>(topo.amdCcxCount))));
        data.push_back(std::make_pair("group_count", number(static_cast<double>(topo.groupCount))));
        data.push_back(std::make_pair("socket_count", number(static_cast<double>(topo.socketCount))));
        data.push_back(std::make_pair("num_groups", number(static_cast<double>(topo.numGroups))));
        data.push_back(std::make_pair("is_amd", boolean(topo.isAmd)));
        data.push_back(std::make_pair("amd_flags", array(amdFlagItems)));
        data.push_back(std::make_pair("intel_flags", array(intelFlagItems)));
        data.push_back(std::make_pair("vrm_present", number(static_cast<double>(topo.vrmPresent))));
        data.push_back(std::make_pair("vrm_rail_count", number(static_cast<double>(topo.vrmRailCount))));
        data.push_back(std::make_pair("core_ids_preview", array(coreIdPreview)));
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (opcode == 1u) {
        std::vector<std::uint8_t> util;
        const int rc = core::decodeBtCoreUtilizationPacket(frame, util);
        if (rc != 0) {
            return r9EmitEnvelope(out, cmd, 3, rc, "Failed to decode opcode 1 utilization frame", data);
        }
        std::vector<std::string> items;
        items.reserve(util.size());
        for (std::size_t i = 0; i < util.size(); ++i) {
            items.push_back(number(static_cast<double>(util[i])));
        }
        data.push_back(std::make_pair("core_count", number(static_cast<double>(util.size()))));
        data.push_back(std::make_pair("utilization", array(items)));
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (opcode == 2u) {
        std::vector<R8BtCoreTelemetry> cores;
        const int rc = core::decodeBtCoreMonitorPacket(frame, cores);
        if (rc != 0) {
            return r9EmitEnvelope(out, cmd, 3, rc,
                                  "Failed to decode opcode 2 core monitor frame (payload must be 7*N bytes)",
                                  data);
        }
        std::vector<std::string> items;
        items.reserve(cores.size());
        for (std::size_t i = 0; i < cores.size(); ++i) {
            items.push_back(object({
                {"freq_mhz", number(static_cast<double>(cores[i].freqMhz))},
                {"temp_c", number(static_cast<double>(cores[i].tempC))},
                {"volt_mv", number(static_cast<double>(cores[i].voltMv))},
                {"eff_clk_mhz", number(static_cast<double>(cores[i].effClkMhz))}
            }));
        }
        data.push_back(std::make_pair("core_count", number(static_cast<double>(cores.size()))));
        data.push_back(std::make_pair("cores", array(items)));
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    if (opcode == 3u) {
        std::vector<R8BtVrmRail> rails;
        const int rc = core::decodeBtVrmPacket(frame, rails);
        if (rc != 0) {
            return r9EmitEnvelope(out, cmd, 3, rc,
                                  "Failed to decode opcode 3 VRM telemetry frame (payload must be 8*N bytes)",
                                  data);
        }
        std::vector<std::string> items;
        items.reserve(rails.size());
        for (std::size_t i = 0; i < rails.size(); ++i) {
            items.push_back(object({
                {"voltage", number(static_cast<double>(rails[i].voltage))},
                {"current", number(static_cast<double>(rails[i].current))},
                {"power", number(static_cast<double>(rails[i].power))},
                {"temperature", number(static_cast<double>(rails[i].temperature))}
            }));
        }
        data.push_back(std::make_pair("rail_count", number(static_cast<double>(rails.size()))));
        data.push_back(std::make_pair("rails", array(items)));
        return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
    }

    return r9EmitEnvelope(out, cmd, 3, -ENOTSUP,
                          "Unsupported Bluetooth protocol opcode: " + std::to_string(opcode),
                          data);
}

int runBtSession(const std::vector<std::string> &args, std::ostream &out) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> allowedFlags = {
        "--json", "--discoverable-single", "--simulate-oversized-rx",
        "--simulate-socket-error", "--disconnect-peer", "--close-panel"
    };
    const std::vector<std::string> allowedKeys = {
        "--capture", "--policy", "--adapter-count", "--select-adapter",
        "--rfcomm-port", "--discover-peer", "--peer-name",
        "--request-opcode", "--request-hex", "--core-count", "--vrm-rails"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("session")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("session")}});
    }
    if (opts.hasValue("--capture")) {
        return emitBoardPanelCapture(out, cmd, "session",
                                     opts.getString("--capture"),
                                     "r84-bt-session-lifecycle");
    }

    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite;
    if (!parsePolicyOption(opts, policy, err)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("session")}});
    }

    std::uint64_t adapterCount = 0u;
    std::uint64_t rfcommPort = 1u;
    std::uint64_t coreCount = 4u;
    std::uint64_t vrmRails = 4u;
    if (!opts.getUInt64("--adapter-count", adapterCount, err, 8u, false, 0u) ||
        !opts.getUInt64("--rfcomm-port", rfcommPort, err, 65535u, false, 1u) ||
        !opts.getUInt64("--core-count", coreCount, err, 64u, false, 4u) ||
        !opts.getUInt64("--vrm-rails", vrmRails, err, 32u, false, 4u)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("session")}});
    }

    bool hasSelectAdapter = false;
    std::uint64_t selectAdapterIdx = 0u;
    if (opts.hasValue("--select-adapter")) {
        if (!opts.getUInt64("--select-adapter", selectAdapterIdx, err, 7u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("session")}});
        }
        hasSelectAdapter = true;
    }

    bool hasReqOpcode = false;
    std::uint16_t reqOpcode = 0u;
    std::vector<std::uint8_t> reqFrame;
    if (opts.hasValue("--request-opcode") && opts.hasValue("--request-hex")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --request-opcode and --request-hex",
                              {{"subcommand", quote("session")}});
    }
    if (opts.hasValue("--request-opcode")) {
        if (!parseBtOpcode(opts.getString("--request-opcode"), reqOpcode)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid --request-opcode: " + opts.getString("--request-opcode"),
                                  {{"subcommand", quote("session")}});
        }
        hasReqOpcode = true;
        reqFrame.push_back(static_cast<std::uint8_t>(reqOpcode & 0xffu));
        reqFrame.push_back(static_cast<std::uint8_t>((reqOpcode >> 8u) & 0xffu));
    } else if (opts.hasValue("--request-hex")) {
        if (!hexToBytes(opts.getString("--request-hex"), reqFrame, err)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote("session")}});
        }
        hasReqOpcode = true;
    }

    D12CliBtTransport tx;
    for (std::uint64_t i = 0; i < adapterCount; ++i) {
        R8BtAdapterInfo a;
        a.address = "AA:BB:CC:DD:EE:0" + std::to_string(i);
        a.name = "hci" + std::to_string(i);
        tx.adapters_.push_back(a);
    }

    D12VirtualClock clock;
    R8BtSessionConfig cfg;
    cfg.discoverableOnSingleAdapter = opts.hasFlag("--discoverable-single");
    cfg.serverRfcommPort = static_cast<std::uint16_t>(rfcommPort);

    R84BtRemoteSession session(tx, clock, cfg, policy);
    const int initRc = session.initialize();
    if (initRc != 0) {
        return r9EmitEnvelope(out, cmd, 3, initRc,
                              "Failed to initialize BT remote session: " + r9ErrnoMessage(initRc),
                              {{"subcommand", quote("session")}});
    }

    if (hasSelectAdapter) {
        const int selRc = session.selectAdapter(static_cast<std::size_t>(selectAdapterIdx));
        if (selRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, selRc,
                                  "Invalid adapter index for --select-adapter",
                                  {
                                      {"subcommand", quote("session")},
                                      {"adapter_count", number(static_cast<double>(session.localAdapters().size()))}
                                  });
        }
    }

    const bool needConnectedPeer =
        opts.hasValue("--discover-peer") || hasReqOpcode ||
        opts.hasFlag("--simulate-oversized-rx") ||
        opts.hasFlag("--simulate-socket-error") ||
        opts.hasFlag("--disconnect-peer");
    const std::string peerAddr = opts.hasValue("--discover-peer")
                                     ? opts.getString("--discover-peer")
                                     : std::string("11:22:33:44:55:66");
    const std::string peerName = opts.hasValue("--peer-name")
                                     ? opts.getString("--peer-name")
                                     : std::string("RemotePeer");

    int opRc = 0;
    std::string opDetail;
    int rxRc = 0;
    bool ranRx = false;
    std::vector<std::uint8_t> responseFrame;

    if (needConnectedPeer) {
        opRc = session.tick(); // Idle -> Discovering
        if (opRc == 0) {
            R8BtServiceRecord svc;
            svc.deviceAddress = peerAddr;
            svc.deviceName = peerName;
            svc.serviceName = core::kR84BtSdpServiceName;
            svc.serviceUuid = core::kR84BtServiceUuid;
            svc.rfcommPort = static_cast<std::uint16_t>(rfcommPort);
            session.onServiceDiscovered(svc); // -> ServiceReady
            opRc = session.tick();            // -> Connected
        }
    }

    R8BtTelemetryProvider telemetry;
    telemetry.topology.logicalCores = static_cast<std::uint32_t>(coreCount);
    telemetry.topology.physicalCores = static_cast<std::uint32_t>(coreCount);
    telemetry.topology.vrmPresent = 1u;
    telemetry.topology.vrmRailCount = static_cast<std::uint8_t>(vrmRails);
    for (std::size_t i = 0; i < coreCount; ++i) {
        telemetry.topology.coreIds[i] = static_cast<std::uint32_t>(i);
        R8BtCoreTelemetry c;
        c.freqMhz = 5000u;
        c.effClkMhz = 4600u;
        c.voltMv = 1225u;
        c.tempC = 64u;
        telemetry.cores.push_back(c);
    }
    for (std::size_t r = 0; r < vrmRails; ++r) {
        telemetry.vrmRails.push_back(R8BtVrmRail(1250u, 80u, 100u, 55u));
    }

    if (opRc == 0 && opts.hasFlag("--simulate-oversized-rx")) {
        ranRx = true;
        const std::vector<std::uint8_t> oversized(core::kR84BtMaxSafeFrameBytes + 1u, 0u);
        rxRc = session.onIncomingClientFrame(
            session.activeClientSessionId(),
            oversized.data(), oversized.size(),
            telemetry, &responseFrame);
    } else if (opRc == 0 && hasReqOpcode) {
        ranRx = true;
        rxRc = session.onIncomingClientFrame(
            session.activeClientSessionId(),
            reqFrame.data(), reqFrame.size(),
            telemetry, &responseFrame);
    }

    if (opRc == 0 && opts.hasFlag("--simulate-socket-error")) {
        session.onSocketError(session.activeClientSessionId(), "Simulated RFCOMM transport error");
    }
    if (opRc == 0 && opts.hasFlag("--disconnect-peer")) {
        session.onClientDisconnected(session.activeClientSessionId(), peerName);
    }

    bool ranClose = false;
    R8BtCloseResult closeRes;
    if (opts.hasFlag("--close-panel")) {
        ranClose = true;
        closeRes = session.closePanel();
    }

    std::vector<std::string> logItems;
    const std::vector<std::string> &logs = session.chatLog();
    logItems.reserve(logs.size());
    for (std::size_t i = 0; i < logs.size(); ++i) {
        logItems.push_back(quote(logs[i]));
    }

    Fields data = {
        {"subcommand", quote("session")},
        {"read_only", boolean(true)},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"links_libbluetooth", boolean(false)},
        {"policy", quote(policyName(policy))},
        {"window_title", quote(session.windowTitle())},
        {"state", quote(btSessionStateName(session.state()))},
        {"active_adapter_address", quote(session.activeAdapterAddress())},
        {"adapter_count", number(static_cast<double>(session.localAdapters().size()))},
        {"no_adapter_fallback", boolean(session.noAdapterFallbackUsed())},
        {"discoverable_requested", boolean(session.discoverableRequested())},
        {"timer_armed", boolean(session.timerArmed())},
        {"server_running", boolean(session.server().isRunning())},
        {"sdp_registered", boolean(session.server().isSdpRegistered())},
        {"sdp_uuid", quote(session.server().sdpRecord().serviceUuid)},
        {"sdp_rfcomm_port", number(static_cast<double>(session.server().sdpRecord().rfcommPort))},
        {"selector_found", boolean(session.selector().isFound())},
        {"selector_done", boolean(session.selector().isDone())},
        {"selector_entries", number(static_cast<double>(session.selector().entries().size()))},
        {"active_client_count", number(static_cast<double>(session.activeClientCount()))},
        {"active_client_session_id", number(static_cast<double>(session.activeClientSessionId()))},
        {"legacy_leaked_client_count", number(static_cast<double>(session.legacyLeakedClientCount()))},
        {"legacy_overflow_witnessed", boolean(session.legacyOverflowWitnessed())},
        {"clock_us", number(static_cast<double>(clock.nowUs()))},
        {"tx_frame_count", number(static_cast<double>(tx.txFrames_.size()))},
        {"chat_log", array(logItems)}
    };

    if (ranRx) {
        data.push_back(std::make_pair("rx_result", number(static_cast<double>(rxRc))));
        data.push_back(std::make_pair("response_bytes", number(static_cast<double>(responseFrame.size()))));
        data.push_back(std::make_pair("response_hex", quote(bytesToHex(responseFrame))));
    }
    if (ranClose) {
        data.push_back(std::make_pair("panel_closed", boolean(closeRes.panelClosed)));
        data.push_back(std::make_pair("am_closed_emitted", boolean(closeRes.amClosedEmitted)));
        data.push_back(std::make_pair("requests_app_quit", boolean(closeRes.requestsApplicationQuit)));
        data.push_back(std::make_pair("legacy_quit_on_close_witnessed", boolean(closeRes.legacyQuitOnCloseWitnessed)));
    }

    if (opRc != 0) {
        opDetail = r9ErrnoMessage(opRc);
        return r9EmitEnvelope(out, cmd, 3, opRc, opDetail, data);
    }
    if (ranRx && rxRc != 0 && !opts.hasFlag("--simulate-oversized-rx")) {
        return r9EmitEnvelope(out, cmd, 3, rxRc,
                              "Incoming BT client frame rejected: " + r9ErrnoMessage(rxRc),
                              data);
    }
    return r9EmitEnvelope(out, cmd, 0, 0, std::string(), data);
}

int runBtRemoteCommand(const std::vector<std::string> &args, std::ostream &out) {
    if (args.size() < 2u) {
        return r9EmitEnvelope(
            out, args[0], 2, -EINVAL,
            "Missing subcommand for r9-bt-remote (expected: status, encode, decode, session)",
            {});
    }
    const std::string &sub = args[1];
    if (sub == "status") return runBtStatus(args, out);
    if (sub == "encode") return runBtEncode(args, out);
    if (sub == "decode") return runBtDecode(args, out);
    if (sub == "session") return runBtSession(args, out);

    return r9EmitEnvelope(
        out, args[0], 2, -EINVAL,
        "Unknown r9-bt-remote subcommand '" + sub +
            "' (expected: status, encode, decode, session)",
        {{"subcommand", quote(sub)}});
}

} // namespace

bool isR9D12Command(const std::string &name) {
    return name == "r9-db-query" || name == "r9-bt-remote";
}

int runR9D12Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    if (args.empty()) {
        return r9EmitEnvelope(out, std::string(), 2, -EINVAL, "Missing D12 command", {});
    }
    if (args[0] == "r9-db-query") {
        return runDbQueryCommand(args, out, factory);
    }
    if (args[0] == "r9-bt-remote") {
        return runBtRemoteCommand(args, out);
    }
    return r9EmitEnvelope(out, args[0], 2, -EINVAL, "Unknown D12 command: " + args[0], {});
}

const char *r9D12HelpAppendix() {
    return "\nR9 Domain D12 commands (Predictive DB Query & Bluetooth Remote Protocol):\n"
           "  r9-db-query <diesense|eff-eval|intelvf|hedt-query|intel-client> [OPTIONS]\n"
           "                                   Local dataset (--dataset FILE) / capture (--capture FILE)\n"
           "                                   or live hardware sampling (--apply required for HW writes/sweeps)\n"
           "  r9-bt-remote <status|encode|decode|session> [OPTIONS]\n"
           "                                   Read-only Bluetooth remote protocol codec & session FSM\n"
           "                                   (transport-abstracted, zero libbluetooth linkage)\n";
}

} } // namespace octool::cli
