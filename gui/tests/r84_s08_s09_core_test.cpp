// SPDX-License-Identifier: GPL-2.0-only
#include "../core/r84_s08_s09_db_bt.h"
#include "../core/board_panel.h"
#include "../core/bounded_json.h"

#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace octool::core;
using capture_json::Json;

unsigned gScenarioGroups = 0;
unsigned gAssertionsChecked = 0;

void checkTrueImpl(bool cond, int line, const char *expr) {
    ++gAssertionsChecked;
    if (!cond) {
        std::cerr << "FAIL at line " << line << ": " << expr << std::endl;
        assert(cond);
    }
}
#define checkTrue(cond) checkTrueImpl((cond), __LINE__, #cond)

bool nearEq(double a, double b, double eps = 1e-6) {
    return std::fabs(a - b) <= eps;
}

class MockClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        if (failAtCall_ >= 0 && calls_ == failAtCall_) return -ECANCELED;
        ++calls_;
        now_ += us;
        return 0;
    }
    std::uint64_t now_ = 0u;
    int calls_ = 0;
    int failAtCall_ = -1;
};

class MockLowLevelBus final : public R8LowLevelBus {
public:
    struct MsrWriteRec {
        unsigned cpu;
        std::uint32_t reg;
        std::uint64_t value;
    };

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
        ++msrReads_;
        out = 0;
        if (reg == 0x150u) {
            if (msr150StickyBusy_) {
                out = 0x8000000000000000ULL | lastMailboxRead_;
                return 0;
            }
            if (msr150BusyReadsRemaining_ > 0) {
                --msr150BusyReadsRemaining_;
                out = 0x8000000000000000ULL | lastMailboxRead_;
                return 0;
            }
            out = lastMailboxRead_;
            return 0;
        }
        return 0;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        MsrWriteRec r;
        r.cpu = cpu;
        r.reg = reg;
        r.value = value;
        msrWrites_.push_back(r);
        if (reg == 0x1ADu) {
            lastMsr1Ad_ = value;
        } else if (reg == 0x650u) {
            lastMsr650_ = value;
        } else if (reg == 0x150u) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(value >> 32u);
            const std::uint32_t dat = static_cast<std::uint32_t>(value & 0xffffffffu);
            if (cmd == 0x80000010u) lastMailboxRead_ = domain0_;
            else if (cmd == 0x80000011u) domain0_ = dat;
            else if (cmd == 0x80000510u) lastMailboxRead_ = domain5_;
            else if (cmd == 0x80000511u) domain5_ = dat;
            else if (cmd == 0x80000210u) lastMailboxRead_ = domain2_;
            else if (cmd == 0x80000211u) domain2_ = dat;
            else if (cmd == 0x80000018u) lastMailboxRead_ = misc18_;
            else if (cmd == 0x80000019u) misc18_ = dat;
        }
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        ++cpuidCalls_;
        CpuIdReply r;
        if (cpuVendorMode_ == 1 && leaf == 0u) {
            r.error = 0;
            r.words[0] = 0x10u;
            r.words[1] = 0x68747541u; // "Auth"
            r.words[2] = 0x444d4163u; // "cAMD"
            r.words[3] = 0x69746e65u; // "enti"
            return r;
        }
        if (cpuVendorMode_ == 2 && leaf == 0u) {
            r.error = 0;
            r.words[0] = 0x10u;
            r.words[1] = 0x756e6547u; // "Genu"
            r.words[2] = 0x6c65746eu; // "ntel"
            r.words[3] = 0x49656e69u; // "ineI"
            return r;
        }
        r.error = -ENOTSUP;
        return r;
    }
    R8Clock &clock() override { return clock_; }

    MockClock clock_;
    int cpuVendorMode_ = 0; // 0: -ENOTSUP, 1: AuthenticAMD, 2: GenuineIntel
    unsigned cpuidCalls_ = 0u;
    unsigned msrReads_ = 0u;
    std::uint32_t domain0_ = 0x11223344u;
    std::uint32_t domain5_ = 0x55667788u;
    std::uint32_t domain2_ = 0x99aabbccu;
    std::uint32_t misc18_ = 0x00000003u;
    std::uint32_t lastMailboxRead_ = 0u;
    int msr150BusyReadsRemaining_ = 0;
    bool msr150StickyBusy_ = false;
    std::uint64_t lastMsr1Ad_ = 0u;
    std::uint64_t lastMsr650_ = 0u;
    std::vector<MsrWriteRec> msrWrites_;
};

class MockEc final : public R8EcTransport {
public:
    struct WriteOp {
        std::uint8_t bank;
        std::uint8_t offset;
        std::uint8_t value;
    };

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        ++reads_;
        if (forceReadErr_ != 0) return forceReadErr_;
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8u) | offset);
        const auto it = ram_.find(key);
        out = (it != ram_.end()) ? it->second : 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8u) | offset);
        ram_[key] = value;
        WriteOp op;
        op.bank = bank;
        op.offset = offset;
        op.value = value;
        writes_.push_back(op);
        return 0;
    }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0; return 0; }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return 0; }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }

    void setByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) {
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8u) | offset);
        ram_[key] = value;
    }

    int forceReadErr_ = 0;
    unsigned reads_ = 0u;
    std::map<std::uint16_t, std::uint8_t> ram_;
    std::vector<WriteOp> writes_;
};

class ScriptedSampler final : public R8SampleSource {
public:
    ScriptedSampler(int baseVid, int baseCurr) : baseVid_(baseVid), baseCurr_(baseCurr) {}
    int sampleVidMv(unsigned idx, int &vidMvOut) override {
        vidMvOut = baseVid_ + static_cast<int>(idx % 3u) - 1;
        ++vidCalls_;
        return 0;
    }
    int sampleCurrentA(unsigned idx, int &currentAOut) override {
        currentAOut = baseCurr_ + static_cast<int>(idx % 3u) - 1;
        ++currCalls_;
        return 0;
    }
    int baseVid_;
    int baseCurr_;
    unsigned vidCalls_ = 0u;
    unsigned currCalls_ = 0u;
};

class StrictHedtCsvSource final : public R8CsvFileSource {
public:
    int loadMatrix(const std::string &path,
                   std::vector<std::vector<double>> &out) const override {
        loadedPaths_.push_back(path);
        // Strictly enforce HEDT_EQ/ prefix to catch S08-B6 regression!
        if (path.compare(0u, 8u, "HEDT_EQ/") != 0) {
            return -ENOENT;
        }
        if (path == "HEDT_EQ/scaler.csv") {
            // Exact ELF 8-row scaler.csv: [0,1]=AVX, [2,3]=Per-Core, [4,5]=All-Core, [6,7]=V
            out.assign(8u, std::vector<double>(21u, 1.0));
            out[0].assign(21u, 0.0);
            out[2].assign(21u, 0.0);
            out[4].assign(21u, 0.0);
            out[6].assign(21u, 0.0);
            // Distinct non-trivial scaler on column 20 (10980) to test D12-C2 row indices [4,5]/[6,7]
            out[0][20] = -100.0; out[1][20] = 1.0;
            out[2][20] = 100.0;  out[3][20] = 1.0;
            out[4][20] = 50.0;   out[5][20] = 1.0;
            out[6][20] = 20.0;   out[7][20] = 1.0;
            return 0;
        }
        out.assign(24u, std::vector<double>(1u, 0.0));
        out[0][0] = 10000.0; out[1][0] = -10000.0;
        out[2][0] = 10000.0; out[3][0] = -10000.0;
        out[4][0] = 10000.0; out[5][0] = -10000.0;
        if (path == "HEDT_EQ/allcore_freq.csv") {
            out[7][0] = 1.0; // q[7] = targetFreqMhz
        } else if (path == "HEDT_EQ/AVX.csv") {
            out[7][0] = 0.90;
        } else if (path == "HEDT_EQ/percore_freq.csv") {
            out[7][0] = 1.0;
            out[12][0] = 50.0; // q[12] = p0FreqMhz / coreVidMv -> higher ratio for better VID cores
        } else if (path == "HEDT_EQ/V.csv") {
            out[7][0] = 0.25;  // q[7] = freqMhz
            out[11][0] = 0.10; // q[11] = worstCoreVidMv
        } else if (path == "HEDT_EQ/SP.csv") {
            out[12][0] = 25.0; // q[12] = p0 / worstVid -> SP score from SP.csv
        } else {
            out[15][0] = 0.04; // cooler*.csv: q[15]=p0 (4000 * 0.04 = 160)
        }
        return 0;
    }
    int writeText(const std::string &path, const std::string &content) override {
        writtenFiles_[path] = content;
        return 0;
    }

    mutable std::vector<std::string> loadedPaths_;
    std::map<std::string, std::string> writtenFiles_;
};

class MockBtTransport final : public R8BluetoothTransport {
public:
    struct FrameWrite {
        std::uint32_t sessionId;
        std::vector<std::uint8_t> bytes;
    };

    std::vector<R8BtAdapterInfo> listLocalAdapters() override {
        return adapters_;
    }
    int setDiscoverable(const std::string &addr, bool enable) override {
        discoverableCalls_.push_back(std::make_pair(addr, enable));
        return 0;
    }
    int startRfcommServer(const std::string &addr, const R8BtSdpRecord &sdp) override {
        lastServerAddr_ = addr;
        lastSdp_ = sdp;
        ++startServerCalls_;
        if (failServerListen_) return -EADDRINUSE;
        return 0;
    }
    void stopRfcommServer() override {
        ++stopServerCalls_;
    }
    int startDiscovery(const std::string &localAddr, const std::string &uuidFilter) override {
        lastDiscoveryAddr_ = localAddr;
        lastDiscoveryUuid_ = uuidFilter;
        ++startDiscoveryCalls_;
        return 0;
    }
    void stopDiscovery() override {
        ++stopDiscoveryCalls_;
    }
    int connectClient(const R8BtServiceRecord &svc, std::uint32_t &sessionIdOut) override {
        lastConnectedService_ = svc;
        if (failNextConnect_) {
            failNextConnect_ = false;
            return -ECONNREFUSED;
        }
        sessionIdOut = ++nextSessionId_;
        ++connectCalls_;
        return 0;
    }
    void disconnectClient(std::uint32_t sessionId) override {
        disconnectedIds_.push_back(sessionId);
    }
    int writeFrame(std::uint32_t sessionId,
                   const std::uint8_t *data,
                   std::size_t len) override {
        FrameWrite fw;
        fw.sessionId = sessionId;
        if (data && len > 0u) {
            fw.bytes.assign(data, data + len);
        }
        writes_.push_back(fw);
        return 0;
    }

    std::vector<R8BtAdapterInfo> adapters_;
    std::vector<std::pair<std::string, bool>> discoverableCalls_;
    std::string lastServerAddr_;
    R8BtSdpRecord lastSdp_;
    unsigned startServerCalls_ = 0u;
    unsigned stopServerCalls_ = 0u;
    bool failServerListen_ = false;
    std::string lastDiscoveryAddr_;
    std::string lastDiscoveryUuid_;
    unsigned startDiscoveryCalls_ = 0u;
    unsigned stopDiscoveryCalls_ = 0u;
    R8BtServiceRecord lastConnectedService_;
    bool failNextConnect_ = false;
    std::uint32_t nextSessionId_ = 0u;
    unsigned connectCalls_ = 0u;
    std::vector<std::uint32_t> disconnectedIds_;
    std::vector<FrameWrite> writes_;
};

// ============================================================================
// Group 1: Inventory & Registry Contract (r84S08Actions / r84S09Actions)
// ============================================================================
void testGroup1InventoryAndRegistry() {
    const auto &inv = r84S08S09ClassInventory();
    checkTrue(inv.size() == 9u);
    unsigned s08Count = 0u;
    unsigned s09Count = 0u;
    for (std::size_t i = 0; i < inv.size(); ++i) {
        if (std::string(inv[i].sliceId) == "R8.4-S08") ++s08Count;
        if (std::string(inv[i].sliceId) == "R8.4-S09") ++s09Count;
    }
    checkTrue(s08Count == 5u);
    checkTrue(s09Count == 4u);

    typedef PanelActionTable (*RegistryFn)();
    const RegistryFn fn08 = &r84S08Actions;
    const RegistryFn fn09 = &r84S09Actions;
    const PanelActionTable s08 = fn08();
    checkTrue(s08.entries != nullptr);
    checkTrue(s08.count == 5u);
    const char *const kS08Names[5] = {
        "r84-diesense-predict", "r84-eff-eval", "r84-intel-vf-sample",
        "r84-hedt-query", "r84-intel-client"
    };
    for (std::size_t i = 0; i < 5u; ++i) {
        const PanelAction *a = findPanelActionInTable(s08, "global", kS08Names[i]);
        checkTrue(a != nullptr);
        checkTrue(a->editable == true);
        checkTrue(a->decode != nullptr);
    }
    checkTrue(findPanelActionInTable(s08, "w790", "r84-diesense-predict") == nullptr);
    checkTrue(findPanelActionInTable(s08, "global", "nonexistent") == nullptr);

    const PanelActionTable s09 = fn09();
    checkTrue(s09.entries != nullptr);
    checkTrue(s09.count == 2u);
    const PanelAction *btLife = findPanelActionInTable(s09, "global", "r84-bt-session-lifecycle");
    const PanelAction *btCodec = findPanelActionInTable(s09, "global", "r84-bt-packet-codec");
    checkTrue(btLife != nullptr && btLife->editable == true && btLife->decode != nullptr);
    checkTrue(btCodec != nullptr && btCodec->editable == false && btCodec->decode != nullptr);

    // Offline JSON capture decode verification for all 7 registered actions
    {
        const Json in = capture_json::Parser("{\"policy\":\"safe\",\"freq_mhz\":\"5000\"}").parse();
        BoardPanelResult r;
        std::map<std::string, std::string> edits;
        edits["lineEdit"] = "4200";
        findPanelActionInTable(s08, "global", "r84-diesense-predict")->decode(in, r, &edits);
        checkTrue(r.error == 0);
        checkTrue(r.panel == "diesense");
        checkTrue(!r.fields.empty() && r.fields[0].display == "1");
    }
    {
        const Json in = capture_json::Parser(
            "{\"benchmark\":5,\"vendor\":0,\"cores\":8,\"freq_mhz\":0,\"seconds\":7.18}").parse();
        BoardPanelResult r;
        findPanelActionInTable(s08, "global", "r84-eff-eval")->decode(in, r, nullptr);
        checkTrue(r.error == -EINVAL);
        checkTrue(r.fields[2].display == "true"); // zero_freq_guarded
    }
    {
        const Json in = capture_json::Parser("{\"policy\":\"safe\",\"is_adl\":true,\"avx\":true}").parse();
        BoardPanelResult r;
        findPanelActionInTable(s08, "global", "r84-intel-vf-sample")->decode(in, r, nullptr);
        checkTrue(r.error == 0);
        checkTrue(r.fields[0].display == "0x80000511");
        checkTrue(r.fields[1].display == "true");
    }
    {
        const Json in = capture_json::Parser("{\"mode\":1,\"armed\":false,\"mobo\":\"PRIME X299\"}").parse();
        BoardPanelResult r;
        findPanelActionInTable(s08, "global", "r84-hedt-query")->decode(in, r, nullptr);
        checkTrue(r.error == -EPERM);
        checkTrue(r.fields[2].display == "true"); // write_blocked
    }
    {
        const Json in = capture_json::Parser("{\"is_amd\":false,\"run_get\":false}").parse();
        BoardPanelResult r;
        findPanelActionInTable(s08, "global", "r84-intel-client")->decode(in, r, nullptr);
        checkTrue(r.error == -EAGAIN);
        checkTrue(r.fields[0].display == "true");
        checkTrue(r.fields[1].display == "Run Get First!");
    }
    {
        const Json in = capture_json::Parser("{\"adapter_count\":0,\"close_panel\":true}").parse();
        BoardPanelResult r;
        btLife->decode(in, r, nullptr);
        checkTrue(r.error == 0);
        checkTrue(r.fields[0].display == kR84BtNullAddress);
        checkTrue(r.fields[4].display == "false"); // requests_app_quit == false (S09-B1)
    }
    {
        const Json in = capture_json::Parser("{\"opcode\":0,\"core_count\":16,\"vrm_rails\":24}").parse();
        BoardPanelResult r;
        const std::map<std::string, std::string> emptyEdits;
        btCodec->decode(in, r, &emptyEdits);
        checkTrue(r.error == 0);
        checkTrue(r.fields[1].display == "7724");
        checkTrue(r.fields[3].display == "true"); // rail_capped
    }
    // Negative JSON mutation: unknown key throws std::invalid_argument; non-editable rejects edits
    {
        bool caught = false;
        try {
            const Json bad = capture_json::Parser("{\"unknown_key\":1}").parse();
            BoardPanelResult r;
            btCodec->decode(bad, r, nullptr);
        } catch (const std::invalid_argument &) {
            caught = true;
        }
        checkTrue(caught);
    }
    {
        bool caught = false;
        try {
            const Json ok = capture_json::Parser("{\"opcode\":0}").parse();
            BoardPanelResult r;
            std::map<std::string, std::string> edits;
            edits["opcode"] = "1";
            btCodec->decode(ok, r, &edits);
        } catch (const std::invalid_argument &) {
            caught = true;
        }
        checkTrue(caught);
    }

    // Strict boolean edit validation across all 4 boolean-editable actions:
    // invalid strings ("banana", "") MUST throw std::invalid_argument; "false"/"0"/"true"/"1" succeed.
    {
        const struct BoolEditCase {
            const PanelAction *action;
            const char *jsonText;
            const char *key;
        } kBoolCases[4] = {
            {findPanelActionInTable(s08, "global", "r84-intel-vf-sample"), "{\"is_adl\":true}", "avx"},
            {findPanelActionInTable(s08, "global", "r84-hedt-query"), "{\"mode\":1}", "armed"},
            {findPanelActionInTable(s08, "global", "r84-intel-client"), "{\"is_amd\":false}", "run_get"},
            {btLife, "{\"adapter_count\":0}", "close_panel"}
        };
        for (std::size_t i = 0; i < 4u; ++i) {
            const Json base = capture_json::Parser(kBoolCases[i].jsonText).parse();
            const char *const kBadVals[2] = {"banana", ""};
            for (std::size_t b = 0; b < 2u; ++b) {
                bool caught = false;
                try {
                    BoardPanelResult r;
                    std::map<std::string, std::string> edits;
                    edits[kBoolCases[i].key] = kBadVals[b];
                    kBoolCases[i].action->decode(base, r, &edits);
                } catch (const std::invalid_argument &) {
                    caught = true;
                }
                checkTrue(caught);
            }
            // Valid explicit "false" and "1" succeed without throwing
            BoardPanelResult rFalse;
            std::map<std::string, std::string> eFalse;
            eFalse[kBoolCases[i].key] = "false";
            kBoolCases[i].action->decode(base, rFalse, &eFalse);
            BoardPanelResult rOne;
            std::map<std::string, std::string> eOne;
            eOne[kBoolCases[i].key] = "1";
            kBoolCases[i].action->decode(base, rOne, &eOne);
            checkTrue(rOne.fields.size() >= 2u);
        }
    }

    // JSON capture physical-bounds / UBSan protection checks
    {
        // eff_cal GpuPi1B with seconds = 1e-10 (no int overflow in compressFractionByTen!)
        const Json in = capture_json::Parser(
            "{\"benchmark\":3,\"vendor\":0,\"cores\":8,\"freq_mhz\":5000,\"seconds\":1e-10}").parse();
        BoardPanelResult r;
        findPanelActionInTable(s08, "global", "r84-eff-eval")->decode(in, r, nullptr);
        checkTrue(r.error == 0);
        checkTrue(r.fields[0].display == "true");
    }
    {
        // diesense extreme freq_mhz / cooler_score / acdc_ll rejected cleanly with -ERANGE
        const Json in = capture_json::Parser(
            "{\"freq_mhz\":\"200000\",\"cooler_score\":\"1e20\",\"acdc_ll\":\"1e20\"}").parse();
        BoardPanelResult r;
        findPanelActionInTable(s08, "global", "r84-diesense-predict")->decode(in, r, nullptr);
        checkTrue(r.error == -ERANGE);
    }
    {
        // intelvf & intel_client JSON physical range guards reject 1e20 cleanly
        bool caughtVf = false;
        try {
            const Json badVf = capture_json::Parser("{\"ac_ll\":1e20,\"dc_ll\":1e20}").parse();
            BoardPanelResult r;
            findPanelActionInTable(s08, "global", "r84-intel-vf-sample")->decode(badVf, r, nullptr);
        } catch (const std::invalid_argument &) {
            caughtVf = true;
        }
        checkTrue(caughtVf);

        bool caughtClient = false;
        try {
            const Json badCl = capture_json::Parser("{\"loadline\":1e20}").parse();
            BoardPanelResult r;
            findPanelActionInTable(s08, "global", "r84-intel-client")->decode(badCl, r, nullptr);
        } catch (const std::invalid_argument &) {
            caughtClient = true;
        }
        checkTrue(caughtClient);
    }

    ++gScenarioGroups;
}

// ============================================================================
// Group 2: Shared Math, Scalers, EC Loadline & BUG S08-B1 (ADL Recursion)
// ============================================================================
void testGroup2MathScalersLoadlineAndB1() {
    // calculate_volt positive & OOB negative
    double val = 0.0;
    checkTrue(r84CalculateVolt({2.0, 3.0}, {10.0, 4.0, 5.0}, val) == 0);
    checkTrue(nearEq(val, 33.0));
    checkTrue(r84CalculateVolt({}, {42.5}, val) == 0);
    checkTrue(nearEq(val, 42.5));
    checkTrue(r84CalculateVolt({1.0, 2.0}, {10.0, 20.0}, val) == -EINVAL);

    // get_polyx degree 4 + F-04 cap (>16 returns empty without OOM)
    const std::vector<double> p4 = r84GetPolyX({2.0, 3.0}, 4);
    checkTrue(p4.size() == 8u);
    checkTrue(nearEq(p4[0], 2.0) && nearEq(p4[1], 3.0));
    checkTrue(nearEq(p4[2], 4.0) && nearEq(p4[3], 9.0));
    checkTrue(nearEq(p4[4], 8.0) && nearEq(p4[5], 27.0));
    checkTrue(nearEq(p4[6], 16.0) && nearEq(p4[7], 81.0));
    checkTrue(r84GetPolyX({2.0, 3.0}, 1000).empty());

    // scale, sortrows (F-04 NaN-safe rejection), sumrows, getoutput
    checkTrue(r84ScaleLinear(100, 10.0, 1.5) == 160);
    checkTrue(nearEq(r84SumRows({1.5, 2.5, 3.0}), 7.0));
    checkTrue(nearEq(r84SumRows({}), 0.0));

    std::vector<std::vector<double>> rows = {{3.0, 9.0}, {1.0, 5.0}, {2.0, 7.0}};
    checkTrue(r84SortRows(rows, 0u) == 0);
    checkTrue(nearEq(rows[0][0], 1.0) && nearEq(rows[2][0], 3.0));
    checkTrue(r84SortRows(rows, 5u) == -EINVAL);
    std::vector<std::vector<double>> nanRows = {{1.0}, {std::numeric_limits<double>::quiet_NaN()}, {2.0}};
    checkTrue(r84SortRows(nanRows, 0u) == -EINVAL);

    // getoutput: column 0 misses gate 1, column 1 matches all 3 gates
    std::vector<std::vector<double>> mat(8u, std::vector<double>(2u, 0.0));
    mat[0][0] = 50.0;  mat[1][0] = 200.0; // fails mat[1] < q[1] (200 < 100 false)
    mat[0][1] = 200.0; mat[1][1] = 50.0;
    mat[2][1] = 200.0; mat[3][1] = 50.0;
    mat[4][1] = 200.0; mat[5][1] = 50.0;
    mat[6][1] = 2.0;   mat[7][1] = 3.0;
    std::vector<std::vector<double>> q(8u, std::vector<double>(1u, 100.0));
    q[6][0] = 10.0;
    q[7][0] = 20.0;
    checkTrue(r84GetOutput(mat, q) == 80); // 2*10 + 3*20

    // get_scaler HEDT SKUs
    const R84CpuScalerInfo s10980 = r84GetScalerHedt("Intel Core i9-10980XE", 36);
    checkTrue(s10980.matchedKnownSku && s10980.gen == 4 && s10980.cores == 18 && s10980.baseMhz == 3800 && s10980.turboMhz == 4800);
    const R84CpuScalerInfo s9990 = r84GetScalerHedt("Intel Core i9-9990XE", 28);
    checkTrue(s9990.matchedKnownSku && s9990.baseMhz == 5000 && s9990.turboMhz == 5100);
    const R84CpuScalerInfo sEs10 = r84GetScalerHedt("Genuine Intel 0000", 20);
    checkTrue(sEs10.matchedKnownSku && sEs10.gen == 2 && sEs10.cores == 10 && sEs10.baseMhz == 3800);

    // BUG S08-B1: get_scaler_390 ADL infinite recursion guard vs replay witness
    const R84CpuScalerInfo adlSafe = r84GetScaler390("Intel Core i9-12900K", true, 24, R84S08S09Policy::SafeHardwareWrite);
    checkTrue(adlSafe.error == -ENOTSUP);
    checkTrue(adlSafe.adlRecursionGuarded == true);
    checkTrue(adlSafe.legacyAdlInfiniteRecursionWitnessed == false);

    const R84CpuScalerInfo adlReplay = r84GetScaler390("Intel Core i9-12900K", true, 24, R84S08S09Policy::FaithfulElfReplay);
    checkTrue(adlReplay.error == -ELOOP);
    checkTrue(adlReplay.legacyAdlInfiniteRecursionWitnessed == true);

    // Non-ADL get_scaler_390 verified SKUs
    const R84CpuScalerInfo s9900ks = r84GetScaler390("Intel Core i9-9900KS", false, 16);
    checkTrue(s9900ks.error == 0 && s9900ks.gen == 7 && s9900ks.cores == 8 && s9900ks.baseMhz == 5000 && s9900ks.turboMhz == 5000);
    const R84CpuScalerInfo s10900 = r84GetScaler390("Intel Core i9-10900K", false, 20);
    checkTrue(s10900.error == 0 && s10900.gen == 17 && s10900.cores == 10 && s10900.baseMhz == 4900 && s10900.turboMhz == 5300);

    // rd_ec_ll_comet jump table cases 0..8 + EC fault propagation
    MockEc ec;
    ec.setByte(0u, 0xf1u, 0x15u);
    checkTrue(nearEq(r84ReadEcLoadlineComet(2, &ec).mohm, 1.705)); // ladder A >0x14
    ec.setByte(0u, 0xf1u, 0x00u);
    checkTrue(r84ReadEcLoadlineComet(2, &ec).level == 8 && nearEq(r84ReadEcLoadlineComet(2, &ec).mohm, 0.0));
    ec.setByte(0u, 0xf1u, 0x9cu);
    checkTrue(r84ReadEcLoadlineComet(3, &ec).level == 2 && nearEq(r84ReadEcLoadlineComet(3, &ec).mohm, 1.475));
    ec.setByte(0u, 0xf1u, 0x3du);
    checkTrue(r84ReadEcLoadlineComet(4, &ec).level == 2 && nearEq(r84ReadEcLoadlineComet(4, &ec).mohm, 1.475));
    checkTrue(nearEq(r84ReadEcLoadlineComet(5, &ec, 4).mohm, 0.97));   // vrm6926 lvl 4
    checkTrue(nearEq(r84ReadEcLoadlineComet(6, &ec, 2).mohm, 0.585));  // vrm132 lvl 2
    checkTrue(nearEq(r84ReadEcLoadlineComet(7, &ec, 3).mohm, 1.09));   // vrm2960 lvl 3
    checkTrue(nearEq(r84ReadEcLoadlineComet(8, &ec, 2).mohm, 1.45));   // vrm2100 lvl 2
    checkTrue(r84ReadEcLoadlineComet(99, &ec).level == 4 && nearEq(r84ReadEcLoadlineComet(99, &ec).mohm, 0.99));
    ec.forceReadErr_ = -EIO;
    checkTrue(r84ReadEcLoadlineComet(2, &ec).error == -EIO);

    ++gScenarioGroups;
}

// ============================================================================
// Group 3: S08 Class 1 -- diesense + BUG S08-B2 (Empty c2 Mid-Range Halving)
// ============================================================================
void testGroup3DieSenseAndB2() {
    const R84DieSensePredictor safePred(R84S08S09Policy::SafeHardwareWrite);
    const R84DieSensePredictor replayPred(R84S08S09Policy::FaithfulElfReplay);

    // 1. Empty string defaults resolve to 5000/1250/0.99/0.99/10/2/163.0
    const R84DieSenseResult defSafe = safePred.predictFromStrings(R84DieSenseStringInputs());
    checkTrue(defSafe.status.error == 0);
    checkTrue(defSafe.resolvedInputs.freqMhz == 5000u);
    checkTrue(defSafe.resolvedInputs.vidMv == 1250u);
    checkTrue(nearEq(defSafe.resolvedInputs.acdcLoadlineMohm, 0.99));
    checkTrue(nearEq(defSafe.resolvedInputs.vrmLoadlineMohm, 0.99));
    checkTrue(defSafe.resolvedInputs.cores == 10u);
    checkTrue(defSafe.resolvedInputs.threadsPerCore == 2u);
    checkTrue(nearEq(defSafe.resolvedInputs.coolerScore, 163.0));
    checkTrue(defSafe.branchTaken == 2);
    checkTrue(defSafe.legacyEmptyC2HalvingWitnessed == false);
    checkTrue(defSafe.formattedOutput.find("Predicted Die Sense Voltage\n@ Heavy Non AVX Prime95") != std::string::npos);

    // 2. BUG S08-B2 mutation check: FaithfulElfReplay passes empty vector to c2 -> halves r1!
    const R84DieSenseResult defReplay = replayPred.predictFromStrings(R84DieSenseStringInputs());
    checkTrue(defReplay.status.error == 0);
    checkTrue(defReplay.branchTaken == 2);
    checkTrue(defReplay.legacyEmptyC2HalvingWitnessed == true);
    checkTrue(nearEq(defReplay.r2Poly, r84DieSenseC2()[0], 1e-4));
    checkTrue(defReplay.predictedCurrentA == (defReplay.r1Linear >> 1));
    // SafeHardwareWrite populated poly4 so r2Poly != c2[0] and predictedCurrentA != halved r1!
    checkTrue(!nearEq(defSafe.r2Poly, defReplay.r2Poly, 1.0));
    checkTrue(defSafe.predictedCurrentA > defReplay.predictedCurrentA);

    // 3. Branch 1 (freq <= 4499) & Branch 3 (freq > 5200) & I >= 5 floor
    R84DieSenseInputs lowFreq;
    lowFreq.freqMhz = 4200u;
    const R84DieSenseResult rLow = safePred.predict(lowFreq);
    checkTrue(rLow.branchTaken == 1 && rLow.predictedCurrentA >= 5);

    R84DieSenseInputs highFreq;
    highFreq.freqMhz = 5400u;
    highFreq.acdcLoadlineMohm = 0.50;
    highFreq.vrmLoadlineMohm = 1.10;
    const R84DieSenseResult rHigh = safePred.predict(highFreq);
    checkTrue(rHigh.branchTaken == 3 && rHigh.predictedCurrentA == rHigh.r1Linear);
    const int expectedDie = static_cast<int>(1250.0 - 1.10 * rHigh.predictedCurrentA + 0.50 * rHigh.predictedCurrentA);
    checkTrue(rHigh.predictedDieSenseMv == expectedDie);

    R84DieSenseInputs floorIn;
    floorIn.freqMhz = 1000u;
    floorIn.cores = 1u;
    floorIn.threadsPerCore = 1u;
    floorIn.coolerScore = 400.0;
    const R84DieSenseResult rFloor = safePred.predict(floorIn);
    checkTrue(rFloor.predictedCurrentA == 5 && rFloor.currentFloorApplied == true);

    // Invalid string & F-11 negative loadline mOhm rejected
    R84DieSenseStringInputs bad;
    bad.freqMhz = "abc";
    checkTrue(safePred.predictFromStrings(bad).status.error == -EINVAL);

    R84DieSenseInputs negAc;
    negAc.acdcLoadlineMohm = -0.25;
    checkTrue(safePred.predict(negAc).status.error == -ERANGE);
    R84DieSenseInputs negVrm;
    negVrm.vrmLoadlineMohm = -0.5;
    checkTrue(safePred.predict(negVrm).status.error == -ERANGE);

    ++gScenarioGroups;
}

// ============================================================================
// Group 4: S08 Class 2 -- eff_cal (All 10 Benchmarks) + BUG S08-B3 (freq == 0)
// ============================================================================
void testGroup4EffCalAndB3() {
    const R84EffEvaluator safeEval(R84S08S09Policy::SafeHardwareWrite);
    const R84EffEvaluator replayEval(R84S08S09Policy::FaithfulElfReplay);

    checkTrue(r84EffBenchmarkNames().size() == 10u);
    checkTrue(r84EffWPrime1024mLongCoefs().size() == 18u);

    // Verify ALL 10 Intel benchmarks (0..9) produce exact finite efficiencies ~1.0
    struct BenchCase {
        R84EffBenchmark b;
        unsigned cores;
        unsigned freq;
        double score;
        double sec;
        double lo;
        double hi;
    };
    const BenchCase cases[] = {
        {R84EffBenchmark::CinebenchR11_5,  8u, 5000u, 24.0,    0.0,  0.85, 1.15}, // <0.0011 branch
        {R84EffBenchmark::CinebenchR11_5,  2u, 4000u, 12.0,    0.0,  0.50, 2.50}, // >=0.0011 branch
        {R84EffBenchmark::CinebenchR15,    8u, 5000u, 2300.0,  0.0,  0.85, 1.15}, // >0.02 branch
        {R84EffBenchmark::CinebenchR15,    8u, 5000u, 600.0,   0.0,  0.00, 2.00}, // <=0.02 branch
        {R84EffBenchmark::Geekbench3Multi, 8u, 5000u, 40000.0, 0.0,  0.90, 1.15},
        {R84EffBenchmark::GpuPi1B,         8u, 5000u, 0.0,   130.0,  0.80, 1.25},
        {R84EffBenchmark::PiFast,          1u, 5000u, 0.0,    12.74, 0.99, 1.01},
        {R84EffBenchmark::SuperPi1M,       1u, 5000u, 0.0,     7.18, 0.99, 1.01},
        {R84EffBenchmark::SuperPi32M,      1u, 5000u, 0.0,   368.0,  0.99, 1.01},
        {R84EffBenchmark::WPrime32M,       8u, 5000u, 0.0,     2.0,  0.95, 1.10}, // long branch (1/F <= 0.00031)
        {R84EffBenchmark::WPrime32M,       2u, 3100u, 0.0,     4.0,  0.30, 0.50}, // short branch (1/F > 0.00031)
        {R84EffBenchmark::WPrime1024M,     8u, 5000u, 0.0,    65.0,  0.95, 1.10}, // long 18-coef branch
        {R84EffBenchmark::WPrime1024M,     8u, 7000u, 0.0,    20.0,  1.50, 2.50}, // short 10-coef branch
        {R84EffBenchmark::X265_4K,         8u, 5000u, 20.0,    0.0,  0.95, 1.10}, // <=0.0008 branch
        {R84EffBenchmark::X265_4K,         4u, 4000u, 16.0,    0.0,  0.50, 2.50}  // >0.0008 branch
    };
    for (std::size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        R84EffInputs in;
        in.benchmark = cases[i].b;
        in.vendor = R84EffVendor::Intel;
        in.cores = cases[i].cores;
        in.freqMhz = cases[i].freq;
        in.hasCoresField = true;
        in.hasFreqField = true;
        if (r84EffIsTimeBased(cases[i].b)) {
            in.seconds = cases[i].sec;
            in.hasSecondsField = true;
        } else {
            in.score = cases[i].score;
            in.hasScoreField = true;
        }
        const R84EffResult r = safeEval.evaluate(in);
        checkTrue(r.status.error == 0);
        checkTrue(r.computed == true);
        checkTrue(std::isfinite(r.efficiency));
        checkTrue(r.efficiency >= cases[i].lo && r.efficiency <= cases[i].hi);
        checkTrue(r.formattedOutput.find("Efficiency is ") == 0u);
    }

    // AMD vendor early no-op return
    {
        R84EffInputs amdIn;
        amdIn.benchmark = R84EffBenchmark::SuperPi1M;
        amdIn.vendor = R84EffVendor::Amd;
        amdIn.freqMhz = 5000u;
        amdIn.seconds = 7.18;
        amdIn.hasSecondsField = true;
        const R84EffResult r = safeEval.evaluate(amdIn);
        checkTrue(r.status.error == 0);
        checkTrue(r.computed == false);
        checkTrue(r.amdUnimplementedNoOp == true);
        checkTrue(r.formattedOutput.empty());
    }

    // BUG S08-B3 mutation check: freq == 0 guarded in SafeHardwareWrite vs witnessed in Replay
    {
        R84EffInputs zeroFreq;
        zeroFreq.benchmark = R84EffBenchmark::SuperPi1M;
        zeroFreq.vendor = R84EffVendor::Intel;
        zeroFreq.freqMhz = 0u;
        zeroFreq.seconds = 7.18;
        zeroFreq.hasSecondsField = true;

        const R84EffResult rs = safeEval.evaluate(zeroFreq);
        checkTrue(rs.status.error == -EINVAL);
        checkTrue(rs.zeroFreqGuarded == true);
        checkTrue(rs.status.showsDialog == true);
        checkTrue(rs.status.dialogTitle == "Error" && rs.status.dialogText == "Missing Param!");

        const R84EffResult rr = replayEval.evaluate(zeroFreq);
        checkTrue(rr.status.error == -EDOM);
        checkTrue(rr.legacyZeroFreqUnguardedWitnessed == true);
    }

    // BUG-C5: CinebenchR11_5 x87 long double tie-break at exact 44 / (8 * 5000) == 0.0011
    {
        R84EffInputs tieIn;
        tieIn.benchmark = R84EffBenchmark::CinebenchR11_5;
        tieIn.vendor = R84EffVendor::Intel;
        tieIn.cores = 8u;
        tieIn.freqMhz = 5000u;
        tieIn.score = 44.0;
        tieIn.hasCoresField = true;
        tieIn.hasFreqField = true;
        tieIn.hasScoreField = true;
        const R84EffResult rTie = safeEval.evaluate(tieIn);
        checkTrue(rTie.status.error == 0 && rTie.computed);
        checkTrue(nearEq(rTie.efficiency, 1.383931, 1e-4)); // kCoefsA branch, NOT 1.77944!
    }

    // D12-L2: Missing freq field on score-based benchmark rejected in BOTH Safe and Replay
    {
        R84EffInputs noFreq;
        noFreq.benchmark = R84EffBenchmark::CinebenchR15;
        noFreq.vendor = R84EffVendor::Intel;
        noFreq.cores = 8u;
        noFreq.freqMhz = 5000u;
        noFreq.score = 2300.0;
        noFreq.hasCoresField = true;
        noFreq.hasFreqField = false;
        noFreq.hasScoreField = true;
        const R84EffResult rSafeMissing = safeEval.evaluate(noFreq);
        checkTrue(rSafeMissing.status.error == -EINVAL && rSafeMissing.status.dialogText == "Missing Param!");
        const R84EffResult rRepMissing = replayEval.evaluate(noFreq);
        checkTrue(rRepMissing.status.error == -EINVAL && rRepMissing.status.dialogText == "Missing Param!");
    }

    ++gScenarioGroups;
}

// ============================================================================
// Group 5: S08 Class 3 -- intelvf + BUG S08-B4 (Domain 5) & BUG S08-B5 (Stack Acc)
// ============================================================================
void testGroup5IntelVfAndB4B5() {
    // 1. SafeHardwareWrite ADL path: domain-5 restored to 0x80000511, acc zero-init
    {
        MockLowLevelBus bus;
        MockEc ec;
        ec.setByte(4u, 5u, 1u); // Triggers EC bank 4 off 3 clear & restore
        ScriptedSampler sampler(1180, 120);
        R84IntelVfConfig cfg;
        cfg.isAdl = true;
        cfg.legacyUninitStackSeed = 250;

        R84IntelVfController ctl(bus, &ec, sampler, cfg, R84S08S09Policy::SafeHardwareWrite);
        const R84IntelVfPlotResult nonAvx = ctl.plotCurve(false);
        checkTrue(nonAvx.status.error == 0);
        checkTrue(nonAvx.totalVirtualDelayUs == 16008000u); // 2*8.0s + 8ms
        checkTrue(nonAvx.pass1.usedAdlPath && nonAvx.pass2.usedAdlPath);
        checkTrue(nonAvx.pass1.scaler390AdlGuarded == true);
        checkTrue(nonAvx.pass1.features14.size() == 14u);
        checkTrue(nearEq(nonAvx.pass1.features14[5], cfg.coolerScore));
        checkTrue(nearEq(nonAvx.pass1.features14[6], static_cast<double>(cfg.pCoreCount)));
        // S08-B4 fix verified on live mock MSR state!
        checkTrue(nonAvx.pass2.restoredDomain5Cmd == 0x80000511u);
        checkTrue(nonAvx.pass2.domain5RestoredIntact == true);
        checkTrue(nonAvx.pass2.legacyDomain5RestoreCorruptedWitnessed == false);
        checkTrue(bus.domain5_ == 0x55667788u); // Intact!
        checkTrue(bus.domain0_ == 0x11223344u);
        checkTrue(bus.domain2_ == 0x99aabbccu);
        checkTrue(bus.misc18_ == 0x00000003u);

        // S08-B5 + D12-M1 fix verified: 16 points 4000..5500, non-flat per-frequency diesense
        // current regression, no runaway carryover, seed-independent!
        checkTrue(nonAvx.curve.size() == 16u);
        checkTrue(nonAvx.curve.front().freqMhz == 4000 && nonAvx.curve.back().freqMhz == 5500);
        checkTrue(nonAvx.legacyUninitStackAccWitnessed == false);
        checkTrue(nonAvx.curve[0].vidMv != nonAvx.curve[15].vidMv);

        // AVX adds +20 mV cleanly
        const R84IntelVfPlotResult avx = ctl.plotCurve(true);
        checkTrue(avx.status.error == 0 && avx.curve.size() == 16u);
        checkTrue(avx.curve[0].vidMv == nonAvx.curve[0].vidMv + 20);

        // Changing uninit seed MUST NOT affect SafeHardwareWrite output!
        MockLowLevelBus bus2;
        MockEc ec2;
        ec2.setByte(4u, 5u, 1u);
        ScriptedSampler sampler2(1180, 120);
        cfg.legacyUninitStackSeed = 999;
        R84IntelVfController ctl2(bus2, &ec2, sampler2, cfg, R84S08S09Policy::SafeHardwareWrite);
        const R84IntelVfPlotResult nonAvx2 = ctl2.plotCurve(false);
        checkTrue(nonAvx2.curve[0].vidMv == nonAvx.curve[0].vidMv);
        checkTrue(nonAvx2.curve[15].vidMv == nonAvx.curve[15].vidMv);
    }

    // 2. FaithfulElfReplay mutation check: witnesses BOTH S08-B4 (corrupted domain 5) & S08-B5 (uninit stack carryover)
    {
        MockLowLevelBus bus;
        MockEc ec;
        ec.setByte(4u, 5u, 1u);
        ScriptedSampler sampler(1180, 120);
        R84IntelVfConfig cfg;
        cfg.isAdl = true;
        cfg.legacyUninitStackSeed = 250;

        R84IntelVfController ctl(bus, &ec, sampler, cfg, R84S08S09Policy::FaithfulElfReplay);
        const R84IntelVfPlotResult rep = ctl.plotCurve(false);
        checkTrue(rep.status.error == 0);
        checkTrue(rep.pass2.restoredDomain5Cmd == 0x80000011u);
        checkTrue(rep.pass2.domain5RestoredIntact == false);
        checkTrue(rep.pass2.legacyDomain5RestoreCorruptedWitnessed == true);
        // Domain 5 was left CLEARED (corrupted!) while domain 0 was overwritten properly
        checkTrue(bus.domain5_ == (0x55667788u & 0xffe000ffu));
        checkTrue(bus.domain0_ == 0x11223344u);
        // S08-B5 carryover balloons across 16 steps!
        checkTrue(rep.legacyUninitStackAccWitnessed == true);
        checkTrue(rep.curve[15].vidMv > rep.curve[0].vidMv + 5000);
    }

    // 3. Pre-ADL (get_items) path: D12-H1 isit_adl() guard (ZERO Domain 5 read/write!) + features14
    {
        MockLowLevelBus bus;
        MockEc ec;
        ec.setByte(0u, 0xf1u, 0x0eu); // Ladder A -> level 2 (1.485 MOhm)
        ec.setByte(4u, 5u, 1u);
        ScriptedSampler sampler(1150, 90);
        R84IntelVfConfig cfg;
        cfg.isAdl = false;
        cfg.brandString = "Intel Core i9-10900K";
        cfg.vrmType = 1; // Remapped to 2
        cfg.coolerScore = 175.0;
        cfg.pCoreCount = 10;
        R84IntelVfController ctl(bus, &ec, sampler, cfg, R84S08S09Policy::SafeHardwareWrite);
        const R84IntelVfSampleTrace tr = ctl.runSamplePass();
        checkTrue(tr.error == 0);
        checkTrue(tr.usedAdlPath == false);
        checkTrue(tr.baseFreqMhz == 4900);
        checkTrue(tr.vrmLevel == 2 && nearEq(tr.vrmLlMohm, 1.485));
        checkTrue(tr.restoredDomain5Cmd == 0u && tr.domain5RestoredIntact == true);
        checkTrue(bus.domain5_ == 0x55667788u);
        for (const auto &w : bus.msrWrites_) {
            if (w.reg == 0x150u) {
                const std::uint32_t cmd = static_cast<std::uint32_t>(w.value >> 32u);
                checkTrue(cmd != 0x80000510u && cmd != 0x80000511u); // D12-H1: NO Domain 5 on pre-ADL!
            }
        }
        checkTrue(tr.features14.size() == 14u);
        checkTrue(nearEq(tr.features14[5], 175.0) && nearEq(tr.features14[6], 10.0));
    }

    ++gScenarioGroups;
}

// ============================================================================
// Group 6: S08 Class 4 -- hedt_query + BUG S08-B6 (HEDT_EQ/ Prefix) & Write Arm
// ============================================================================
void testGroup6HedtQueryAndB6() {
    checkTrue(r84HedtScalerItems().size() == 21u);
    checkTrue(std::string(r84HedtScalerItems()[0]) == "No Scaler");
    checkTrue(std::string(r84HedtScalerItems()[20]) == "10980");

    // Board cooler selector exact verification
    checkTrue(r84HedtSelectCoolerBoard("ROG RAMPAGE VI EXTREME OMEGA") == 0);
    checkTrue(r84HedtSelectCoolerBoard("ROG RAMPAGE VI EXTREME EDITION") == 0);
    checkTrue(r84HedtSelectCoolerBoard("ROG RAMPAGE VI EXTREME ENCORE") == 1);
    checkTrue(r84HedtSelectCoolerBoard("ROG RAMPAGE VII APEX") == 1);
    checkTrue(r84HedtSelectCoolerBoard("PRIME X299-DELUXE II") == 2);

    // BUG S08-B6 mutation check: StrictHedtCsvSource rejects unprefixed paths with -ENOENT!
    StrictHedtCsvSource csv;
    MockLowLevelBus bus;
    R84HedtQueryInputs in;
    in.targetFreqMhz = 4600;
    in.coolerScore = 170;
    in.numberCores = 18;
    in.worstCoreVidMv = 1180;

    // SafeHardwareWrite prepends "HEDT_EQ/" -> succeeds on BOTH class 1 (ENCO) & class 2 (PRIME)!
    {
        R84HedtQueryController safeCtl(csv, &bus, R84S08S09Policy::SafeHardwareWrite);
        const R84HedtOutputsResult rEnco = safeCtl.getOutputs(in, "ROG RAMPAGE VI EXTREME ENCORE");
        checkTrue(rEnco.status.error == 0);
        checkTrue(rEnco.coolerCsvRequested == "HEDT_EQ/cooler_R7e.csv");
        checkTrue(rEnco.legacyMissingHedtEqPrefixWitnessed == false);
        checkTrue(rEnco.maxNonAvxMhz == 4600);
        checkTrue(rEnco.maxAvxMhz == 4140);
        checkTrue(rEnco.formattedOutput.find("Max-Non AVX Frequency is 4600MHz.") != std::string::npos);

        const R84HedtOutputsResult rPrime = safeCtl.getOutputs(in, "PRIME X299-DELUXE");
        checkTrue(rPrime.status.error == 0);
        checkTrue(rPrime.coolerCsvRequested == "HEDT_EQ/cooler_strix.csv");
        // D12-C2 + SA-04: SP from SP.csv (25 * 4000 / 1180 = 84 in Safe float div vs 25 * 3 = 75 in Replay trunc!)
        checkTrue(rPrime.spScore == 84);
        // D12-C2: scalerIndex 20 applies row [4,5] (+50) to allcore and row [6,7] (+20) to V!
        R84HedtQueryInputs scaledIn = in;
        scaledIn.scalerIndex = 20;
        scaledIn.coolerScore = 0; // Triggers coolerMat evaluation (4000 * 0.04 = 160)!
        const R84HedtOutputsResult rScaled = safeCtl.getOutputs(scaledIn, "ROG RAMPAGE VI EXTREME ENCORE");
        checkTrue(rScaled.status.error == 0);
        checkTrue(rScaled.resolvedCoolerScore == 160);
        checkTrue(rScaled.maxNonAvxMhz == 4650); // 4600 + 50
        checkTrue(rScaled.maxAvxMhz == 4040);    // 4140 - 100
        checkTrue(rScaled.targetVoltageMv == rEnco.targetVoltageMv + 20);

        // 15-point VF sweep (4000..5400 MHz) + scaler [6,7]
        const R84HedtVfCurveResult vf = safeCtl.checkVfs(in, "PRIME X299-DELUXE");
        checkTrue(vf.status.error == 0 && vf.vfPoints.size() == 15u);
        checkTrue(vf.vfPoints.front().first == 4000 && vf.vfPoints.back().first == 5400);
        checkTrue(vf.formattedOutput.find("Cooler is 170") != std::string::npos);
        const R84HedtVfCurveResult vfScaled = safeCtl.checkVfs(scaledIn, "PRIME X299-DELUXE");
        checkTrue(vfScaled.status.error == 0 && vfScaled.coolerScore == 160);
        checkTrue(vfScaled.vfPoints.front().second == vf.vfPoints.front().second + 20);

        // Clear displays
        std::string d1 = "abc", d2 = "def";
        safeCtl.clearDisplays(d1, d2);
        checkTrue(d1.empty() && d2.empty());

        // Mode 0 (Predict): D12-H3 newline-delimited vid.csv + SP from SP.csv
        R84HedtX2999Context ctx;
        ctx.moboName = "ROG RAMPAGE VI EXTREME ENCORE";
        ctx.cpuBrand = "Intel Core i9-10980XE";
        ctx.logicalCpus = 36;
        ctx.coreCount = 18;
        ctx.coreVidsMv = {1120, 1140, 1160};
        const R84HedtX2999Result m0 = safeCtl.runX2999(R84HedtX2999Mode::Predict, in, ctx, false);
        checkTrue(m0.status.error == 0 && m0.vidCsvWritten == true);
        checkTrue(m0.spScore == 84);
        checkTrue(csv.writtenFiles_["vid.csv"] == "1120\n1140\n1160\n");
        checkTrue(m0.outputDisplay.find("VID of CPU written to vid.csv") != std::string::npos);
        checkTrue(m0.outputDisplay.find("-------------Prediction---------------") != std::string::npos);

        // Mode 1 (ReadAndSet): BLOCKED unless explicitly armed!
        const std::size_t writesBefore = bus.msrWrites_.size();
        const R84HedtX2999Result m1Blocked = safeCtl.runX2999(R84HedtX2999Mode::ReadAndSet, in, ctx, false);
        checkTrue(m1Blocked.status.error == -EPERM && m1Blocked.writeBlockedBySafeGuard == true);
        checkTrue(bus.msrWrites_.size() == writesBefore);

        // Mode 1 (ReadAndSet) ARMED: D12-C1 writes tiered MSR 0x1AD + shifted AVX2 (<<5) MSR 0x150, NEVER 0x1AE!
        struct MockPerCoreSink final : public R84HedtPerCoreSink {
            int throttleDown() override { ++throttles; return 0; }
            int enablePerCoreOverride() override { ++enables; return 0; }
            int setPowerLimit() override { ++plims; return 0; }
            int setIccMax() override { ++iccs; return 0; }
            int writeCoreVoltage(int c, int, int) override { voltCores.push_back(c); return 0; }
            int writeCoreRatio(int c, int) override { ratioCores.push_back(c); return 0; }
            int writeCoreToAdapt(int c) override { adaptCores.push_back(c); return 0; }
            int throttles = 0, enables = 0, plims = 0, iccs = 0;
            std::vector<int> voltCores, ratioCores, adaptCores;
        } pcSink;
        safeCtl.setPerCoreSink(&pcSink);
        bus.msrWrites_.clear();
        const R84HedtX2999Result m1Armed = safeCtl.runX2999(R84HedtX2999Mode::ReadAndSet, in, ctx, true);
        checkTrue(m1Armed.status.error == 0 && m1Armed.wroteMsr1Ad && !m1Armed.wroteMsr1Ae);
        checkTrue(m1Armed.hwWritesPerformed == 2u && bus.msrWrites_.size() == 2u);
        checkTrue(bus.msrWrites_[0].reg == 0x1ADu);
        checkTrue(static_cast<int>(bus.msrWrites_[0].value & 0xffu) == m1Armed.ratio2Core);
        checkTrue(static_cast<int>((bus.msrWrites_[0].value >> 8u) & 0xffu) == m1Armed.ratio4Core);
        checkTrue(static_cast<int>((bus.msrWrites_[0].value >> 16u) & 0xffu) == m1Armed.ratio8Core);
        checkTrue(static_cast<int>((bus.msrWrites_[0].value >> 24u) & 0xffu) == m1Armed.ratioAllCore);
        checkTrue(bus.msrWrites_[1].reg == 0x150u);
        checkTrue((bus.msrWrites_[1].value >> 32u) == 0x8000001bu);
        checkTrue((bus.msrWrites_[1].value & 0xffffffffu) ==
                  static_cast<std::uint64_t>((m1Armed.predictedAvxOffset & 0x1f) << 5u));
        checkTrue(pcSink.throttles == 1 && pcSink.enables == 1 && pcSink.plims == 1 && pcSink.iccs == 1);
        checkTrue(pcSink.voltCores.size() == 3u && pcSink.adaptCores.size() == 3u);
        safeCtl.setPerCoreSink(nullptr);

        // Mode 2 (CheckBios): D12-C3 exact 21 Intel X299 CPU brand SKUs + "0000" ES
        checkTrue(r84HedtExpectedBiosRecog("Intel Core i7-7800X") == 0x01u);
        checkTrue(r84HedtExpectedBiosRecog("Intel Core i9-7980XE") == 0x07u);
        checkTrue(r84HedtExpectedBiosRecog("Intel Core i9-9990XE") == 0x11u);
        checkTrue(r84HedtExpectedBiosRecog("Intel Core i9-9820X") == 0x0fu);
        checkTrue(r84HedtExpectedBiosRecog("Intel Core i9-10980XE") == 0x10u);
        checkTrue(r84HedtExpectedBiosRecog("Intel Core i9-10960X") == 0x14u);
        checkTrue(r84HedtExpectedBiosRecog("Genuine Intel 0000", 20) == 0x15u);
        checkTrue(r84HedtExpectedBiosRecog("Genuine Intel 0000", 36) == 0x16u);

        ctx.ecRam45Actual = r84HedtExpectedBiosRecog(ctx.cpuBrand, ctx.logicalCpus);
        checkTrue(ctx.ecRam45Actual == 0x10u);
        const R84HedtX2999Result m2Ok = safeCtl.runX2999(R84HedtX2999Mode::CheckBios, in, ctx);
        checkTrue(m2Ok.status.error == 0 && m2Ok.biosEcRam45Match == true);
        checkTrue(m2Ok.biosAuditDisplay.find("BIOS is correct in ECRAM 45.") != std::string::npos);

        ctx.ecRam45Actual = 0x99u;
        const R84HedtX2999Result m2Bad = safeCtl.runX2999(R84HedtX2999Mode::CheckBios, in, ctx);
        checkTrue(m2Bad.status.error == 0 && m2Bad.biosEcRam45Match == false);
        checkTrue(m2Bad.biosAuditDisplay.find("BIOS is WRONG in ECRAM 45!!!") != std::string::npos);
    }

    // FaithfulElfReplay omits "HEDT_EQ/" on PRIME/ENCO -> fails -ENOENT, witnesses S08-B6;
    // on class 0 (OMEGA -> HEDT_EQ/cooler.csv) verifies SA-04 Replay idiv truncation!
    {
        R84HedtQueryController replayCtl(csv, &bus, R84S08S09Policy::FaithfulElfReplay);
        const R84HedtOutputsResult rBug = replayCtl.getOutputs(in, "PRIME X299-DELUXE");
        checkTrue(rBug.status.error == -ENOENT);
        checkTrue(rBug.coolerCsvRequested == "cooler_strix.csv");
        checkTrue(rBug.legacyMissingHedtEqPrefixWitnessed == true);

        const R84HedtOutputsResult rTrunc = replayCtl.getOutputs(in, "ROG RAMPAGE VI EXTREME OMEGA");
        checkTrue(rTrunc.status.error == 0 && rTrunc.spScore == 75); // trunc(4000/1180)=3 * 25 = 75!
    }

    ++gScenarioGroups;
}

// ============================================================================
// Group 7: S08 Class 5 -- intel_client (AMD Gate, 12 Matrices, Empty Mean, Plot Guard)
// ============================================================================
void testGroup7IntelClient() {
    // 1. sortit empty-vector NaN guard vs normal mean (does NOT sort!)
    {
        const R84IntelClientMeanResult safeEmpty = r84IntelClientSortit({}, R84S08S09Policy::SafeHardwareWrite);
        checkTrue(safeEmpty.error == -ENODATA);
        checkTrue(safeEmpty.emptyMeanGuarded == true);
        checkTrue(std::isfinite(safeEmpty.nonAvxMean) && std::isfinite(safeEmpty.avxMean));

        const R84IntelClientMeanResult repEmpty = r84IntelClientSortit({}, R84S08S09Policy::FaithfulElfReplay);
        checkTrue(repEmpty.error == -EDOM && repEmpty.legacyEmptyMeanNanWitnessed == true);

        const std::vector<double> vids = {1300.0, 1100.0, 1200.0};
        const R84IntelClientMeanResult m = r84IntelClientSortit(vids);
        checkTrue(m.error == 0 && nearEq(m.nonAvxMean, 1200.0) && nearEq(m.avxMean, 1220.0));
        checkTrue(nearEq(vids[0], 1300.0)); // Input order preserved
    }

    // 2. AMD host rejection gate ("Error", "Not Supported!")
    {
        MockLowLevelBus bus;
        ScriptedSampler sampler(1200, 80);
        R84IntelClientConfig cfg;
        cfg.isAmd = true;
        R84IntelClientController ctl(bus, sampler, cfg);
        const R84IntelClientGetResult g = ctl.runGet();
        checkTrue(g.status.error == -ENOTSUP && g.amdRejected == true);
        checkTrue(g.status.showsDialog && g.status.dialogTitle == "Error" && g.status.dialogText == "Not Supported!");
    }

    // 3. "Run Get First!" plot guard -> then runGet() -> then successful 3-curve plot!
    {
        MockLowLevelBus bus;
        ScriptedSampler sampler(1210, 80);
        R84IntelClientConfig cfg;
        cfg.isAmd = false;
        cfg.sampleCount = 100u;
        R84IntelClientController ctl(bus, sampler, cfg);
        checkTrue(ctl.matrixCount() == 12u);

        const R84IntelClientPlotResult before = ctl.requestPlot();
        checkTrue(before.status.error == -EAGAIN);
        checkTrue(before.runGetFirstTriggered == true);
        checkTrue(before.status.showsDialog && before.status.dialogTitle == "Error" &&
                  before.status.dialogText == "Run Get First!");

        const R84IntelClientGetResult g = ctl.runGet();
        checkTrue(g.status.error == 0);
        checkTrue(g.virtualDelayUs == 300000u); // 100ms + 100*2ms
        checkTrue(ctl.vidSamples().size() == 100u);
        checkTrue(g.curveNonAvx.size() == 15u && g.curveAvx.size() == 15u && g.curveCache.size() == 15u);
        checkTrue(g.formattedSummary.find("3core Freq") != std::string::npos);
        checkTrue(g.formattedSummary.find("Max Non AVX") != std::string::npos);
        checkTrue(g.formattedSummary.find("Max AVX") != std::string::npos);
        checkTrue(g.formattedSummary.find("Max Cache") != std::string::npos);
        checkTrue(g.formattedSummary.find("ACLO") != std::string::npos);

        const R84IntelClientPlotResult after = ctl.requestPlot();
        checkTrue(after.status.error == 0 && after.runGetFirstTriggered == false);
        checkTrue(after.curves.size() == 3u && after.labels.size() == 6u);
        checkTrue(after.labels[0] == "Predicted VMin" && after.labels[3] == "Non-AVX" &&
                  after.labels[4] == "AVX" && after.labels[5] == "Cache");
        checkTrue(nearEq(after.axisBounds[0][0], 3800.0) && nearEq(after.axisBounds[0][1], 5700.0));
        checkTrue(nearEq(after.axisBounds[0][2], 400.0) && nearEq(after.axisBounds[0][3], 2000.0));

        // SA-05: Default-constructed R84IntelClientPlotResult has zero-initialized axisBounds
        const R84IntelClientPlotResult defPlot;
        checkTrue(nearEq(defPlot.axisBounds[0][0], 0.0) && nearEq(defPlot.axisBounds[2][3], 0.0));
    }

    // 4. D12-H2: 37-row ELF q[] layout + direct r84GetOutput without % 600 + "0000" ES 625.0 suffix
    {
        MockLowLevelBus bus;
        ScriptedSampler sampler(1200, 80);
        R84IntelClientConfig cfg;
        cfg.isAmd = false;
        cfg.brandString = "Genuine Intel 0000";
        cfg.sampleCount = 4u;
        R84IntelClientController ctl(bus, sampler, cfg);

        std::vector<std::vector<double>> m3(37u, std::vector<double>(1u, 0.0));
        m3[0][0] = 100000.0; m3[1][0] = -100000.0;
        m3[2][0] = 100000.0; m3[3][0] = -100000.0;
        m3[4][0] = 100000.0; m3[5][0] = -100000.0;
        m3[33][0] = 8.0; // q[33] == 625.0 for "0000" ES -> 8 * 625 = 5000 MHz!
        checkTrue(ctl.setMatrix(3u, m3) == 0);
        const R84IntelClientGetResult g = ctl.runGet();
        checkTrue(g.status.error == 0 && g.maxNonAvxMhz == 5000);
    }

    ++gScenarioGroups;
}

// ============================================================================
// Group 8: S09 Packet Codec (Opcodes 0..3) + BUG S09-B5 & BUG S09-B6
// ============================================================================
void testGroup8BtPacketCodecAndB5B6() {
    // 1. Opcode 0 (7,724 B / 0x1e2c) AMD & Intel round-trips + VRM rail probe & <= 19 cap
    {
        R8BtCpuTopology topo;
        topo.logicalCores = 32u;
        topo.physicalCores = 16u;
        topo.amdCcdCount = 2u;
        topo.amdCcxCount = 2u;
        topo.coreIds[0] = 0u;
        topo.coreIds[15] = 15u;
        topo.coreIds[511] = 0x12345678u;
        topo.isSmt[1] = 1u;
        topo.groupCount = 1u;
        topo.socketCount = 1u;
        topo.groupMap[15] = 3u;
        topo.numGroups = 1u;
        topo.pcoreMap[0] = 1u;
        topo.ecoreMap[511] = 0xdeadbeefu;
        topo.isAmd = true;
        topo.amdFlags = {{1u, 0u, 0u, 0u, 0u, 1u}};
        topo.intelFlags = {{1u, 1u, 1u, 1u, 1u}}; // Must be zeroed on wire when isAmd == true!
        topo.vrmPresent = 1u;
        topo.vrmRailCount = 25u; // Exceeds 19 -> capped to 19

        R8BtCodecDiagnostics diag;
        const std::vector<std::uint8_t> pkt = encodeBtProcessorCoresPacket(
            topo, R84S08S09Policy::SafeHardwareWrite, &diag);
        checkTrue(pkt.size() == 7724u);
        checkTrue(pkt.size() == 0x1e2cu);
        checkTrue(diag.railCountCapped == true);
        checkTrue(pkt[0x1e1eu] == 1u);
        checkTrue(pkt[0x1e1fu] == 1u && pkt[0x1e24u] == 1u);
        checkTrue(pkt[0x1e25u] == 0u && pkt[0x1e29u] == 0u); // Intel flags cleared
        checkTrue(pkt[0x1e2bu] == 19u);

        R8BtCpuTopology dec;
        checkTrue(decodeBtProcessorCoresPacket(pkt, dec) == 0);
        checkTrue(dec.logicalCores == 32u && dec.physicalCores == 16u);
        checkTrue(dec.amdCcdCount == 2u && dec.amdCcxCount == 2u);
        checkTrue(dec.coreIds[511] == 0x12345678u && dec.ecoreMap[511] == 0xdeadbeefu);
        checkTrue(dec.isAmd == true && dec.vrmRailCount == 19u);

        // VRM rail probe helper (ecRamFf == 4 vs != 4, 24 valid rails Safe=19 vs Replay=0)
        std::vector<std::uint16_t> temps24(24u, 45u);
        checkTrue(r84BtProbeVrmRailCount(0u, temps24) == 0u);
        checkTrue(r84BtProbeVrmRailCount(4u, temps24, R84S08S09Policy::SafeHardwareWrite) == 19u);
        checkTrue(r84BtProbeVrmRailCount(4u, temps24, R84S08S09Policy::FaithfulElfReplay) == 0u);
        std::vector<std::uint16_t> tempsStop = {42u, 43u, 0xffu, 44u};
        checkTrue(r84BtProbeVrmRailCount(4u, tempsStop) == 2u);
    }

    // 2. Opcode 1 (2 + N) + BUG S09-B5 (freq == 0 div-by-zero guard)
    {
        std::vector<R8BtCoreTelemetry> cores(3u);
        cores[0].freqMhz = 5000u; cores[0].effClkMhz = 2500u; // 127
        cores[1].freqMhz = 0u;    cores[1].effClkMhz = 3000u; // BUG S09-B5: must emit 0, NOT SIGFPE!
        cores[2].freqMhz = 4000u; cores[2].effClkMhz = 5000u; // clamped to 255

        R8BtCodecDiagnostics diag;
        const std::vector<std::uint8_t> pkt = encodeBtCoreUtilizationPacket(
            cores, R84S08S09Policy::SafeHardwareWrite, &diag);
        checkTrue(pkt.size() == 5u); // 2 + 3
        checkTrue(diag.zeroFreqDivGuarded == true);

        std::vector<std::uint8_t> util;
        checkTrue(decodeBtCoreUtilizationPacket(pkt, util) == 0);
        checkTrue(util.size() == 3u);
        checkTrue(util[0] == 127u && util[1] == 0u && util[2] == 255u);
    }

    // 3. Opcode 2 (2 + 7*N) + BUG S09-B6 (Intel DTS & 0x7F fix vs & 0xFE bug)
    {
        std::vector<R8BtCoreTelemetry> cores(2u);
        cores[0].freqMhz = 5200u; cores[0].effClkMhz = 5100u; cores[0].voltMv = 1285u;
        cores[0].useIntelDts = true; cores[0].tccTempC = 100;
        cores[0].msr19c = (0x85u << 16u); // bit 7 set AND bit 0 set: &0x7F = 5 -> 95C; &0xFE = 132 -> wrap 224!
        cores[1].freqMhz = 4800u; cores[1].effClkMhz = 4700u; cores[1].voltMv = 1190u;
        cores[1].useIntelDts = true; cores[1].tccTempC = 100;
        cores[1].msr19c = (0x15u << 16u); // odd 21: &0x7F = 21 -> 79C; &0xFE = 20 -> 80C!

        R8BtCodecDiagnostics diagSafe;
        const std::vector<std::uint8_t> pktSafe = encodeBtCoreMonitorPacket(
            cores, R84S08S09Policy::SafeHardwareWrite, &diagSafe);
        checkTrue(pktSafe.size() == 16u); // 2 + 7*2
        checkTrue(diagSafe.legacyDtsMask0xFeWitnessed == false);
        std::vector<R8BtCoreTelemetry> decSafe;
        checkTrue(decodeBtCoreMonitorPacket(pktSafe, decSafe) == 0 && decSafe.size() == 2u);
        checkTrue(decSafe[0].freqMhz == 5200u && decSafe[0].tempC == 95u &&
                  decSafe[0].voltMv == 1285u && decSafe[0].effClkMhz == 5100u);
        checkTrue(decSafe[1].tempC == 79u);

        // Mutation check: FaithfulElfReplay witnesses exact 0xFE bug!
        R8BtCodecDiagnostics diagRep;
        const std::vector<std::uint8_t> pktRep = encodeBtCoreMonitorPacket(
            cores, R84S08S09Policy::FaithfulElfReplay, &diagRep);
        checkTrue(diagRep.legacyDtsMask0xFeWitnessed == true);
        std::vector<R8BtCoreTelemetry> decRep;
        checkTrue(decodeBtCoreMonitorPacket(pktRep, decRep) == 0);
        checkTrue(decRep[0].tempC == 224u);
        checkTrue(decRep[1].tempC == 80u);

        // F-01: INT_MIN tccTempC MUST NOT trigger signed integer underflow UB!
        std::vector<R8BtCoreTelemetry> extremeCore(1u);
        extremeCore[0].useIntelDts = true;
        extremeCore[0].tccTempC = std::numeric_limits<int>::min();
        extremeCore[0].msr19c = (0x01u << 16u);
        const std::vector<std::uint8_t> pktExtSafe = encodeBtCoreMonitorPacket(
            extremeCore, R84S08S09Policy::SafeHardwareWrite);
        std::vector<R8BtCoreTelemetry> decExt;
        checkTrue(decodeBtCoreMonitorPacket(pktExtSafe, decExt) == 0 && decExt.size() == 1u &&
                  decExt[0].tempC == 0u);
        const std::vector<std::uint8_t> pktExtRep = encodeBtCoreMonitorPacket(
            extremeCore, R84S08S09Policy::FaithfulElfReplay);
        checkTrue(decodeBtCoreMonitorPacket(pktExtRep, decExt) == 0 && decExt.size() == 1u);
    }

    // 4. Opcode 3 (2 + 8*R) VRM telemetry round-trip + cap
    {
        std::vector<R8BtVrmRail> rails(2u);
        rails[0] = R8BtVrmRail{1250u, 85u, 106u, 52u};
        rails[1] = R8BtVrmRail{1100u, 40u, 44u, 48u};
        const std::vector<std::uint8_t> pkt = encodeBtVrmPacket(rails);
        checkTrue(pkt.size() == 18u); // 2 + 8*2
        std::vector<R8BtVrmRail> dec;
        checkTrue(decodeBtVrmPacket(pkt, dec) == 0 && dec.size() == 2u);
        checkTrue(dec[0].voltage == 1250u && dec[0].current == 85u &&
                  dec[0].power == 106u && dec[0].temperature == 52u);
        checkTrue(dec[1].voltage == 1100u && dec[1].temperature == 48u);

        // Oversized >19 rails capped in Safe mode
        std::vector<R8BtVrmRail> tooMany(25u);
        R8BtCodecDiagnostics diag;
        const std::vector<std::uint8_t> capped = encodeBtVrmPacket(tooMany, R84S08S09Policy::SafeHardwareWrite, &diag);
        checkTrue(capped.size() == 2u + 8u * 19u && diag.railCountCapped == true);
    }

    // 5. Intel Opcode 0 round-trip (AMD flags zeroed) + malformed/wrong-opcode decoder rejections
    {
        R8BtCpuTopology intelTopo;
        intelTopo.logicalCores = 24u;
        intelTopo.physicalCores = 16u;
        intelTopo.isAmd = false;
        intelTopo.amdFlags = {{1u, 1u, 1u, 1u, 1u, 1u}}; // Must be zeroed on wire!
        intelTopo.intelFlags = {{1u, 0u, 1u, 0u, 1u}};   // adl=1, arl=1, gnr_sp=1
        intelTopo.vrmPresent = 0u;
        intelTopo.vrmRailCount = 10u; // vrmPresent == 0 -> wire rail count must be 0
        const std::vector<std::uint8_t> pkt = encodeBtProcessorCoresPacket(intelTopo);
        checkTrue(pkt.size() == 7724u);
        checkTrue(pkt[0x1e1eu] == 0u);
        checkTrue(pkt[0x1e1fu] == 0u && pkt[0x1e24u] == 0u);
        checkTrue(pkt[0x1e25u] == 1u && pkt[0x1e27u] == 1u && pkt[0x1e29u] == 1u);
        checkTrue(pkt[0x1e2bu] == 0u);

        R8BtCpuTopology dec;
        checkTrue(decodeBtProcessorCoresPacket(pkt, dec) == 0);
        checkTrue(!dec.isAmd && dec.intelFlags[0] == 1u && dec.intelFlags[2] == 1u && dec.intelFlags[4] == 1u);
        checkTrue(dec.amdFlags[0] == 0u && dec.vrmRailCount == 0u);

        // Negative decoder checks: truncated / misaligned / wrong opcode
        std::vector<std::uint8_t> shortBuf(10u, 0u);
        checkTrue(decodeBtProcessorCoresPacket(shortBuf, dec) == -EINVAL);
        std::vector<std::uint8_t> wrongOp0(7724u, 0u);
        wrongOp0[0] = 9u;
        checkTrue(decodeBtProcessorCoresPacket(wrongOp0, dec) == -EPROTO);
        std::vector<std::uint8_t> badUtil = {9u, 0u, 1u};
        std::vector<std::uint8_t> uOut;
        checkTrue(decodeBtCoreUtilizationPacket(badUtil, uOut) == -EPROTO);
        std::vector<std::uint8_t> badMon = {2u, 0u, 1u, 2u, 3u}; // Not 2 + 7*N
        std::vector<R8BtCoreTelemetry> mOut;
        checkTrue(decodeBtCoreMonitorPacket(badMon, mOut) == -EINVAL);
        std::vector<std::uint8_t> badVrm = {3u, 0u, 1u, 2u, 3u}; // Not 2 + 8*R
        std::vector<R8BtVrmRail> vOut;
        checkTrue(decodeBtVrmPacket(badVrm, vOut) == -EINVAL);

        // F-08: >16384 B rejected with -EMSGSIZE; >19 VRM rails rejected with -ERANGE
        std::vector<std::uint8_t> overUtil(kR84BtMaxSafeFrameBytes + 1u, 0u);
        overUtil[0] = 1u;
        checkTrue(decodeBtCoreUtilizationPacket(overUtil, uOut) == -EMSGSIZE);
        std::vector<std::uint8_t> overMon(kR84BtMaxSafeFrameBytes + 5u, 0u);
        overMon[0] = 2u;
        checkTrue(decodeBtCoreMonitorPacket(overMon, mOut) == -EMSGSIZE);
        std::vector<std::uint8_t> overVrm(kR84BtMaxSafeFrameBytes + 2u, 0u);
        overVrm[0] = 3u;
        checkTrue(decodeBtVrmPacket(overVrm, vOut) == -EMSGSIZE);
        std::vector<std::uint8_t> twentyRails(2u + 20u * 8u, 0u);
        twentyRails[0] = 3u;
        checkTrue(decodeBtVrmPacket(twentyRails, vOut) == -ERANGE);
    }

    ++gScenarioGroups;
}

// ============================================================================
// Group 9: S09 Lifecycle & ALL Remaining Bugs (S09-B1, B2, B3, B4, B7, B8, B9)
// ============================================================================
void testGroup9BtLifecycleAndAllBugs() {
    // 1. 0-adapter null-address fallback & SDP attribute verification
    {
        MockBtTransport tx;
        MockClock clk;
        R84BtRemoteSession session(tx, clk);
        checkTrue(session.initialize() == 0);
        checkTrue(session.noAdapterFallbackUsed() == true);
        checkTrue(session.activeAdapterAddress() == kR84BtNullAddress);
        checkTrue(tx.lastServerAddr_ == kR84BtNullAddress);
        checkTrue(tx.discoverableCalls_.empty());
        // Verify exact SDP attributes
        checkTrue(tx.lastSdp_.serviceUuid == "e8e10f95-1a70-4b27-9ccf-02010264e9c8");
        checkTrue(tx.lastSdp_.serviceName == "Bt CTL");
        checkTrue(tx.lastSdp_.serviceDescription == "Bt CTL server");
        checkTrue(tx.lastSdp_.serviceProvider == "Bt CTL");
        checkTrue(tx.lastSdp_.serviceClassUuid == 0x1101u);
        checkTrue(tx.lastSdp_.browseGroupUuid == 0x1002u);
        checkTrue(tx.lastSdp_.profileVersion == 0x0100u);

        // S09-B1: closePanel() NEVER quits application in SafeHardwareWrite!
        const R8BtCloseResult cr = session.closePanel();
        checkTrue(cr.panelClosed == true && cr.amClosedEmitted == true);
        checkTrue(cr.requestsApplicationQuit == false);
        checkTrue(cr.legacyQuitOnCloseWitnessed == false);
        checkTrue(session.state() == R8BtSessionState::Closed);
    }

    // 2. Discoverable quirk (1 & 2 adapters vs 3 adapters in Replay) + S09-B1 Replay witness
    {
        MockBtTransport tx2;
        tx2.adapters_ = {{"00:11:22:33:44:01", "hci0"}, {"00:11:22:33:44:02", "hci1"}};
        MockClock clk;
        R84BtRemoteSession s2(tx2, clk, R8BtSessionConfig(), R84S08S09Policy::FaithfulElfReplay);
        checkTrue(s2.initialize() == 0);
        checkTrue(s2.discoverableRequested() == false); // <= 2 adapters

        MockBtTransport tx3;
        tx3.adapters_ = {{"00:11:22:33:44:01", "hci0"}, {"00:11:22:33:44:02", "hci1"}, {"00:11:22:33:44:03", "hci2"}};
        R84BtRemoteSession s3(tx3, clk, R8BtSessionConfig(), R84S08S09Policy::FaithfulElfReplay);
        checkTrue(s3.initialize() == 0);
        checkTrue(s3.discoverableRequested() == true); // > 2 adapters
        const R8BtCloseResult repClose = s3.closePanel();
        checkTrue(repClose.requestsApplicationQuit == true && repClose.legacyQuitOnCloseWitnessed == true);

        // Safe mode configurable single-adapter discoverable + selectAdapter()
        MockBtTransport tx1;
        tx1.adapters_ = {{"AA:BB:CC:DD:EE:FF", "hci0"}};
        R8BtSessionConfig cfg1;
        cfg1.discoverableOnSingleAdapter = true;
        R84BtRemoteSession s1(tx1, clk, cfg1, R84S08S09Policy::SafeHardwareWrite);
        checkTrue(s1.initialize() == 0 && s1.discoverableRequested() == true);
    }

    // 3. Server listen failure warning & no SDP registration
    {
        MockBtTransport tx;
        tx.failServerListen_ = true;
        R84BtChatServer srv(tx);
        checkTrue(srv.startServer("11:22:33:44:55:66") == -EADDRINUSE);
        checkTrue(srv.isRunning() == false && srv.isSdpRegistered() == false);
        checkTrue(srv.lastWarning() == "Cannot bind chat server to 11:22:33:44:55:66");
    }

    // 4. Full 500 ms Discovery -> Auto-Activate -> Connect -> Opcode 0..3 -> Disconnect -> Reconnect
    //    plus S09-B2 (oversized 50KB frame), S09-B3 (large 60KB send), S09-B4 (exact len, not 0x4fb3),
    //    S09-B7 (null/re-entrant disconnect), S09-B8 (RemoteSelector2 RAII 0 leaks), S09-B9 (socket error no leak)!
    {
        MockBtTransport tx;
        tx.adapters_ = {{"AA:BB:CC:DD:EE:01", "hci0"}};
        MockClock clk;
        R84BtRemoteSession session(tx, clk, R8BtSessionConfig(), R84S08S09Policy::SafeHardwareWrite);
        checkTrue(session.initialize() == 0);
        checkTrue(session.state() == R8BtSessionState::Idle);

        // Tick 1 (500 ms) -> starts discovery with exact UUID
        checkTrue(session.tick() == 0);
        checkTrue(clk.nowUs() == 500000u);
        checkTrue(session.state() == R8BtSessionState::Discovering);
        checkTrue(tx.lastDiscoveryUuid_ == kR84BtServiceUuid);

        // Service discovered -> auto-activates first service, deduplicates repeat (S09-B8)
        R8BtServiceRecord svc;
        svc.deviceAddress = "12:34:56:78:9A:BC";
        svc.deviceName = "AndroidPhone";
        svc.serviceName = "Bt CTL";
        svc.serviceUuid = kR84BtServiceUuid;
        svc.rfcommPort = 3u;
        checkTrue(session.onServiceDiscovered(svc) == true);
        checkTrue(session.onServiceDiscovered(svc) == false); // Deduplicated
        checkTrue(session.selector().entries().size() == 1u);
        checkTrue(session.selector().entries()[0].displayLabel == "AndroidPhone Bt CTL");
        checkTrue(session.state() == R8BtSessionState::ServiceReady);

        // D12-L1: Empty deviceName falls back to deviceAddress
        {
            R84BtRemoteSelector unnamedSel(tx, "AA:BB:CC:DD:EE:01");
            R8BtServiceRecord unnamedSvc;
            unnamedSvc.deviceAddress = "DE:AD:BE:EF:11:22";
            unnamedSvc.deviceName.clear();
            unnamedSvc.serviceName = "Bt CTL";
            checkTrue(unnamedSel.onServiceDiscovered(unnamedSvc) == true);
            checkTrue(unnamedSel.entries().back().displayLabel == "DE:AD:BE:EF:11:22 Bt CTL");
        }

        // Tick 2 (1000 ms) -> connects RAII ChatClient
        checkTrue(session.tick() == 0);
        checkTrue(clk.nowUs() == 1000000u);
        checkTrue(session.state() == R8BtSessionState::Connected);
        checkTrue(session.activeClientCount() == 1u);
        const std::uint32_t sid = session.activeClientSessionId();
        checkTrue(sid == 1u);

        // Dispatch opcodes 0, 1, 2, 3 over connected session
        R8BtTelemetryProvider tel;
        tel.topology.logicalCores = 4u;
        tel.topology.physicalCores = 4u;
        tel.topology.vrmPresent = 1u;
        tel.topology.vrmRailCount = 2u;
        tel.cores.resize(4u);
        tel.cores[0].freqMhz = 5000u; tel.cores[0].effClkMhz = 4000u; tel.cores[0].voltMv = 1200u;
        tel.vrmRails.resize(2u);
        tel.vrmRails[0] = R8BtVrmRail{1200u, 50u, 60u, 45u};

        const std::size_t expectedSizes[4] = {7724u, 2u + 4u, 2u + 7u * 4u, 2u + 8u * 2u};
        for (std::uint16_t op = 0u; op < 4u; ++op) {
            const std::uint8_t req[2] = {static_cast<std::uint8_t>(op & 0xffu), 0u};
            std::vector<std::uint8_t> reply;
            checkTrue(session.onIncomingClientFrame(sid, req, 2u, tel, &reply) == 0);
            checkTrue(reply.size() == expectedSizes[op]);
            checkTrue(tx.writes_.back().bytes.size() == expectedSizes[op]);
        }

        // BUG S09-B2: Oversized 50,001-byte incoming frame rejected cleanly with -EMSGSIZE!
        const std::vector<std::uint8_t> hugeRx(50001u, 0u);
        std::vector<std::uint8_t> dummyResp;
        checkTrue(session.onIncomingClientFrame(sid, hugeRx.data(), hugeRx.size(), tel, &dummyResp) == -EMSGSIZE);
        checkTrue(session.legacyOverflowWitnessed() == true);

        // BUG S09-B9: Socket error cleans up ChatClient immediately (0 leaked!), resets selector (S09-B8), re-arms 500ms timer!
        checkTrue(session.onSocketError(sid, "Remote host closed connection") == 0);
        checkTrue(session.activeClientCount() == 0u);
        checkTrue(session.legacyLeakedClientCount() == 0u);
        checkTrue(session.selector().liveItemAllocations() == 0u);
        checkTrue(session.timerArmed() == true);
        checkTrue(session.state() == R8BtSessionState::Reconnecting);

        // Reconnect cycle after 500 ms
        checkTrue(session.tick() == 0); // Starts discovery again
        checkTrue(session.state() == R8BtSessionState::Discovering);
        checkTrue(session.onServiceDiscovered(svc) == true);
        checkTrue(session.tick() == 0); // Reconnected as sessionId 2
        checkTrue(session.state() == R8BtSessionState::Connected);
        checkTrue(session.activeClientSessionId() == 2u);

        // Clean disconnect logs & re-arms reconnect
        checkTrue(session.onClientDisconnected(2u, "AndroidPhone") == 0);
        checkTrue(session.activeClientCount() == 0u);
        checkTrue(session.state() == R8BtSessionState::Reconnecting);
        checkTrue(session.onClientDisconnected(2u, "AndroidPhone") == -ENOENT); // Re-entrant safe!
    }

    // 5. BUG S09-B9 mutation check in FaithfulElfReplay: socket errors accumulate leaked-client witness count!
    {
        MockBtTransport tx;
        MockClock clk;
        R84BtRemoteSession repSession(tx, clk, R8BtSessionConfig(), R84S08S09Policy::FaithfulElfReplay);
        checkTrue(repSession.initialize() == 0);
        R8BtServiceRecord svc;
        svc.deviceAddress = "AA:00:00:00:00:01";
        svc.deviceName = "Peer";
        svc.serviceName = "Bt CTL";
        for (int cycle = 0; cycle < 3; ++cycle) {
            checkTrue(repSession.tick() == 0);
            checkTrue(repSession.onServiceDiscovered(svc) == true);
            checkTrue(repSession.tick() == 0);
            const std::uint32_t sid = repSession.activeClientSessionId();
            checkTrue(repSession.onSocketError(sid, "Link drop") == 0);
        }
        checkTrue(repSession.legacyLeakedClientCount() == 3u);
    }

    // 6. ChatServer direct tests: S09-B2 (oversized), S09-B3 (60KB send without stack overflow),
    //    S09-B4 (exact len written, NEVER hardcoded 0x4fb3), S09-B7 (null/re-entrant disconnect)
    {
        MockBtTransport tx;
        R84BtChatServer srvSafe(tx, R84S08S09Policy::SafeHardwareWrite);
        checkTrue(srvSafe.startServer("AA:BB:CC:DD:EE:01", 2u) == 0);
        srvSafe.onClientConnected(42u, "TestPeer");
        checkTrue(srvSafe.connectedClientCount() == 1u);

        // S09-B2: 50,000-byte incoming frame rejected
        std::vector<std::uint8_t> attack(kR84BtLegacyReadChunkBytes, 0xaa);
        std::uint16_t op = 0xffffu;
        bool ovf = false;
        checkTrue(srvSafe.onBytesReceived(42u, attack.data(), attack.size(), op, &ovf) == -EMSGSIZE);
        checkTrue(ovf == true);

        // S09-B3: 60,000-byte binary message sent cleanly without fixed stack copy
        std::vector<std::uint8_t> bigPayload(60000u, 0x5au);
        checkTrue(srvSafe.sendBinaryMessage(bigPayload) == 0);
        checkTrue(tx.writes_.back().bytes.size() == 60000u);

        // S09-B4: 10-byte sendRawFrame writes EXACTLY 10 bytes (NOT 0x4fb3 = 20,403!)
        const std::uint8_t tiny[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
        std::size_t reportedLen = 0u;
        checkTrue(srvSafe.sendRawFrame(tiny, 10u, &reportedLen) == 0);
        checkTrue(reportedLen == 10u);
        checkTrue(tx.writes_.back().bytes.size() == 10u);

        // Mutation check: Replay reports 0x4fb3 diagnostic while safely writing 10 bytes
        R84BtChatServer srvRep(tx, R84S08S09Policy::FaithfulElfReplay);
        checkTrue(srvRep.startServer("AA:BB:CC:DD:EE:01", 2u) == 0);
        srvRep.onClientConnected(42u, "TestPeer");
        std::size_t repLen = 0u;
        checkTrue(srvRep.sendRawFrame(tiny, 10u, &repLen) == 0);
        checkTrue(repLen == 0x4fb3u);
        checkTrue(tx.writes_.back().bytes.size() == 10u);

        // S09-B7: Null/unknown/re-entrant disconnect & read guards
        checkTrue(srvSafe.onClientDisconnected(0u) == false);
        checkTrue(srvSafe.onClientDisconnected(999u) == false);
        std::string peerName;
        checkTrue(srvSafe.onClientDisconnected(42u, &peerName) == true && peerName == "TestPeer");
        checkTrue(srvSafe.onClientDisconnected(42u) == false); // Duplicate disconnect safe!
        checkTrue(srvSafe.onBytesReceived(0u, nullptr, 0u, op) == -EINVAL);
        checkTrue(srvSafe.onBytesReceived(42u, tiny, 10u, op) == -ENOENT);
    }

    ++gScenarioGroups;
}

// ============================================================================
// Group 10: RAII ChatClient, Adapter Switching, Connect Faults & Clock Cancel
// ============================================================================
void testGroup10ClientRaiiAdapterSwitchAndFaults() {
    // 1. Direct R84BtChatClient RAII disconnect on scope exit + text '\n' + 60KB send + >50KB rx reject
    {
        MockBtTransport tx;
        {
            R84BtChatClient client(tx, R84S08S09Policy::SafeHardwareWrite);
            checkTrue(client.policy() == R84S08S09Policy::SafeHardwareWrite);
            checkTrue(client.sendTextMessage("hi") == -ENOTCONN);
            R8BtServiceRecord svc;
            svc.deviceAddress = "DE:AD:BE:EF:00:01";
            svc.deviceName = "RemotePhone";
            svc.serviceName = "Bt CTL";
            checkTrue(client.startClient(svc) == 0);
            checkTrue(client.isConnected() && client.sessionId() == 1u);
            checkTrue(client.sendTextMessage("hello") == 0);
            checkTrue(tx.writes_.back().bytes.size() == 6u && tx.writes_.back().bytes.back() == '\n');

            std::vector<std::uint8_t> big(60000u, 0x33u);
            checkTrue(client.sendBinaryMessage(big) == 0);
            checkTrue(tx.writes_.back().bytes.size() == 60000u);

            std::uint16_t op = 0u;
            bool ovf = false;
            checkTrue(client.onBytesReceived(big.data(), big.size(), op, &ovf) == -EMSGSIZE && ovf == true);
        }
        // RAII destructor automatically called disconnectClient(1)
        checkTrue(tx.disconnectedIds_.size() == 1u && tx.disconnectedIds_[0] == 1u);
    }

    // 2. selectAdapter() + connect failure recovery in R84BtRemoteSession
    {
        MockBtTransport tx;
        tx.adapters_ = {{"AA:00:00:00:00:01", "hci0"}, {"AA:00:00:00:00:02", "hci1"}};
        MockClock clk;
        R84BtRemoteSession session(tx, clk);
        checkTrue(session.initialize() == 0);
        checkTrue(session.activeAdapterAddress() == "AA:00:00:00:00:01");
        checkTrue(session.selectAdapter(5u) == -EINVAL);
        checkTrue(session.selectAdapter(1u) == 0);
        checkTrue(session.activeAdapterAddress() == "AA:00:00:00:00:02");
        checkTrue(session.discoverableRequested() == true);

        // Connect failure re-arms reconnect cleanly with 0 leaked clients
        checkTrue(session.tick() == 0);
        R8BtServiceRecord svc;
        svc.deviceAddress = "BB:00:00:00:00:01";
        svc.deviceName = "Phone2";
        svc.serviceName = "Bt CTL";
        checkTrue(session.onServiceDiscovered(svc) == true);
        tx.failNextConnect_ = true;
        checkTrue(session.tick() == -ECONNREFUSED);
        checkTrue(session.activeClientCount() == 0u);
        checkTrue(session.state() == R8BtSessionState::Reconnecting && session.timerArmed());

        // Subsequent retry succeeds
        checkTrue(session.tick() == 0);
        checkTrue(session.onServiceDiscovered(svc) == true);
        checkTrue(session.tick() == 0 && session.state() == R8BtSessionState::Connected);
    }

    // 3. R8Clock cancellation propagation & RAII hardware rollback in intelvf & intel_client
    {
        auto pack8 = [](const std::array<int, 8> &a) -> std::uint64_t {
            std::uint64_t out = 0u;
            for (std::size_t i = 0; i < 8u; ++i) {
                out |= (static_cast<std::uint64_t>(static_cast<std::uint8_t>(a[i] & 0xff)) << (8u * i));
            }
            return out;
        };

        // 3a. ADL intelvf mid-loop -ECANCELED restores MSR 0x1AD, MSR 0x650, EC(4,3), and all 4 OC domains!
        MockLowLevelBus bus;
        bus.clock_.failAtCall_ = 5;
        MockEc ec;
        ec.ram_[(4u << 8u) | 5u] = 1u;
        ScriptedSampler sampler(1200, 100);
        R84IntelVfConfig cfgAdl;
        cfgAdl.isAdl = true;
        cfgAdl.fused1Ad = {{48, 48, 48, 48, 48, 48, 48, 48}};
        cfgAdl.live1Ad = {{53, 53, 52, 52, 51, 51, 50, 50}};
        cfgAdl.live650 = {{41, 41, 41, 41, 41, 41, 41, 41}};
        R84IntelVfController vfCtl(bus, &ec, sampler, cfgAdl);
        const R84IntelVfPlotResult adlAbort = vfCtl.plotCurve(false);
        checkTrue(adlAbort.status.error == -ECANCELED);
        checkTrue(adlAbort.pass1.rollbackRestored == true);
        checkTrue(adlAbort.pass1.domain5RestoredIntact == true);
        checkTrue(bus.domain0_ == 0x11223344u);
        checkTrue(bus.domain5_ == 0x55667788u);
        checkTrue(bus.domain2_ == 0x99aabbccu);
        checkTrue(bus.misc18_ == 0x00000003u);
        checkTrue(ec.ram_[(4u << 8u) | 3u] == 1u);
        checkTrue(bus.lastMsr1Ad_ == pack8(cfgAdl.live1Ad));
        checkTrue(bus.lastMsr650_ == pack8(cfgAdl.live650));

        // 3b. Pre-ADL intelvf mid-loop -ECANCELED restores all 4 OC mailbox domains!
        MockLowLevelBus busPre;
        busPre.clock_.failAtCall_ = 3;
        MockEc ecPre;
        R84IntelVfConfig cfgPre;
        cfgPre.isAdl = false;
        cfgPre.brandString = "Intel Core i9-10900K";
        cfgPre.vrmType = 5;
        cfgPre.vrmDirectLevel = 4;
        R84IntelVfController vfPre(busPre, &ecPre, sampler, cfgPre);
        const R84IntelVfSampleTrace preAbort = vfPre.runSamplePass();
        checkTrue(preAbort.error == -ECANCELED);
        checkTrue(preAbort.rollbackRestored == true);
        checkTrue(preAbort.domain5RestoredIntact == true);
        checkTrue(busPre.domain0_ == 0x11223344u);
        checkTrue(busPre.domain5_ == 0x55667788u);
        checkTrue(busPre.domain2_ == 0x99aabbccu);
        checkTrue(busPre.misc18_ == 0x00000003u);

        // 3c. intel_client mid-loop -ECANCELED restores MSR 0x1AD to live1Ad!
        MockLowLevelBus bus2;
        bus2.clock_.failAtCall_ = 5; // Fails AFTER 100ms settle + MSR 0x1AD lock + 4 loop samples
        R84IntelClientConfig clientCfg;
        clientCfg.fused1Ad = {{47, 47, 47, 47, 47, 47, 47, 47}};
        clientCfg.live1Ad = {{54, 54, 52, 52, 50, 50, 49, 49}};
        R84IntelClientController clientCtl(bus2, sampler, clientCfg);
        const R84IntelClientGetResult clientAbort = clientCtl.runGet();
        checkTrue(clientAbort.status.error == -ECANCELED);
        checkTrue(clientAbort.rollbackRestored == true);
        checkTrue(bus2.lastMsr1Ad_ == pack8(clientCfg.live1Ad));
    }

    ++gScenarioGroups;
}

// ============================================================================
// Group 11: UBSan Float-Cast-Overflow Guards & Bounded MSR 0x150 RUN_BUSY Poll
// ============================================================================
void testGroup11UbsanGuardsAndRunBusyPolling() {
    const double kNan = std::numeric_limits<double>::quiet_NaN();
    const double kInf = std::numeric_limits<double>::infinity();

    // 1. r84ScaleLinear & r84GetOutput extreme/non-finite clamping (zero UB)
    checkTrue(r84ScaleLinear(100, 1e30, 1.0) == std::numeric_limits<int>::max());
    checkTrue(r84ScaleLinear(100, -1e30, 1.0) == std::numeric_limits<int>::min());
    checkTrue(r84ScaleLinear(100, kNan, 1.0) == 0);
    checkTrue(r84ScaleLinear(100, kInf, 1.0) == std::numeric_limits<int>::max());
    checkTrue(r84ScaleLinear(100, -kInf, 1.0) == std::numeric_limits<int>::min());
    {
        std::vector<std::vector<double>> mat(7u, std::vector<double>(1u, 0.0));
        mat[0][0] = 100.0; mat[1][0] = 0.0;
        mat[2][0] = 100.0; mat[3][0] = 0.0;
        mat[4][0] = 100.0; mat[5][0] = 0.0;
        mat[6][0] = 1e30;
        std::vector<std::vector<double>> q(7u, std::vector<double>(1u, 50.0));
        q[6][0] = 10.0;
        checkTrue(r84GetOutput(mat, q) == std::numeric_limits<int>::max());
    }

    // 2. eff_cal compressFractionByTen (GpuPi1B & WPrime1024M) with tiny seconds (zero int overflow)
    {
        const R84EffEvaluator eval(R84S08S09Policy::SafeHardwareWrite);
        R84EffInputs gpupi;
        gpupi.benchmark = R84EffBenchmark::GpuPi1B;
        gpupi.cores = 8u;
        gpupi.freqMhz = 5000u;
        gpupi.seconds = 1e-10;
        gpupi.hasCoresField = true;
        gpupi.hasFreqField = true;
        gpupi.hasSecondsField = true;
        const R84EffResult rGpu = eval.evaluate(gpupi);
        checkTrue(rGpu.status.error == 0 && rGpu.computed && std::isfinite(rGpu.efficiency));

        R84EffInputs wp;
        wp.benchmark = R84EffBenchmark::WPrime1024M;
        wp.cores = 8u;
        wp.freqMhz = 5000u;
        wp.seconds = 1e-10;
        wp.hasCoresField = true;
        wp.hasFreqField = true;
        wp.hasSecondsField = true;
        const R84EffResult rWp = eval.evaluate(wp);
        checkTrue(rWp.status.error == 0 && rWp.computed && std::isfinite(rWp.efficiency));

        // Extreme 1e-150 overflows pow(invS, 3) to +Inf -> cleanly rejected with -ERANGE
        gpupi.seconds = 1e-150;
        const R84EffResult rOvf = eval.evaluate(gpupi);
        checkTrue(rOvf.status.error == -ERANGE && !rOvf.computed);
    }

    // 3. diesense extreme freqMhz=200000, coolerScore=1e20, acdc/vrm=1e20 -> -ERANGE (zero UB)
    {
        const R84DieSensePredictor pred(R84S08S09Policy::SafeHardwareWrite);
        R84DieSenseInputs d1;
        d1.freqMhz = 200000u;
        checkTrue(pred.predict(d1).status.error == -ERANGE);

        R84DieSenseInputs d2;
        d2.coolerScore = 1e20;
        checkTrue(pred.predict(d2).status.error == -ERANGE);

        R84DieSenseInputs d3;
        d3.acdcLoadlineMohm = 1e20;
        checkTrue(pred.predict(d3).status.error == -ERANGE);

        R84DieSenseInputs d4;
        d4.vrmLoadlineMohm = 1e20;
        checkTrue(pred.predict(d4).status.error == -ERANGE);

        R84DieSenseInputs d5;
        d5.coolerScore = kNan;
        checkTrue(pred.predict(d5).status.error == -EINVAL);
    }

    // 4. intelvf & intel_client extreme 1e20 / NaN reject BEFORE touching hardware (0 MSR writes)
    {
        MockLowLevelBus bus;
        MockEc ec;
        ScriptedSampler sampler(1200, 100);
        R84IntelVfConfig badVf;
        badVf.acLlMohm = 1e20;
        R84IntelVfController ctl1(bus, &ec, sampler, badVf);
        checkTrue(ctl1.plotCurve(false).status.error == -ERANGE);
        checkTrue(bus.msrWrites_.empty());

        badVf.acLlMohm = 0.45;
        badVf.dcLlMohm = 1e20;
        R84IntelVfController ctl2(bus, &ec, sampler, badVf);
        checkTrue(ctl2.runSamplePass().error == -ERANGE);
        checkTrue(bus.msrWrites_.empty());

        badVf.dcLlMohm = kNan;
        R84IntelVfController ctl3(bus, &ec, sampler, badVf);
        checkTrue(ctl3.runSamplePass().error == -EINVAL);
        checkTrue(bus.msrWrites_.empty());

        R84IntelClientConfig badCl;
        badCl.loadline = 1e20;
        R84IntelClientController cl1(bus, sampler, badCl);
        checkTrue(cl1.runGet().status.error == -ERANGE);
        checkTrue(bus.msrWrites_.empty());

        badCl.loadline = 4.0;
        badCl.coolerScore = kNan;
        R84IntelClientController cl2(bus, sampler, badCl);
        checkTrue(cl2.runGet().status.error == -EINVAL);
        checkTrue(bus.msrWrites_.empty());
    }

    // 5. MSR 0x150 RUN_BUSY (bit 63) bounded polling in SafeHardwareWrite vs unpolled Replay
    {
        // 5a. Transient RUN_BUSY (2 busy reads then clears) succeeds with exact 2*10us poll delay
        MockLowLevelBus bus;
        bus.msr150BusyReadsRemaining_ = 2;
        MockEc ec;
        ec.ram_[(4u << 8u) | 5u] = 1u;
        ScriptedSampler sampler(1200, 100);
        R84IntelVfConfig cfg;
        cfg.maxOcMailboxPolls = 10u;
        cfg.ocMailboxPollDelayUs = 10u;
        R84IntelVfController ctl(bus, &ec, sampler, cfg, R84S08S09Policy::SafeHardwareWrite);
        const R84IntelVfSampleTrace tr = ctl.runSamplePass();
        checkTrue(tr.error == 0);
        checkTrue(bus.msr150BusyReadsRemaining_ == 0);
        checkTrue(bus.clock_.now_ == 8000020u); // 80 * 100ms + 2 * 10us RUN_BUSY polls
        checkTrue(bus.domain5_ == 0x55667788u);

        // 5b. Sticky RUN_BUSY hits maxOcMailboxPolls and returns -ETIMEDOUT cleanly
        MockLowLevelBus busStuck;
        busStuck.msr150StickyBusy_ = true;
        MockEc ecStuck;
        ecStuck.ram_[(4u << 8u) | 5u] = 1u;
        R84IntelVfConfig cfgStuck;
        cfgStuck.maxOcMailboxPolls = 5u;
        cfgStuck.ocMailboxPollDelayUs = 10u;
        R84IntelVfController ctlStuck(busStuck, &ecStuck, sampler, cfgStuck,
                                      R84S08S09Policy::SafeHardwareWrite);
        const R84IntelVfSampleTrace trStuck = ctlStuck.runSamplePass();
        checkTrue(trStuck.error == -ETIMEDOUT);
        checkTrue(trStuck.rollbackRestored == true);
        checkTrue(ecStuck.ram_[(4u << 8u) | 3u] == 1u);

        // 5c. FaithfulElfReplay remains unpolled (ignores sticky bit 63, zero poll delay)
        MockLowLevelBus busRep;
        busRep.msr150StickyBusy_ = true;
        MockEc ecRep;
        R84IntelVfController ctlRep(busRep, &ecRep, sampler, cfgStuck,
                                    R84S08S09Policy::FaithfulElfReplay);
        const R84IntelVfSampleTrace trRep = ctlRep.runSamplePass();
        checkTrue(trRep.error == 0);
        checkTrue(busRep.clock_.now_ == 8000000u);
    }

    // 6. R15 Intel-only CPUID live guards: AuthenticAMD -> -ENODEV with 0 MSR/EC/sink ops!
    {
        class CountingPerCoreSink final : public R84HedtPerCoreSink {
        public:
            unsigned calls = 0u;
            int throttleDown() override { ++calls; return 0; }
            int enablePerCoreOverride() override { ++calls; return 0; }
            int setPowerLimit() override { ++calls; return 0; }
            int setIccMax() override { ++calls; return 0; }
            int writeCoreVoltage(int, int, int) override { ++calls; return 0; }
            int writeCoreRatio(int, int) override { ++calls; return 0; }
            int writeCoreToAdapt(int) override { ++calls; return 0; }
        };

        // 6a. R84IntelVfController (ADL + pre-ADL, runSamplePass + plotCurve) on AuthenticAMD
        MockLowLevelBus amdBus;
        amdBus.cpuVendorMode_ = 1; // AuthenticAMD
        MockEc amdEc;
        amdEc.setByte(4u, 5u, 1u);
        ScriptedSampler amdSampler(1210, 95);

        R84IntelVfConfig adlCfg;
        adlCfg.isAdl = true;
        R84IntelVfController vfAdl(amdBus, &amdEc, amdSampler, adlCfg);
        const R84IntelVfSampleTrace trAdl = vfAdl.runSamplePass();
        checkTrue(trAdl.error == -ENODEV);
        const R84IntelVfPlotResult plNonAvx = vfAdl.plotCurve(false);
        checkTrue(plNonAvx.status.error == -ENODEV && plNonAvx.curve.empty());
        const R84IntelVfPlotResult plAvx = vfAdl.plotCurve(true);
        checkTrue(plAvx.status.error == -ENODEV && plAvx.curve.empty());

        R84IntelVfConfig preCfg;
        preCfg.isAdl = false;
        preCfg.brandString = "Intel Core i9-10900K";
        R84IntelVfController vfPre(amdBus, &amdEc, amdSampler, preCfg);
        const R84IntelVfSampleTrace trPre = vfPre.runSamplePass();
        checkTrue(trPre.error == -ENODEV);

        checkTrue(amdBus.msrWrites_.empty());
        checkTrue(amdBus.msrReads_ == 0u);
        checkTrue(amdEc.writes_.empty());
        checkTrue(amdEc.reads_ == 0u);
        checkTrue(amdSampler.vidCalls_ == 0u && amdSampler.currCalls_ == 0u);
        checkTrue(amdBus.clock_.calls_ == 0);

        // 6b. R84HedtQueryController::runX2999 Mode 1 on AuthenticAMD -> -ENODEV, 0 MSR & 0 sink ops;
        //     Offline Predict / CheckBios / getOutputs / checkVfs remain 100% functional!
        StrictHedtCsvSource hedtCsv;
        R84HedtQueryController hedtCtl(hedtCsv, &amdBus, R84S08S09Policy::SafeHardwareWrite);
        CountingPerCoreSink sink;
        hedtCtl.setPerCoreSink(&sink);
        R84HedtQueryInputs hIn;
        R84HedtX2999Context hCtx;
        hCtx.coreVidsMv = {1100, 1120, 1140};
        hCtx.ecRam45Actual = 0x10u;

        const R84HedtX2999Result hWrite = hedtCtl.runX2999(
            R84HedtX2999Mode::ReadAndSet, hIn, hCtx, true);
        checkTrue(hWrite.status.error == -ENODEV);
        checkTrue(hWrite.hwWritesPerformed == 0u && !hWrite.wroteMsr1Ad && !hWrite.wroteMsr1Ae);
        checkTrue(sink.calls == 0u);
        checkTrue(amdBus.msrWrites_.empty() && amdBus.msrReads_ == 0u);

        // Offline paths untouched even when AMD bus is bound!
        checkTrue(hedtCtl.getOutputs(hIn, hCtx.moboName).status.error == 0);
        checkTrue(hedtCtl.checkVfs(hIn, hCtx.moboName).status.error == 0);
        checkTrue(hedtCtl.runX2999(R84HedtX2999Mode::Predict, hIn, hCtx, false).status.error == 0);
        checkTrue(hedtCtl.runX2999(R84HedtX2999Mode::CheckBios, hIn, hCtx, false).status.error == 0);

        // 6c. R84IntelClientController::runGet on AuthenticAMD (with config.isAmd == false)
        R84IntelClientConfig clCfg;
        clCfg.isAmd = false;
        clCfg.sampleCount = 10u;
        R84IntelClientController clCtl(amdBus, amdSampler, clCfg);
        const R84IntelClientGetResult clRes = clCtl.runGet();
        checkTrue(clRes.status.error == -ENODEV);
        checkTrue(clRes.amdRejected == true);
        checkTrue(amdBus.msrWrites_.empty() && amdBus.msrReads_ == 0u);
        checkTrue(amdSampler.vidCalls_ == 0u && amdBus.clock_.calls_ == 0);

        // 6d. Positive check: GenuineIntel still succeeds across all 3 controllers
        MockLowLevelBus intelBus;
        intelBus.cpuVendorMode_ = 2; // GenuineIntel
        MockEc intelEc;
        intelEc.setByte(4u, 5u, 1u);
        ScriptedSampler intelSampler(1210, 95);
        R84IntelVfController vfIntel(intelBus, &intelEc, intelSampler, adlCfg);
        checkTrue(vfIntel.runSamplePass().error == 0);
        R84HedtQueryController hedtIntel(hedtCsv, &intelBus);
        checkTrue(hedtIntel.runX2999(R84HedtX2999Mode::ReadAndSet, hIn, hCtx, true).status.error == 0);
        R84IntelClientController clIntel(intelBus, intelSampler, clCfg);
        checkTrue(clIntel.runGet().status.error == 0);
    }

    ++gScenarioGroups;
}

} // namespace

int main() {
    testGroup1InventoryAndRegistry();
    testGroup2MathScalersLoadlineAndB1();
    testGroup3DieSenseAndB2();
    testGroup4EffCalAndB3();
    testGroup5IntelVfAndB4B5();
    testGroup6HedtQueryAndB6();
    testGroup7IntelClient();
    testGroup8BtPacketCodecAndB5B6();
    testGroup9BtLifecycleAndAllBugs();
    testGroup10ClientRaiiAdapterSwitchAndFaults();
    testGroup11UbsanGuardsAndRunBusyPolling();

    std::cout << "r84 s08/s09 db+bt core: " << gScenarioGroups
              << " scenario groups passed (" << gAssertionsChecked
              << " assertions)" << std::endl;
    return 0;
}
