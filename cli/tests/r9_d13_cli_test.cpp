// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d13_cmd.h"

#include "commands.h"
#include "core/r84_s10_i3c.h"
#include "core/r9_parity_catalog.h"

#include <algorithm>
#include <array>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace octool::cli;
using namespace octool::core;

namespace {

int gPassed = 0;

void pass(const char *name) {
    ++gPassed;
    std::cout << "[PASS] " << name << "\n";
}

// Temp file helper writing only to TMPDIR/TEMP (or fallback /tmp on POSIX, "." on Windows).
class TempFileGuard {
public:
    TempFileGuard(const std::string &suffix, const std::string &content) {
        static unsigned seq = 0u;
        ++seq;
        std::string dir;
        const char *envTmpDir = std::getenv("TMPDIR");
        const char *envTemp = std::getenv("TEMP");
        if (envTmpDir && envTmpDir[0] != '\0') {
            dir = envTmpDir;
        } else if (envTemp && envTemp[0] != '\0') {
            dir = envTemp;
        } else {
#ifdef __linux__
            dir = "/tmp";
#else
            dir = ".";
#endif
        }
        char sep = '/';
        if (!dir.empty() && (dir[dir.size() - 1u] == '/' || dir[dir.size() - 1u] == '\\')) {
            path_ = dir + "r9_d13_cli_test_" + std::to_string(seq) + "_" + suffix;
        } else {
            path_ = dir + sep + "r9_d13_cli_test_" + std::to_string(seq) + "_" + suffix;
        }
        std::ofstream ofs(path_.c_str(), std::ios::binary | std::ios::trunc);
        assert(ofs.good());
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.close();
        assert(ofs.good());
    }

    ~TempFileGuard() {
        if (!path_.empty()) {
            (void)std::remove(path_.c_str());
        }
    }

    const std::string &path() const { return path_; }

private:
    std::string path_;
};

class VirtualTestClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        return 0;
    }

private:
    std::uint64_t now_ = 0u;
};

struct ScriptedRxChunk {
    std::vector<std::uint8_t> bytes;
    int errorCode;

    ScriptedRxChunk() : errorCode(0) {}
    explicit ScriptedRxChunk(const std::vector<std::uint8_t> &b) : bytes(b), errorCode(0) {}
    explicit ScriptedRxChunk(int err) : errorCode(err) {}
};

class MockI3cUartTransport final : public R8I3cUartTransport {
public:
    MockI3cUartTransport() {
        devices.push_back(R8UsbSerialDevice("/dev/ttyACM0", kStm32VendorId, kStm32ProductId));
    }

    std::vector<R8UsbSerialDevice> enumerateDevices() override {
        ++enumerateCalls;
        return devices;
    }

    int openPort(const std::string &devPath,
                 std::uint32_t baudRate,
                 std::uint32_t timeoutMs) override {
        ++openCalls;
        lastDevPath = devPath;
        lastBaud = baudRate;
        lastTimeoutMs = timeoutMs;
        if (openError != 0) return openError;
        connected = true;
        return 7;
    }

    void closePort() override {
        ++closeCalls;
        connected = false;
    }

    bool isConnected() const override { return connected; }

    int send64(const std::uint8_t frame[64]) override {
        ++sendCalls;
        if (sendError != 0) return sendError;
        R8I3cFrame64 f;
        std::memcpy(f.data(), frame, 64u);
        sentFrames.push_back(f);
        if (autoResponder) {
            R8I3cFrame64 reply;
            if (autoResponder(f, reply)) {
                if (splitReplySizes.empty()) {
                    pushRxFrame(reply);
                } else {
                    pushRxFrameSplit(reply, splitReplySizes);
                }
            }
        }
        return 64;
    }

    int receive64(std::uint8_t out[64], std::size_t maxLen) override {
        ++receiveCalls;
        if (rxChunks.empty()) return 0;
        ScriptedRxChunk chunk = rxChunks.front();
        rxChunks.pop_front();
        if (chunk.errorCode < 0) return chunk.errorCode;
        const std::size_t take = std::min<std::size_t>(chunk.bytes.size(), maxLen);
        if (take > 0u) {
            std::memcpy(out, chunk.bytes.data(), take);
        }
        if (take < chunk.bytes.size()) {
            ScriptedRxChunk rem;
            rem.bytes.assign(chunk.bytes.begin() + static_cast<std::ptrdiff_t>(take),
                             chunk.bytes.end());
            rxChunks.push_front(rem);
        }
        return static_cast<int>(take);
    }

    R8Clock &clock() override { return testClock; }

    void pushRxFrame(const R8I3cFrame64 &frame) {
        std::vector<std::uint8_t> v(frame.begin(), frame.end());
        rxChunks.push_back(ScriptedRxChunk(v));
    }

    void pushRxFrameSplit(const R8I3cFrame64 &frame, const std::vector<std::size_t> &sizes) {
        std::size_t off = 0u;
        for (std::size_t i = 0u; i < sizes.size() && off < 64u; ++i) {
            const std::size_t n = std::min<std::size_t>(sizes[i], 64u - off);
            std::vector<std::uint8_t> part(frame.begin() + static_cast<std::ptrdiff_t>(off),
                                           frame.begin() + static_cast<std::ptrdiff_t>(off + n));
            rxChunks.push_back(ScriptedRxChunk(part));
            off += n;
        }
        if (off < 64u) {
            std::vector<std::uint8_t> rest(frame.begin() + static_cast<std::ptrdiff_t>(off),
                                           frame.end());
            rxChunks.push_back(ScriptedRxChunk(rest));
        }
    }

    std::vector<R8UsbSerialDevice> devices;
    int openError = 0;
    int sendError = 0;
    bool connected = false;
    unsigned enumerateCalls = 0u;
    unsigned openCalls = 0u;
    unsigned closeCalls = 0u;
    unsigned sendCalls = 0u;
    unsigned receiveCalls = 0u;
    std::string lastDevPath;
    std::uint32_t lastBaud = 0u;
    std::uint32_t lastTimeoutMs = 0u;
    std::vector<R8I3cFrame64> sentFrames;
    std::deque<ScriptedRxChunk> rxChunks;
    std::vector<std::size_t> splitReplySizes;
    std::function<bool(const R8I3cFrame64 &, R8I3cFrame64 &)> autoResponder;
    VirtualTestClock testClock;
};

class MockI2cDevTransport final : public R8SmbusI2cTransport {
public:
    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *) override {
        return R8BusProbeStatus::Hit;
    }

    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, R8BusStatus *) override {
        ++readCalls;
        lastAddr = address;
        lastCmd = command;
        out = readByteValue;
        return 0;
    }

    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, R8BusStatus *) override {
        ++writeCalls;
        lastAddr = address;
        lastCmd = command;
        lastWriteBytes.assign(1u, value);
        return 0;
    }

    int readWord(std::uint8_t address, std::uint8_t command,
                 std::uint16_t &out, R8BusStatus *) override {
        ++readCalls;
        lastAddr = address;
        lastCmd = command;
        out = readWordValue;
        return 0;
    }

    int writeWord(std::uint8_t address, std::uint8_t command,
                  std::uint16_t value, R8BusStatus *) override {
        ++writeCalls;
        lastAddr = address;
        lastCmd = command;
        lastWriteBytes.clear();
        lastWriteBytes.push_back(static_cast<std::uint8_t>(value & 0xFFu));
        lastWriteBytes.push_back(static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
        return 0;
    }

    int readBlock(std::uint8_t address, const std::uint8_t *, std::size_t,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *) override {
        ++readCalls;
        lastAddr = address;
        for (std::size_t i = 0u; i < outLen; ++i) {
            out[i] = static_cast<std::uint8_t>(0xA0u + i);
        }
        return 0;
    }

    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *) override {
        ++writeCalls;
        lastAddr = address;
        lastWriteBytes.clear();
        if (cmd && cmdLen > 0u) lastWriteBytes.insert(lastWriteBytes.end(), cmd, cmd + cmdLen);
        if (data && dataLen > 0u) lastWriteBytes.insert(lastWriteBytes.end(), data, data + dataLen);
        return 0;
    }

    int resetController() override { return 0; }

    unsigned readCalls = 0u;
    unsigned writeCalls = 0u;
    std::uint8_t lastAddr = 0u;
    std::uint8_t lastCmd = 0u;
    std::uint8_t readByteValue = 0x5Au;
    std::uint16_t readWordValue = 0xBEEFu;
    std::vector<std::uint8_t> lastWriteBytes;
};

R8I3cFrame64 makeArbRx(std::uint8_t opcode,
                       std::uint8_t wrLen = 0u,
                       std::uint8_t rdLen = 0u,
                       std::uint8_t addrOrCmd = 0u,
                       const std::vector<std::uint8_t> &payload = std::vector<std::uint8_t>()) {
    R8I3cFrame64 f;
    f.fill(0u);
    f[0] = static_cast<std::uint8_t>('a');
    f[1] = static_cast<std::uint8_t>('r');
    f[2] = static_cast<std::uint8_t>('b');
    f[4] = opcode;
    f[5] = wrLen;
    f[6] = rdLen;
    f[7] = addrOrCmd;
    const std::size_t n = std::min<std::size_t>(payload.size(), 53u);
    if (n > 0u) std::memcpy(&f[11], payload.data(), n);
    return f;
}

std::string bytesToHex(const std::uint8_t *p, std::size_t n) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2u);
    for (std::size_t i = 0u; i < n; ++i) {
        out.push_back(kHex[(p[i] >> 4u) & 0x0Fu]);
        out.push_back(kHex[p[i] & 0x0Fu]);
    }
    return out;
}

void testParityAndDispatchContract() {
    const R9ParityEntry *entry = findR9ParityByFeatureId("r9.d13.i3c_suite");
    assert(entry != nullptr);
    assert(entry->domain == "D13");
    assert(entry->cliCommand == "r9-i3c");
    assert(entry->safety == R9WriteSafety::ExplicitApplyConfirm);
    assert(entry->cliSubcommands.size() == 10u);

    assert(isR9D13Command("r9-i3c"));
    assert(!isR9D13Command("r9-bt-remote"));
    assert(!isR9D13Command(""));

    // Verify exact function pointer compatibility with R9CliHandlerFn.
    typedef int (*HandlerSig)(const std::vector<std::string> &, std::ostream &, const BackendFactory &);
    HandlerSig fn = &runR9D13Command;
    assert(fn != nullptr);

    const std::string help(r9D13HelpAppendix());
    for (std::size_t i = 0u; i < entry->cliSubcommands.size(); ++i) {
        assert(help.find(entry->cliSubcommands[i]) != std::string::npos);
    }

    unsigned factoryCalls = 0u;
    BackendFactory countingFactory = [&factoryCalls]() -> std::unique_ptr<HardwareBackend> {
        ++factoryCalls;
        return std::unique_ptr<HardwareBackend>();
    };

    // Missing subcommand and unknown subcommand must return exit 2 with ZERO factory calls.
    {
        std::ostringstream out;
        assert(runR9D13Command({"r9-i3c"}, out, countingFactory) == 2);
        assert(out.str().find("\"ok\":false") != std::string::npos);
        assert(factoryCalls == 0u);
    }
    {
        std::ostringstream out;
        assert(runR9D13Command({"r9-i3c", "nonexistent-sub"}, out, countingFactory) == 2);
        assert(out.str().find("Unknown r9-i3c subcommand") != std::string::npos);
        assert(factoryCalls == 0u);
    }

    pass("testParityAndDispatchContract");
}

void testApplyGateBlocksWritesBeforeHardware() {
    unsigned factoryCalls = 0u;
    BackendFactory countingFactory = [&factoryCalls]() -> std::unique_ptr<HardwareBackend> {
        ++factoryCalls;
        return std::unique_ptr<HardwareBackend>();
    };
    auto mockUart = std::make_shared<MockI3cUartTransport>();
    auto mockI2c = std::make_shared<MockI2cDevTransport>();

    const std::vector<std::vector<std::string>> gatedCases = {
        {"r9-i3c", "master-init"},
        {"r9-i3c", "master-init", "--sequence", "ccc-reset"},
        {"r9-i3c", "master-tx", "--addr", "0x10", "--data", "01,02"},
        {"r9-i3c", "master-tx", "--transport", "i2c-dev", "--addr", "0x50", "--cmd", "0x00", "--data", "AA"},
        {"r9-i3c", "master-ccc", "--ccc", "ENEC_CCC", "--data", "0x01"},
        {"r9-i3c", "master-ccc", "--ccc", "0x8D", "--addr", "0x10"},
        {"r9-i3c", "slave-tx", "--offset", "0", "--data", "DE,AD,BE,EF"},
        {"r9-i3c", "slave-tx", "--hotjoin"}
    };

    for (std::size_t i = 0u; i < gatedCases.size(); ++i) {
        std::ostringstream out;
        const int rc = runR9D13CommandWithTransport(
            gatedCases[i], out, countingFactory, mockUart, mockI2c);
        assert(rc == 2);
        assert(out.str().find("--apply") != std::string::npos);
        assert(out.str().find("\"hardware_accessed\":false") != std::string::npos);
    }
    assert(factoryCalls == 0u);
    assert(mockUart->enumerateCalls == 0u);
    assert(mockUart->openCalls == 0u);
    assert(mockUart->sendCalls == 0u);
    assert(mockI2c->writeCalls == 0u);
    assert(mockI2c->readCalls == 0u);

    pass("testApplyGateBlocksWritesBeforeHardware");
}

void testSubWizard() {
    // 1. Full wizard -> Master
    {
        std::ostringstream out;
        const int rc = runR9D13Command(
            {"r9-i3c", "wizard", "--kind", "full", "--role", "master",
             "--static-start", "0x10", "--static-end", "0x55",
             "--hj-policy", "2", "--req-master-policy", "1", "--ibi-policy", "4",
             "--dcr-index", "19", "--list-catalogs", "--json"},
            out, BackendFactory());
        assert(rc == 0);
        const std::string s = out.str();
        assert(s.find("\"page_path\":\"0->1->2->5\"") != std::string::npos);
        assert(s.find("\"launch_target\":\"true_i3c_master\"") != std::string::npos);
        assert(s.find("\"kit_size_bytes\":152") != std::string::npos);
        assert(s.find("\"round_trip_verified\":true") != std::string::npos);
        assert(s.find("\"master_dcr_name\":\"DCR_System_Controller\"") != std::string::npos);
        assert(s.find("\"class_inventory_count\":42") != std::string::npos);
        assert(s.find("\"hardware_accessed\":false") != std::string::npos);
    }

    // 2. Full wizard -> Slave + impersonation
    {
        std::ostringstream out;
        const int rc = runR9D13Command(
            {"r9-i3c", "wizard", "--kind", "full", "--role", "slave",
             "--impersonate", "--impersonate-addr", "0x24"},
            out, BackendFactory());
        assert(rc == 0);
        const std::string s = out.str();
        assert(s.find("\"page_path\":\"0->3->4->5\"") != std::string::npos);
        assert(s.find("\"launch_target\":\"i3c_i2c_slave\"") != std::string::npos);
        assert(s.find("\"impersonate_en\":true") != std::string::npos);
        assert(s.find("\"impersonate_dyn_addr\":\"0x24\"") != std::string::npos);
    }

    // 3. SlaveOnly & Cancel
    {
        std::ostringstream out;
        assert(runR9D13Command({"r9-i3c", "wizard", "--kind", "slave"}, out, BackendFactory()) == 0);
        assert(out.str().find("\"page_path\":\"3->4->5\"") != std::string::npos);
    }
    {
        std::ostringstream out;
        assert(runR9D13Command({"r9-i3c", "wizard", "--kind", "master", "--cancel"}, out, BackendFactory()) == 0);
        assert(out.str().find("\"launch_target\":\"none\"") != std::string::npos);
        assert(out.str().find("\"finish_code\":0") != std::string::npos);
    }

    // 4. --kit-hex 0x98 round-trip (D13-BUG-1 regression: +0x7f pad, +0x80 slaveTimingDword,
    //    validatePage mirrors [+0x90..+0x93] -> [+0x88..+0x8b] and kit[0x00] -> kit[0x8e], kit[0x6b])
    {
        R8I3cSelectionKit k = R8I3cSelectionKit::makeMainWindowDefaults();
        k.spikeFilter = 1u;
        k.masterBcr = 0x67u;
        k.pidPartId = 0x1234u;
        k.pidInstanceId = 0x05u;
        k.pidDescriptor = 0x0321u;
        k.impersonateDynAddr = 0x32u;
        const std::array<std::uint8_t, R8I3cSelectionKit::kRawStructBytes> raw = k.serializeTo0x98();
        assert(raw[0x7Fu] == 0x00u);
        assert(raw[0x80u] == 0x0Au && raw[0x81u] == 0x00u &&
               raw[0x82u] == 0x00u && raw[0x83u] == 0x00u);
        assert(std::memcmp(&raw[0x88u], &raw[0x90u], 4u) == 0);
        assert(raw[0x8Eu] == 0x01u && raw[0x6Bu] == 0x01u);
        const std::string kitHex = bytesToHex(raw.data(), raw.size());
        std::ostringstream out;
        assert(runR9D13Command({"r9-i3c", "wizard", "--kind", "master", "--kit-hex", kitHex},
                               out, BackendFactory()) == 0);
        assert(out.str().find("\"master_bcr\":\"0x67\"") != std::string::npos);
        assert(out.str().find("\"impersonate_dyn_addr\":\"0x32\"") != std::string::npos);
        assert(out.str().find("\"round_trip_verified\":true") != std::string::npos);
    }

    // 5. Offline capture JSON
    {
        const std::string cap =
            "{\"schema\":1,\"pci_vendor\":32902,\"board\":\"global\","
            "\"action\":\"r84-i3c-wizard\",\"inputs\":"
            "{\"wizard_kind\":\"full\",\"is_master\":true,\"dcr_index\":19}}";
        TempFileGuard tf("wizard_cap.json", cap);
        std::ostringstream out;
        assert(runR9D13Command({"r9-i3c", "wizard", "--capture", tf.path(), "--edit", "is_master=false"},
                               out, BackendFactory()) == 0);
        assert(out.str().find("\"i3c_i2c_slave\"") != std::string::npos);
    }

    pass("testSubWizard");
}

void testSubMasterInit() {
    // 1. Offline --list-steps (34 exact steps)
    {
        std::ostringstream out;
        assert(runR9D13Command({"r9-i3c", "master-init", "--list-steps"}, out, BackendFactory()) == 0);
        assert(out.str().find("\"total_steps\":34") != std::string::npos);
        assert(out.str().find("reset_num_static_slavenum") != std::string::npos);
        assert(out.str().find("set_buscon") != std::string::npos);
    }

    // 2. Live 34-step Bus Init with mock UART auto-responder
    {
        auto mockUart = std::make_shared<MockI3cUartTransport>();
        mockUart->autoResponder = [](const R8I3cFrame64 &tx, R8I3cFrame64 &rx) -> bool {
            const std::uint8_t op = tx[4];
            if (op == R8I3cMasterController::kOpUpdateStatus) {
                std::vector<std::uint8_t> p(8u, 0u);
                p[0] = 0x05u; // D13-G-01: bit0=ack, bit2=parError
                p[1] = 0x34u; p[2] = 0x12u; // readBytes = 0x1234
                p[4] = 0x09u; // interruptBytes = 9
                p[5] = 1u;    // staticSlaveCount
                p[6] = 2u;    // dynamicSlaveCount -> 0x10, 0x12
                rx = makeArbRx(op, 0u, 0u, 0u, p);
                return true;
            }
            if (op == R8I3cMasterController::kOpStaticScan) {
                rx = makeArbRx(op, 2u, 0u, 0u, {0x20u, 0x22u});
                return true;
            }
            if (op == R8I3cMasterController::kOpEntdaa) {
                rx = makeArbRx(op, 0u, 2u, 0u);
                return true;
            }
            if (op == R8I3cMasterController::kOpGetBusChar) {
                // D13-G-02: p[2..3]=maxWrLen/maxRdLen, p[4..5]=staticAddrStart<<1 / staticAddrEnd<<1
                std::vector<std::uint8_t> p(10u, 0u);
                p[2] = 0x40u; // maxWrLen = 64
                p[3] = 0x80u; // maxRdLen = 128
                p[4] = 0x20u; // staticAddrStart << 1 (0x10)
                p[5] = 0xAAu; // staticAddrEnd << 1 (0x55)
                p[6] = 0x26u; // hj=2, req=1, ibi=2
                p[7] = 0x67u; // bcr
                p[8] = 0x13u; // dcr
                rx = makeArbRx(op, 0u, 0u, 0u, p);
                return true;
            }
            return false;
        };

        std::ostringstream out;
        const int rc = runR9D13CommandWithTransport(
            {"r9-i3c", "master-init", "--sequence", "full34", "--configure-comport",
             "--port", "/dev/ttyACM9", "--apply"},
            out, BackendFactory(), mockUart);
        assert(rc == 0);
        const std::string s = out.str();
        assert(s.find("\"steps_completed\":34") != std::string::npos);
        assert(s.find("\"total_steps\":34") != std::string::npos);
        assert(s.find("\"device_path\":\"/dev/ttyACM9\"") != std::string::npos);
        assert(s.find("\"dynamic_slave_count\":2") != std::string::npos);
        assert(s.find("\"ack\":true") != std::string::npos);
        assert(s.find("\"slave_stop_prematurely\":false") != std::string::npos);
        assert(s.find("\"par_error\":true") != std::string::npos);
        assert(s.find("\"crc_error\":false") != std::string::npos);
        assert(s.find("\"read_bytes\":4660") != std::string::npos);
        assert(s.find("\"interrupt_bytes\":9") != std::string::npos);
        assert(mockUart->lastDevPath == "/dev/ttyACM9");
        assert(mockUart->sentFrames.size() >= 35u);
        assert(mockUart->sentFrames[0][4] == R8I3cMasterController::kOpConfigureMaster);

        // Also test get-bus-char and update-bus (D13-G-02 + D13-BUG-2: payload[9] / frame[20] MUST be 0x00!)
        std::ostringstream outBc;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-init", "--sequence", "get-bus-char", "--apply"},
            outBc, BackendFactory(), mockUart) == 0);
        assert(outBc.str().find("\"max_wr_len\":64") != std::string::npos);
        assert(outBc.str().find("\"max_rd_len\":128") != std::string::npos);
        assert(outBc.str().find("\"bcr\":\"0x67\"") != std::string::npos);
        assert(outBc.str().find("\"static_addr_start\":\"0x10\"") != std::string::npos);
        assert(outBc.str().find("\"static_addr_end\":\"0x55\"") != std::string::npos);

        std::ostringstream outUb;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-init", "--sequence", "update-bus", "--apply"},
            outUb, BackendFactory(), mockUart) == 0);
        assert(!mockUart->sentFrames.empty());
        assert(mockUart->sentFrames.back()[4] == R8I3cMasterController::kOpUpdateBus);
        assert(mockUart->sentFrames.back()[20] == 0x00u);

        // Direct updateBus() check with spikeFilter = 1u still emits frame[20] == 0x00u.
        {
            R8I3cUartSession directSess(*mockUart);
            assert(directSess.openMatchingStm32().error == 0);
            R8I3cSelectionKit sfKit = R8I3cSelectionKit::makeMainWindowDefaults();
            sfKit.spikeFilter = 1u;
            R8I3cMasterController directMaster(directSess, sfKit);
            assert(directMaster.kit().spikeFilter == 1u);
            assert(directMaster.updateBus() == 0);
            assert(mockUart->sentFrames.back()[4] == R8I3cMasterController::kOpUpdateBus);
            assert(mockUart->sentFrames.back()[20] == 0x00u);
        }
    }

    pass("testSubMasterInit");
}

void testSubMasterTx() {
    auto mockUart = std::make_shared<MockI3cUartTransport>();
    mockUart->autoResponder = [](const R8I3cFrame64 &tx, R8I3cFrame64 &rx) -> bool {
        const std::uint8_t op = tx[4];
        if (op == R8I3cMasterController::kOpHdrDdrRead) {
            // Two big-endian 16-bit words at rx[11..14]: 0x1234, 0xABCD
            rx = makeArbRx(op, 0u, 4u, tx[7], {0x12u, 0x34u, 0xABu, 0xCDu});
            return true;
        }
        if (op == R8I3cMasterController::kOpI3cSdrRead) {
            if (tx[6] == 3u) {
                // SMBus Block Read (rdLen = 2 + 1 = 3): leading count=2 followed by {0xC1, 0xC2}
                rx = makeArbRx(op, 0u, 3u, tx[7], {2u, 0xC1u, 0xC2u});
            } else {
                rx = makeArbRx(op, 0u, 2u, tx[7], {0x55u, 0xAAu});
            }
            return true;
        }
        return false;
    };

    // 1. Private I3C write
    {
        std::ostringstream out;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-tx", "--mode", "private", "--addr", "0x10",
             "--data", "0xDE,0xAD,0xBE,0xEF", "--apply"},
            out, BackendFactory(), mockUart) == 0);
        assert(out.str().find("\"sent_opcode\":\"0x0c\"") != std::string::npos);
        assert(out.str().find("\"frame_sent\":true") != std::string::npos);
    }

    // 2. HDR-DDR write SafeHardwareWrite (0x06) vs FaithfulElfReplay (S10-B4 no-op witness)
    {
        std::ostringstream outSafe;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-tx", "--mode", "hdr-ddr-write", "--addr", "0x10",
             "--cmd", "0x22", "--words", "0x1234,0x5678", "--apply"},
            outSafe, BackendFactory(), mockUart) == 0);
        assert(outSafe.str().find("\"sent_opcode\":\"0x06\"") != std::string::npos);
        assert(outSafe.str().find("\"hdr_ddr_noop_witness\":false") != std::string::npos);

        std::ostringstream outFaithful;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-tx", "--mode", "hdr-ddr-write", "--addr", "0x10",
             "--cmd", "0x22", "--words", "0x1234", "--policy", "faithful", "--apply"},
            outFaithful, BackendFactory(), mockUart) == 0);
        assert(outFaithful.str().find("\"frame_sent\":false") != std::string::npos);
        assert(outFaithful.str().find("\"hdr_ddr_noop_witness\":true") != std::string::npos);
    }

    // 3. HDR-DDR read SafeHardwareWrite aligned words (both --rd-len and --words-count)
    {
        std::ostringstream out;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-tx", "--mode", "hdr-ddr-read", "--addr", "0x10",
             "--cmd", "0x01", "--rd-len", "2", "--apply"},
            out, BackendFactory(), mockUart) == 0);
        assert(out.str().find("\"0x1234\"") != std::string::npos);
        assert(out.str().find("\"0xabcd\"") != std::string::npos);

        std::ostringstream outWc;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-tx", "--mode", "hdr-ddr-read", "--addr", "0x10",
             "--cmd", "0x01", "--words-count", "2", "--apply"},
            outWc, BackendFactory(), mockUart) == 0);
        assert(outWc.str().find("\"0x1234\"") != std::string::npos);
    }

    // 4. I3C SMBus Word read + D13-G-03 SMBus Block write/read (count byte)
    {
        std::ostringstream out;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-tx", "--mode", "i3c-word", "--addr", "0x10",
             "--cmd", "0x05", "--rd-len", "2", "--apply"},
            out, BackendFactory(), mockUart) == 0);
        assert(out.str().find("\"rx_hex\":\"55aa\"") != std::string::npos);

        std::ostringstream outBlkW;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-tx", "--mode", "i3c-block", "--addr", "0x10",
             "--cmd", "0x09", "--data", "AA,BB", "--apply"},
            outBlkW, BackendFactory(), mockUart) == 0);
        assert(mockUart->sentFrames.back()[5] == 4u && mockUart->sentFrames.back()[12] == 2u &&
               mockUart->sentFrames.back()[13] == 0xAAu && mockUart->sentFrames.back()[14] == 0xBBu);

        std::ostringstream outBlkR;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-tx", "--mode", "i3c-block", "--addr", "0x10",
             "--cmd", "0x09", "--rd-len", "2", "--apply"},
            outBlkR, BackendFactory(), mockUart) == 0);
        assert(mockUart->sentFrames.back()[6] == 3u);
        assert(outBlkR.str().find("\"rx_hex\":\"c1c2\"") != std::string::npos);
    }

    // 5. Linux i2c-dev fallback transport
    {
        auto mockI2c = std::make_shared<MockI2cDevTransport>();
        std::ostringstream outW;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-tx", "--transport", "i2c-dev", "--mode", "i2c-byte",
             "--addr", "0x50", "--cmd", "0x08", "--data", "0x77", "--apply"},
            outW, BackendFactory(), mockUart, mockI2c) == 0);
        assert(mockI2c->writeCalls == 1u && mockI2c->lastAddr == 0xA0u && mockI2c->lastCmd == 0x08u);

        std::ostringstream outR;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-tx", "--transport", "i2c-dev", "--mode", "i2c-byte",
             "--addr", "0x50", "--cmd", "0x08", "--rd-len", "1", "--apply"},
            outR, BackendFactory(), mockUart, mockI2c) == 0);
        assert(mockI2c->readCalls == 1u);
        assert(outR.str().find("\"rx_hex\":\"5a\"") != std::string::npos);
    }

    // 6. Offline capture JSON (r84-i3c-master-ops)
    {
        const std::string cap =
            "{\"schema\":1,\"pci_vendor\":32902,\"board\":\"global\","
            "\"action\":\"r84-i3c-master-ops\",\"inputs\":"
            "{\"policy\":\"safe\",\"start_tx_mode\":3,\"addr7\":126,\"wr_payload\":[0,1],"
            "\"ccc_index\":41,\"def_byte_index\":13,\"error_mask\":16}}";
        TempFileGuard tf("master_ops_cap.json", cap);
        std::ostringstream out;
        assert(runR9D13Command({"r9-i3c", "master-tx", "--capture", tf.path()},
                               out, BackendFactory()) == 0);
        assert(out.str().find("GETPID_DIRECT_CCC 0x8D") != std::string::npos);
        assert(out.str().find("TESTPAT 0x5A") != std::string::npos);
    }

    // 7. Production runR9D13Command lazy BackendFactory check (invoked only after --apply passes)
    {
        unsigned factoryCalls = 0u;
        BackendFactory countingFactory = [&factoryCalls]() -> std::unique_ptr<HardwareBackend> {
            ++factoryCalls;
            return std::unique_ptr<HardwareBackend>();
        };
        std::ostringstream out;
        const int rc = runR9D13Command(
            {"r9-i3c", "master-tx", "--addr", "0x10", "--data", "01", "--apply"},
            out, countingFactory);
        assert(rc == 3);
        assert(factoryCalls == 1u);
        assert(out.str().find("\"ok\":false") != std::string::npos);
    }

    pass("testSubMasterTx");
}

void testSubMasterCcc() {
    // 1. Offline catalog listing (57 CCCs + 33 DefBytes)
    {
        std::ostringstream out;
        assert(runR9D13Command({"r9-i3c", "master-ccc", "--list"}, out, BackendFactory()) == 0);
        const std::string s = out.str();
        assert(s.find("\"ccc_count\":57") != std::string::npos);
        assert(s.find("\"def_byte_count\":33") != std::string::npos);
        assert(s.find("GETPID_DIRECT_CCC 0x8D") != std::string::npos);
        assert(s.find("TESTPAT 0x5A") != std::string::npos);
    }

    auto mockUart = std::make_shared<MockI3cUartTransport>();

    // 2. Broadcast CCC write (ENEC 0x00 -> opcode 0x08)
    {
        std::ostringstream out;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-ccc", "--ccc", "ENEC_CCC", "--data", "0x01", "--apply"},
            out, BackendFactory(), mockUart) == 0);
        assert(out.str().find("\"sent_opcode\":\"0x08\"") != std::string::npos);
        assert(out.str().find("\"addr7\":\"0x7e\"") != std::string::npos);
    }

    // 3. Direct CCC read (short mnemonic GETPID -> 0x8D, auto rd_len=6 -> opcode 0x03)
    {
        std::ostringstream out;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-ccc", "--ccc", "GETPID", "--addr", "0x10", "--apply"},
            out, BackendFactory(), mockUart) == 0);
        assert(out.str().find("\"sent_opcode\":\"0x03\"") != std::string::npos);
        assert(out.str().find("\"ccc_hex\":\"0x8d\"") != std::string::npos);
        assert(out.str().find("\"rd_len\":6") != std::string::npos);
    }

    // 4. Defining-Byte Direct CCC (0x95 + TESTPAT 0x5A -> opcode 0x01)
    {
        std::ostringstream out;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "master-ccc", "--ccc", "0x95", "--def-byte", "TESTPAT",
             "--addr", "0x10", "--apply"},
            out, BackendFactory(), mockUart) == 0);
        assert(out.str().find("\"sent_opcode\":\"0x01\"") != std::string::npos);
        assert(out.str().find("\"def_byte_hex\":\"0x5a\"") != std::string::npos);
        assert(mockUart->sentFrames.back()[9] == 1u);
        assert(mockUart->sentFrames.back()[10] == 0x5Au);
    }

    pass("testSubMasterCcc");
}

void testSubSlaveStatusTxRx() {
    // 1. Offline slave-status 16-byte payload unpack
    {
        // w0: b0=0xD5 (inWrite|readDone|roleChanged|i3cMode|addrAssigned), b1=0x15 (tbit|ddrPar|ddrCrc),
        //     curOff=0x2A, newAddr=0x18
        // w1: bytesSent=0x0040 (64), bytesWrittenTo=0x0020 (32)
        // w2: totalSlaves=3, odr=7, maxWrLenOut=0x0100 (256)
        // w3: maxRdLenOut=0x0080 (128), ibiLenOut=16
        const std::string hex16 = "d5152a18 40002000 03070001 80001000";
        std::ostringstream out;
        assert(runR9D13Command(
            {"r9-i3c", "slave-status", "--hex", hex16, "--initial-offset", "5"},
            out, BackendFactory()) == 0);
        const std::string s = out.str();
        assert(s.find("\"current_offset_hex\":\"0x2a\"") != std::string::npos);
        assert(s.find("\"new_assigned_address_hex\":\"0x18\"") != std::string::npos);
        assert(s.find("\"address_assigned\":true") != std::string::npos);
        assert(s.find("\"i3c_mode\":true") != std::string::npos);
        assert(s.find("\"ddr_crc_error\":true") != std::string::npos);
        assert(s.find("\"bytes_sent\":64") != std::string::npos);
        assert(s.find("\"bytes_written_to\":32") != std::string::npos);
        assert(s.find("\"max_wr_len_out\":256") != std::string::npos);
        assert(s.find("\"max_rd_len_out\":128") != std::string::npos);
        assert(s.find("\"total_slaves\":3") != std::string::npos);
        assert(s.find("\"ibi_len_out\":16") != std::string::npos);
        assert(s.find("\"initial_offset\":5") != std::string::npos);
    }

    // 2. Live slave-status (Read-Only: NO --apply needed!) + --drain-events
    {
        auto mockUart = std::make_shared<MockI3cUartTransport>();
        mockUart->autoResponder = [](const R8I3cFrame64 &tx, R8I3cFrame64 &rx) -> bool {
            if (tx[4] == R8I3cSlaveController::kOpUpdateStatus) {
                rx = makeArbRx(tx[4], 0u, 16u, 0u,
                               {0xC0u, 0x00u, 0x04u, 0x22u,
                                0x10u, 0x00u, 0x08u, 0x00u,
                                0x02u, 0x05u, 0x40u, 0x00u,
                                0x40u, 0x00u, 0x08u, 0x00u});
                return true;
            }
            return false;
        };
        // Pre-queue an async HotJoin event (0x2b) ahead of status ACK to verify async preservation!
        mockUart->pushRxFrame(makeArbRx(R8I3cSlaveController::kOpHotJoin, 0u, 0u, 0x22u));

        std::ostringstream out;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "slave-status", "--drain-events"},
            out, BackendFactory(), mockUart) == 0);
        const std::string s = out.str();
        assert(s.find("\"new_assigned_address_hex\":\"0x22\"") != std::string::npos);
        assert(s.find("\"hot_join_acked\":true") != std::string::npos);
    }

    // 3. Live slave-tx (REQUIRES --apply!) checking S10-B5 safe fix vs faithful witness
    {
        auto mockUart = std::make_shared<MockI3cUartTransport>();
        std::ostringstream outSafe;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "slave-tx", "--offset", "0x20", "--data", "DE,AD,BE,EF", "--apply"},
            outSafe, BackendFactory(), mockUart) == 0);
        assert(outSafe.str().find("\"tx_opcode\":\"0x29\"") != std::string::npos);
        assert(outSafe.str().find("\"tx_first_payload_byte\":\"0xde\"") != std::string::npos);
        assert(outSafe.str().find("\"legacy_tx_payload_misdirected_witnessed\":false") != std::string::npos);
        assert(mockUart->sentFrames.back()[11] == 0xDEu && mockUart->sentFrames.back()[14] == 0xEFu);

        std::ostringstream outFaith;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "slave-tx", "--offset", "0x20", "--data", "DE,AD", "--policy", "faithful", "--apply"},
            outFaith, BackendFactory(), mockUart) == 0);
        assert(outFaith.str().find("\"tx_first_payload_byte\":\"0x00\"") != std::string::npos);
        assert(outFaith.str().find("\"legacy_tx_payload_misdirected_witnessed\":true") != std::string::npos);

        // Full 256-byte write (8 x 32-byte frames) + HotJoin + ReqMaster
        mockUart->sentFrames.clear();
        std::ostringstream outFull;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "slave-tx", "--full-256", "--data", "01,02,03,04",
             "--hotjoin", "--req-master", "--apply"},
            outFull, BackendFactory(), mockUart) == 0);
        assert(outFull.str().find("\"bytes_written\":256") != std::string::npos);
        assert(outFull.str().find("\"hotjoin_enabled\":true") != std::string::npos);
        assert(outFull.str().find("\"mastership_requested\":true") != std::string::npos);
        assert(mockUart->sentFrames.size() == 10u); // 1 hotjoin + 1 req-master + 8 x 32B TX
    }

    // 4. Offline slave-rx S10-B6 bounded 60-byte "mes" frame decode (no NUL in 64B!)
    {
        R8I3cFrame64 mes;
        mes.fill(static_cast<std::uint8_t>('Z'));
        mes[0] = 'm';
        mes[1] = 'e';
        mes[2] = 's';
        mes[3] = ' ';
        const std::string hex64 = bytesToHex(mes.data(), mes.size());
        std::ostringstream out;
        assert(runR9D13Command({"r9-i3c", "slave-rx", "--frame-hex", hex64}, out, BackendFactory()) == 0);
        assert(out.str().find("\"frame_kind\":\"mes\"") != std::string::npos);
        assert(out.str().find("\"legacy_mesg_overflow_risk_witnessed\":true") != std::string::npos);
        const std::string expected60(60u, 'Z');
        assert(out.str().find("\"" + expected60 + "\"") != std::string::npos);
    }

    // 5. Live slave-rx with split partial reads (verifies S10-B2 reassembly end-to-end!)
    {
        auto mockUart = std::make_shared<MockI3cUartTransport>();
        mockUart->splitReplySizes = {11u, 17u, 20u, 16u};
        mockUart->autoResponder = [](const R8I3cFrame64 &tx, R8I3cFrame64 &rx) -> bool {
            if (tx[4] == R8I3cSlaveController::kOpGetRxBuffer) {
                std::vector<std::uint8_t> payload(32u, 0u);
                for (std::size_t i = 0u; i < 32u; ++i) {
                    payload[i] = static_cast<std::uint8_t>(tx[7] + i);
                }
                rx = makeArbRx(tx[4], 0u, tx[6], tx[7], payload);
                return true;
            }
            return false;
        };

        std::ostringstream out;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "slave-rx", "--offset", "0x10", "--len", "4"},
            out, BackendFactory(), mockUart) == 0);
        assert(out.str().find("\"rx_hex\":\"10111213\"") != std::string::npos);

        // Full 256-byte RX read
        std::ostringstream out256;
        assert(runR9D13CommandWithTransport(
            {"r9-i3c", "slave-rx", "--full-256"},
            out256, BackendFactory(), mockUart) == 0);
        assert(out256.str().find("\"length\":256") != std::string::npos);
        assert(out256.str().find("0001020304050607") != std::string::npos);
    }

    // 6. Offline capture JSON (r84-i3c-slave-ops) & live timeout propagation (-ETIMEDOUT -> exit 3)
    {
        const std::string cap =
            "{\"schema\":1,\"pci_vendor\":32902,\"board\":\"global\","
            "\"action\":\"r84-i3c-slave-ops\",\"inputs\":"
            "{\"policy\":\"safe\",\"tx_offset\":16,\"tx_payload\":[170,187],"
            "\"event_opcode\":43,\"event_arg\":34}}";
        TempFileGuard tf("slave_ops_cap.json", cap);
        std::ostringstream out;
        assert(runR9D13Command({"r9-i3c", "slave-status", "--capture", tf.path()},
                               out, BackendFactory()) == 0);
        assert(out.str().find("\"0xAA\"") != std::string::npos);
        assert(out.str().find("\"event_hotjoin_acked\"") != std::string::npos);
    }
    {
        auto silentUart = std::make_shared<MockI3cUartTransport>();
        std::ostringstream out;
        const int rc = runR9D13CommandWithTransport(
            {"r9-i3c", "slave-status", "--ack-timeout-ms", "10"},
            out, BackendFactory(), silentUart);
        assert(rc == 3);
        assert(out.str().find("timed out") != std::string::npos);
    }

    pass("testSubSlaveStatusTxRx");
}

void testSubGridAndFormulaEvaluation() {
    // 1. Register grid view modes (Byte 4x16 -> Word 4x8 -> Dword 4x4) + item roles + completions
    {
        std::ostringstream outDword;
        assert(runR9D13Command(
            {"r9-i3c", "grid", "--size", "64", "--view", "dword",
             "--hex", "78,56,34,12,ef,be,ad,de",
             "--set", "1,0=CAFEBABE;2,0=00001234",
             "--completions-col", "0"},
            outDword, BackendFactory()) == 0);
        const std::string s = outDword.str();
        assert(s.find("\"dimensions\":\"4x4\"") != std::string::npos);
        assert(s.find("\"col_width_chars\":8") != std::string::npos);
        assert(s.find("\"12345678\"") != std::string::npos);
        assert(s.find("\"DEADBEEF\"") != std::string::npos);
        assert(s.find("\"alignment_role\":\"0x82\"") != std::string::npos);
        assert(s.find("\"foreground_role\":9") != std::string::npos);
        // delegateColumnCompletions skips row 0 ("12345678") and includes row 1 & 2 ("CAFEBABE", "1234")
        assert(s.find("\"delegate_completions\":[\"CAFEBABE\",\"1234\",\"0\"]") != std::string::npos);
    }

    // 2. CSV file import + spreadsheet cell formula evaluation (SUM, AVG, MIN, MAX, XOR, chained refs, R0C0)
    {
        const std::string csv =
            "# I3C test spreadsheet\n"
            "10,20,30,40,=SUM(A1:D1),=AVG(A1:D1),=MIN(A1:D1),=MAX(A1:D1),=XOR(A1:D1),=R0C0+0x05,=E1+1\n"
            "01,02,03,04,=A2+B2*C2,=OR(A2,0x80),=AND(0xFF,D2)\n";
        TempFileGuard tf("grid_eval.csv", csv);

        std::ostringstream out;
        assert(runR9D13Command(
            {"r9-i3c", "grid", "--size", "64", "--view", "byte",
             "--file", tf.path(),
             "--formula", "=COUNT(A1:D1)+SUM(A2:D2)"},
            out, BackendFactory()) == 0);
        const std::string s = out.str();
        // Row 0 literals: 0x10(16), 0x20(32), 0x30(48), 0x40(64)
        // SUM=160 (0xA0), AVG=40 (0x28), MIN=16 (0x10), MAX=64 (0x40), XOR=0x40, R0C0+5=0x15, E1+1=0xA1
        assert(s.find("\"hex\":\"A0\"") != std::string::npos);
        assert(s.find("\"hex\":\"A1\"") != std::string::npos);
        assert(s.find("\"hex\":\"28\"") != std::string::npos);
        assert(s.find("\"hex\":\"15\"") != std::string::npos);
        // Row 1: 1+2*3=7, 1|0x80=0x81, 0xFF&4=4
        assert(s.find("\"hex\":\"81\"") != std::string::npos);
        // Standalone formula: COUNT(A1:D1)=4 + SUM(A2:D2)=1+2+3+4=10 -> 14 (0xe)
        assert(s.find("\"value\":14") != std::string::npos);
        assert(s.find("\"hex\":\"0xe\"") != std::string::npos);
    }

    // 3. Negative formula tests: cycle, divide-by-zero, cell overflow, int64 arithmetic overflow
    {
        std::ostringstream outCycle;
        assert(runR9D13Command(
            {"r9-i3c", "grid", "--set", "A1==B1;B1==A1"},
            outCycle, BackendFactory()) == 2);
        assert(outCycle.str().find("Circular") != std::string::npos);

        std::ostringstream outDiv0;
        assert(runR9D13Command(
            {"r9-i3c", "grid", "--formula", "=10/0"},
            outDiv0, BackendFactory()) == 2);
        assert(outDiv0.str().find("zero") != std::string::npos);

        std::ostringstream outRange;
        assert(runR9D13Command(
            {"r9-i3c", "grid", "--view", "byte", "--set", "A1==0x1FF"},
            outRange, BackendFactory()) == 2);
        assert(outRange.str().find("range") != std::string::npos);

        std::ostringstream outOverflow;
        assert(runR9D13Command(
            {"r9-i3c", "grid", "--formula", "=0x7FFFFFFFFFFFFFFF+1"},
            outOverflow, BackendFactory()) == 2);
        assert(outOverflow.str().find("overflow") != std::string::npos);
    }

    // 4. Offline capture JSON (r84-i3c-spreadsheet) + edit
    {
        const std::string cap =
            "{\"schema\":1,\"pci_vendor\":32902,\"board\":\"global\","
            "\"action\":\"r84-i3c-spreadsheet\",\"inputs\":"
            "{\"buffer_bytes\":64,\"view_mode\":\"word\",\"bytes\":[52,18,205,171]}}";
        TempFileGuard tf("grid_cap.json", cap);
        std::ostringstream out;
        assert(runR9D13Command(
            {"r9-i3c", "grid", "--capture", tf.path(), "--edit", "cell_0_0=BEEF"},
            out, BackendFactory()) == 0);
        assert(out.str().find("\"4x8\"") != std::string::npos);
        assert(out.str().find("\"BEEF\"") != std::string::npos);
    }

    pass("testSubGridAndFormulaEvaluation");
}

void testSubDecodeErrorAndEntdaa() {
    // 1. decode-error --list-table (all 24 entries + D13-G-06 fixed strings)
    {
        std::ostringstream out;
        assert(runR9D13Command({"r9-i3c", "decode-error", "--list-table"}, out, BackendFactory()) == 0);
        assert(out.str().find("\"table_count\":24") != std::string::npos);
        assert(out.str().find("Ill Format CCC") != std::string::npos);
        assert(out.str().find("Invalid Broadcast Address") != std::string::npos);
        assert(out.str().find("Par Error when Wr") != std::string::npos);
        assert(out.str().find("Par Error When SetDASA") != std::string::npos);
        assert(out.str().find("RxTx FIFO ov/underun") != std::string::npos);
        assert(out.str().find("DAA Error") != std::string::npos);
    }

    // 2. decode-error SafeHardwareWrite vs FaithfulElfReplay (S10-B7 / D13-G-06)
    {
        std::ostringstream outSafe;
        assert(runR9D13Command(
            {"r9-i3c", "decode-error", "--mask", "0x00200011", "--policy", "safe"},
            outSafe, BackendFactory()) == 0);
        const std::string s = outSafe.str();
        assert(s.find("\"error_count\":2") != std::string::npos);
        assert(s.find("\"Data Corrupt\"") != std::string::npos);
        assert(s.find("\"I3C Not Allowed\"") != std::string::npos);
        assert(s.find("\"combined_log\":\"I3C Error ") != std::string::npos);
        assert(s.find("Target Address Hex") == std::string::npos);
        assert(s.find("\"legacy_multi_bit_fanout_witnessed\":false") != std::string::npos);
        assert(s.find("\"legacy_non_nul_bleed_witnessed\":false") != std::string::npos);

        std::ostringstream outFaith;
        assert(runR9D13Command(
            {"r9-i3c", "decode-error", "--mask", "0x00200011", "--policy", "faithful"},
            outFaith, BackendFactory()) == 0);
        const std::string f = outFaith.str();
        assert(f.find("\"combined_log\":\"I3C Error ") != std::string::npos);
        assert(f.find("Target Address Hex") == std::string::npos);
        assert(f.find("\"legacy_multi_bit_fanout_witnessed\":true") != std::string::npos);
        assert(f.find("\"legacy_non_nul_bleed_witnessed\":true") != std::string::npos);
    }

    // 3. decode-error --frame-hex (64-byte opcode 0x1d frame with LE32 0x00020010 at [11..14])
    {
        R8I3cFrame64 errFrame = makeArbRx(
            R8I3cMasterController::kOpAsyncError, 0u, 4u, 0u, {0x10u, 0x00u, 0x02u, 0x00u});
        std::ostringstream out;
        assert(runR9D13Command(
            {"r9-i3c", "decode-error", "--frame-hex", bytesToHex(errFrame.data(), errFrame.size())},
            out, BackendFactory()) == 0);
        assert(out.str().find("\"error_count\":2") != std::string::npos);
        assert(out.str().find("\"Ill Format CCC\"") != std::string::npos);
        assert(out.str().find("\"TIMEOUT\"") != std::string::npos);
    }

    // 4. decode-entdaa --payload-hex (18 bytes) & --frame-hex & --file & --capture
    {
        // [11..28] (18 bytes):
        //   maxDataSpeedLimit=1, ibiReqCapable=1, ibiPayload=1, offlineCapable=0,
        //   virtualTargetSupport=1, advancedCapabilities=1, deviceRole=2, pad[18]=0,
        //   dcr[19..22]=0x00000013 (DCR_System_Controller),
        //   mipiMid[23..24]=0x0104 (LE: 04,01), idtsel[25]=1,
        //   partId[26..27]=0x2345 (LE: 45,23), mipiId[28]=0x0A
        const std::string payload18 =
            "01 01 01 00 01 01 02 00 13 00 00 00 04 01 01 45 23 0a";

        std::ostringstream outSafe;
        assert(runR9D13Command(
            {"r9-i3c", "decode-entdaa", "--payload-hex", payload18, "--policy", "safe"},
            outSafe, BackendFactory()) == 0);
        const std::string s = outSafe.str();
        assert(s.find("\"max_data_speed_limit\":1") != std::string::npos);
        assert(s.find("\"device_role\":2") != std::string::npos);
        assert(s.find("\"dcr_name\":\"DCR_System_Controller\"") != std::string::npos);
        assert(s.find("\"mipi_mid_hex\":\"0x0104\"") != std::string::npos);
        assert(s.find("\"idtsel\":1") != std::string::npos);
        assert(s.find("\"part_id_hex\":\"0x2345\"") != std::string::npos);
        assert(s.find("\"mipi_id_hex\":\"0x0a\"") != std::string::npos);
        assert(s.find("ENTDAA Slave BCR ") != std::string::npos);
        assert(s.find("v_clamp2") == std::string::npos);
        assert(s.find("\"legacy_entdaa_bcr_dcr_clobbered_witnessed\":false") != std::string::npos);
        assert(s.find("\"legacy_vclamp2_bleed_witnessed\":false") != std::string::npos);

        // FaithfulElfReplay D13-G-06 real uStack_448 BCR/DCR overwrite witness (PID line only)
        std::ostringstream outFaith;
        assert(runR9D13Command(
            {"r9-i3c", "decode-entdaa", "--payload-hex", payload18, "--policy", "faithful"},
            outFaith, BackendFactory()) == 0);
        assert(outFaith.str().find("\"formatted_log\":\"PID MIPIMID 0x104,IDTSEL 0x1,PartID 0x2345,MIPIID 0xa,\"") != std::string::npos);
        assert(outFaith.str().find("v_clamp2") == std::string::npos);
        assert(outFaith.str().find("\"legacy_entdaa_bcr_dcr_clobbered_witnessed\":true") != std::string::npos);
        assert(outFaith.str().find("\"legacy_vclamp2_bleed_witnessed\":true") != std::string::npos);

        // --file and --capture JSON
        TempFileGuard tfHex("entdaa.hex", payload18);
        std::ostringstream outFile;
        assert(runR9D13Command({"r9-i3c", "decode-entdaa", "--file", tfHex.path()},
                               outFile, BackendFactory()) == 0);
        assert(outFile.str().find("\"part_id_hex\":\"0x2345\"") != std::string::npos);

        const std::string capJson = "{\"payload_hex\":\"" + payload18 + "\"}";
        TempFileGuard tfCap("entdaa_cap.json", capJson);
        std::ostringstream outCap;
        assert(runR9D13Command({"r9-i3c", "decode-entdaa", "--capture", tfCap.path()},
                               outCap, BackendFactory()) == 0);
        assert(outCap.str().find("\"dcr_name\":\"DCR_System_Controller\"") != std::string::npos);
    }

    pass("testSubDecodeErrorAndEntdaa");
}

} // namespace

int main() {
    testParityAndDispatchContract();
    testApplyGateBlocksWritesBeforeHardware();
    testSubWizard();
    testSubMasterInit();
    testSubMasterTx();
    testSubMasterCcc();
    testSubSlaveStatusTxRx();
    testSubGridAndFormulaEvaluation();
    testSubDecodeErrorAndEntdaa();

    std::cout << "r9_d13_cli_test: ALL PASS (" << gPassed << " test groups)\n";
    return 0;
}
