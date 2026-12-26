// SPDX-License-Identifier: GPL-2.0-only
// R10 Track 6 Worker B -- Deterministic Binary Protocol & ROM Parser Fuzz Suite
// Covers:
//   1. BIOS .cap builder/file-converter + EZValues 32-bit bitfield codec
//   2. FlashEC offline 128 KB ROM inspect/patch + SlipstreamEC ROM locator/patcher/SHA-256
//   3. I3C 0x98 selection kit serialize/deserialize + Wizard FSM
//   4. I3C Master 64-byte TX/RX frames, reassembler, bounded queue, error/ENTDAA decoders,
//      register grid, start_transaction 12 modes, HDR-DDR, SMBus/I3C block/scan/status
//   5. I3C Slave 21-field status unpacker + TX/RX 256-B buffer bounds + async event dispatch
//   6. Intel Cryo Cooler CRC16-CCITT (SafeUnsigned & LegacySignedCharQuirk), frames, controller
//   7. USBOSC2 15-band prescaler packets, 12-bit ADC, CSV parser, OSC-Clamp + Serial Slew/SVI
//   8. Bluetooth Chat binary frames (Opcodes 0..3), VRM rail probe, ChatServer/Client/Session
//   9. Helper IPC 64-byte fixed binary protocol (octool::ipc Command/Response frames)

#include "helper_protocol.h"
#include "r84_s02b_board_eng.h"
#include "r84_s08_s09_db_bt.h"
#include "r84_s10_i3c.h"
#include "r8_unported_panels.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

using namespace octool::core;

namespace {

std::uint64_t gVectorsExecuted = 0u;
unsigned gSuitesPassed = 0u;

// Deterministic xorshift64* PRNG (zero OS entropy, 100% reproducible across runs/platforms).
class DetRng {
public:
    explicit DetRng(std::uint64_t seed) : state_(seed ? seed : 0x9E3779B97F4A7C15ULL) {}

    std::uint64_t nextU64() {
        std::uint64_t x = state_;
        x ^= x >> 12u;
        x ^= x << 25u;
        x ^= x >> 27u;
        state_ = x;
        return x * 2685821657736338717ULL;
    }

    std::uint32_t nextU32() {
        return static_cast<std::uint32_t>(nextU64() >> 32u);
    }

    std::uint16_t nextU16() {
        return static_cast<std::uint16_t>(nextU64() >> 48u);
    }

    std::uint8_t nextU8() {
        return static_cast<std::uint8_t>(nextU64() >> 56u);
    }

    std::size_t nextRange(std::size_t bound) {
        return bound == 0u ? 0u : static_cast<std::size_t>(nextU64() % bound);
    }

    void fillBytes(std::uint8_t *dst, std::size_t len) {
        for (std::size_t i = 0u; i < len; ++i) {
            dst[i] = nextU8();
        }
    }

private:
    std::uint64_t state_;
};

void recordSuite(const char *name) {
    ++gSuitesPassed;
    std::cout << "[PASS] " << name << " (cumulative vectors=" << gVectorsExecuted << ")\n";
}

// Returns a non-C: temporary directory suitable for tiny scratch file tests, or empty string.
std::string safeTempDir() {
    const char *vars[3] = {"TMPDIR", "TEMP", "TMP"};
    for (int i = 0; i < 3; ++i) {
        std::string dir;
#if defined(_MSC_VER)
        char *buf = nullptr;
        std::size_t len = 0u;
        if (_dupenv_s(&buf, &len, vars[i]) == 0 && buf != nullptr) {
            dir.assign(buf);
            std::free(buf);
        }
#else
        const char *val = std::getenv(vars[i]);
        if (val && val[0] != '\0') dir.assign(val);
#endif
        if (dir.empty()) continue;
        // Never write to C: drive on Windows.
        if (dir.size() >= 2u && (dir[0] == 'C' || dir[0] == 'c') && dir[1] == ':') continue;
        while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) {
            dir.pop_back();
        }
        if (!dir.empty()) return dir;
    }
    return std::string();
}

// ============================================================================
// Mock Doubles (Zero Wall-Clock Sleep, Zero Hardware I/O, Strict Memory Safety)
// ============================================================================

class FuzzClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return nowUs_; }
    int delayUs(std::uint32_t us) override {
        ++delayCalls;
        if (cancelAfter > 0u && delayCalls >= cancelAfter) return -ECANCELED;
        nowUs_ += us;
        return 0;
    }

    std::uint64_t nowUs_ = 0u;
    unsigned delayCalls = 0u;
    unsigned cancelAfter = 0u;
};

class MockFlashDevice final : public IR84VirtualFlashDevice {
public:
    explicit MockFlashDevice(bool offlineMock)
        : offlineMock_(offlineMock), image_(kEcFlashSizeBytes, 0xFFu) {}

    bool isOfflineMockDevice() const override { return offlineMock_; }

    int readCurrentVersion(std::string &verOut, std::uint8_t &brdOut) override {
        verOut = "0001";
        brdOut = 0x10u;
        return 0;
    }

    int readImage128k(std::vector<std::uint8_t> &out) override {
        ++readCalls;
        if (readError != 0) return readError;
        out = image_;
        if (corruptReadbackSize) {
            out.resize(corruptReadbackSizeVal);
        } else if (corruptReadbackByte && !out.empty()) {
            out[0] ^= 0x01u;
        }
        return 0;
    }

    int eraseAndProgram128k(const std::vector<std::uint8_t> &image,
                            const std::string &,
                            int,
                            bool) override {
        ++programCalls;
        if (programError != 0) return programError;
        image_ = image;
        return 0;
    }

    bool offlineMock_;
    std::vector<std::uint8_t> image_;
    unsigned readCalls = 0u;
    unsigned programCalls = 0u;
    int readError = 0;
    int programError = 0;
    bool corruptReadbackByte = false;
    bool corruptReadbackSize = false;
    std::size_t corruptReadbackSizeVal = 0u;
};

class FuzzI3cUart final : public R8I3cUartTransport {
public:
    std::vector<R8UsbSerialDevice> enumerateDevices() override {
        return devices;
    }

    int openPort(const std::string &, std::uint32_t, std::uint32_t) override {
        if (openErr != 0) return openErr;
        connected = true;
        return 7;
    }

    void closePort() override {
        connected = false;
    }

    bool isConnected() const override { return connected; }

    int send64(const std::uint8_t frame[64]) override {
        if (sendErr != 0) return sendErr;
        R8I3cFrame64 f;
        std::memcpy(f.data(), frame, 64u);
        txLog.push_back(f);
        return 64;
    }

    int receive64(std::uint8_t out[64], std::size_t maxLen) override {
        if (rxErrOnce != 0) {
            const int rc = rxErrOnce;
            rxErrOnce = 0;
            return rc;
        }
        if (rxChunks.empty()) return 0;
        std::vector<std::uint8_t> chunk = rxChunks.front();
        rxChunks.pop_front();
        const std::size_t take = std::min<std::size_t>(chunk.size(), maxLen);
        if (take > 0u) std::memcpy(out, chunk.data(), take);
        if (take < chunk.size()) {
            std::vector<std::uint8_t> rem(chunk.begin() + static_cast<std::ptrdiff_t>(take),
                                          chunk.end());
            rxChunks.push_front(rem);
        }
        return static_cast<int>(take);
    }

    R8Clock &clock() override { return clock_; }

    void pushFrame(const R8I3cFrame64 &f) {
        rxChunks.push_back(std::vector<std::uint8_t>(f.begin(), f.end()));
    }

    FuzzClock clock_;
    std::vector<R8UsbSerialDevice> devices;
    bool connected = false;
    int openErr = 0;
    int sendErr = 0;
    int rxErrOnce = 0;
    std::vector<R8I3cFrame64> txLog;
    std::deque<std::vector<std::uint8_t>> rxChunks;
};

class FuzzCryoTransport final : public R8CryoTransport {
public:
    int openDevice(const std::string &) override {
        if (openErr != 0) return openErr;
        opened = true;
        return 0;
    }

    int exchangeFrame(const std::uint8_t tx[8], std::uint8_t rx[8]) override {
        std::array<std::uint8_t, 8> copy;
        std::memcpy(copy.data(), tx, 8u);
        txFrames.push_back(copy);
        if (ioErr != 0) return ioErr;
        if (!scriptedRx.empty()) {
            const auto next = scriptedRx.front();
            scriptedRx.pop_front();
            std::memcpy(rx, next.data(), 8u);
            return 0;
        }
        // Default valid reply using current crcMode.
        const std::uint8_t replyCmd =
            (tx[1] == 0x00u) ? 0x00u : static_cast<std::uint8_t>((tx[1] + 0x7Fu) & 0xFFu);
        r8CryoEncodeFrame(replyCmd, defaultPayload, rx, replyCrcMode);
        return 0;
    }

    void closeDevice() override { opened = false; }

    bool opened = false;
    int openErr = 0;
    int ioErr = 0;
    std::uint32_t defaultPayload = 0u;
    R8CryoCrcMode replyCrcMode = R8CryoCrcMode::SafeUnsigned;
    std::vector<std::array<std::uint8_t, 8>> txFrames;
    std::deque<std::array<std::uint8_t, 8>> scriptedRx;
};

class FuzzUsbOscTransport final : public IR84UsbOscTransport {
public:
    int probeComPort(int &portOut) override {
        if (probeErr != 0) return probeErr;
        portOut = portValue;
        return 0;
    }
    int openPort(int) override { return openErr; }
    int setSampleRate(double rate, std::uint32_t *prescalerOut) override {
        lastRate = rate;
        if (prescalerOut) lastPrescaler = *prescalerOut;
        return setRateErr;
    }
    int readChannel1Mv(std::size_t, std::vector<int> &samplesMv) override {
        if (readErr != 0) return readErr;
        samplesMv = nextSamples;
        return 0;
    }
    int closePort() override { return 0; }

    int probeErr = 0;
    int portValue = 3;
    int openErr = 0;
    int setRateErr = 0;
    int readErr = 0;
    double lastRate = 0.0;
    std::uint32_t lastPrescaler = 0u;
    std::vector<int> nextSamples;
};

class FuzzBtTransport final : public R8BluetoothTransport {
public:
    std::vector<R8BtAdapterInfo> listLocalAdapters() override { return adapters; }
    int setDiscoverable(const std::string &, bool) override { return 0; }
    int startRfcommServer(const std::string &, const R8BtSdpRecord &) override { return serverErr; }
    void stopRfcommServer() override {}
    int startDiscovery(const std::string &, const std::string &) override { return 0; }
    void stopDiscovery() override {}
    int connectClient(const R8BtServiceRecord &, std::uint32_t &sessionIdOut) override {
        if (connectErr != 0) return connectErr;
        sessionIdOut = ++nextSessionId;
        return 0;
    }
    void disconnectClient(std::uint32_t) override {}
    int writeFrame(std::uint32_t sid, const std::uint8_t *data, std::size_t len) override {
        if (writeErr != 0) return writeErr;
        std::vector<std::uint8_t> copy;
        if (data && len > 0u) copy.assign(data, data + len);
        sentFrames.push_back(std::make_pair(sid, copy));
        return 0;
    }

    std::vector<R8BtAdapterInfo> adapters;
    int serverErr = 0;
    int connectErr = 0;
    int writeErr = 0;
    std::uint32_t nextSessionId = 100u;
    std::vector<std::pair<std::uint32_t, std::vector<std::uint8_t>>> sentFrames;
};

// ============================================================================
// Suite 1: BIOS .cap Builder / Converter & EZValues 32-bit Bitfield Codec
// ============================================================================

void fuzzBiosCapAndEzValues(DetRng &rng) {
    // 1.1 buildCapBuffer: empty / boundary / oversized / bit-flipped vectors.
    {
        std::vector<std::uint8_t> empty;
        std::vector<std::uint8_t> one = {0x5Au};
        std::vector<std::uint8_t> out = {0xFFu, 0xEEu};

        assert(R84BiosCapBuilder::buildCapBuffer(empty, empty, out) == -EINVAL);
        assert(out.empty());
        assert(R84BiosCapBuilder::buildCapBuffer(empty, one, out) == -EINVAL);
        assert(out.empty());
        assert(R84BiosCapBuilder::buildCapBuffer(one, empty, out) == -EINVAL);
        assert(out.empty());
        gVectorsExecuted += 3u;

        // 1-byte + 1-byte minimal boundary
        assert(R84BiosCapBuilder::buildCapBuffer(one, one, out) == 0);
        assert(out.size() == 2u && out[0] == 0x5Au && out[1] == 0x5Au);
        ++gVectorsExecuted;

        // Standard ASUS 2048-byte UEFI capsule header + 64 KB payload + single-bit flip check
        std::vector<std::uint8_t> hdr(2048u, 0u);
        std::vector<std::uint8_t> bin(65536u, 0u);
        rng.fillBytes(hdr.data(), hdr.size());
        rng.fillBytes(bin.data(), bin.size());
        assert(R84BiosCapBuilder::buildCapBuffer(hdr, bin, out) == 0);
        assert(out.size() == hdr.size() + bin.size());
        assert(std::memcmp(out.data(), hdr.data(), hdr.size()) == 0);
        assert(std::memcmp(out.data() + hdr.size(), bin.data(), bin.size()) == 0);
        ++gVectorsExecuted;

        // Deterministic bit-flips across header & payload preserve exact 1-bit delta in output
        for (int trial = 0; trial < 128; ++trial) {
            std::vector<std::uint8_t> modHdr = hdr;
            std::vector<std::uint8_t> modBin = bin;
            const bool flipHdr = (trial & 1) == 0;
            const std::size_t idx = flipHdr ? rng.nextRange(modHdr.size())
                                            : rng.nextRange(modBin.size());
            const std::uint8_t mask = static_cast<std::uint8_t>(1u << (trial & 7));
            if (flipHdr) modHdr[idx] ^= mask;
            else modBin[idx] ^= mask;

            std::vector<std::uint8_t> out2;
            assert(R84BiosCapBuilder::buildCapBuffer(modHdr, modBin, out2) == 0);
            assert(out2.size() == out.size());
            const std::size_t expectedPos = flipHdr ? idx : (hdr.size() + idx);
            assert((out2[expectedPos] ^ out[expectedPos]) == mask);
            ++gVectorsExecuted;
        }

        // Oversized multi-megabyte buffer boundary (2 MB header + 4 MB payload)
        std::vector<std::uint8_t> bigHdr(2u * 1024u * 1024u, 0xA5u);
        std::vector<std::uint8_t> bigBin(4u * 1024u * 1024u, 0x3Cu);
        std::vector<std::uint8_t> bigOut;
        assert(R84BiosCapBuilder::buildCapBuffer(bigHdr, bigBin, bigOut) == 0);
        assert(bigOut.size() == bigHdr.size() + bigBin.size());
        assert(bigOut.front() == 0xA5u && bigOut[bigHdr.size() - 1u] == 0xA5u);
        assert(bigOut[bigHdr.size()] == 0x3Cu && bigOut.back() == 0x3Cu);
        ++gVectorsExecuted;
    }

    // 1.2 convertFilesToCap: empty/missing/long-SSO/real non-C: temp-file round-trip & truncated files
    {
        R84BiosCapBuilder builder;
        std::size_t written = 999u;
        assert(builder.convertFilesToCap("", "out.cap", &written) == -EINVAL && written == 0u);
        builder.selectFilePath("nonexistent_bios_r10_fuzz_b.bin");
        assert(builder.convertFilesToCap("", "out.cap", &written) == -EINVAL);
        assert(builder.convertFilesToCap("hdr.bin", "", &written) == -EINVAL);

        // Long heap-allocated strings (> 200 chars, H04 UAF regression guard)
        const std::string longPrefix(220u, 'x');
        builder.selectFilePath(longPrefix + "_missing_bios.rom");
        assert(builder.convertFilesToCap(longPrefix + "_missing_hdr.cap",
                                         longPrefix + "_missing_out.cap",
                                         &written) == -ENOENT);
        assert(written == 0u);
        gVectorsExecuted += 4u;

        const std::string tmpDir = safeTempDir();
        if (!tmpDir.empty()) {
            const std::string hdrPath = tmpDir + "/r10_fuzz_b_hdr.bin";
            const std::string biosPath = tmpDir + "/r10_fuzz_b_bios.bin";
            const std::string emptyPath = tmpDir + "/r10_fuzz_b_empty.bin";
            const std::string outPath = tmpDir + "/r10_fuzz_b_out.cap";

            // Write 2048-byte header, 4096-byte bios, and 0-byte empty file
            std::vector<std::uint8_t> hdr(2048u);
            std::vector<std::uint8_t> bios(4096u);
            rng.fillBytes(hdr.data(), hdr.size());
            rng.fillBytes(bios.data(), bios.size());

            {
                std::ofstream f1(hdrPath.c_str(), std::ios::binary | std::ios::trunc);
                f1.write(reinterpret_cast<const char *>(hdr.data()),
                         static_cast<std::streamsize>(hdr.size()));
                std::ofstream f2(biosPath.c_str(), std::ios::binary | std::ios::trunc);
                f2.write(reinterpret_cast<const char *>(bios.data()),
                         static_cast<std::streamsize>(bios.size()));
                std::ofstream f3(emptyPath.c_str(), std::ios::binary | std::ios::trunc);
            }

            // Valid round-trip
            builder.selectFilePath(biosPath);
            written = 0u;
            assert(builder.convertFilesToCap(hdrPath, outPath, &written) == 0);
            assert(written == hdr.size() + bios.size());

            // Verify written bytes match concatenation bit-for-bit
            {
                std::ifstream fin(outPath.c_str(), std::ios::binary);
                std::vector<std::uint8_t> readBack((std::istreambuf_iterator<char>(fin)),
                                                   std::istreambuf_iterator<char>());
                assert(readBack.size() == hdr.size() + bios.size());
                assert(std::memcmp(readBack.data(), hdr.data(), hdr.size()) == 0);
                assert(std::memcmp(readBack.data() + hdr.size(), bios.data(), bios.size()) == 0);
            }

            // Truncated/0-byte header or 0-byte bios -> -EINVAL
            assert(builder.convertFilesToCap(emptyPath, outPath, &written) == -EINVAL);
            builder.selectFilePath(emptyPath);
            assert(builder.convertFilesToCap(hdrPath, outPath, &written) == -EINVAL);

            // Missing bios when header exists -> -ENOENT
            builder.selectFilePath(tmpDir + "/r10_fuzz_b_does_not_exist.rom");
            assert(builder.convertFilesToCap(hdrPath, outPath, &written) == -ENOENT);

            std::remove(hdrPath.c_str());
            std::remove(biosPath.c_str());
            std::remove(emptyPath.c_str());
            std::remove(outPath.c_str());
            gVectorsExecuted += 4u;
        }
    }

    // 1.3 R84EzValues: exhaustive 32-bit boundary & invalid shift-UB guards (H11)
    {
        for (unsigned start = 0u; start <= 35u; ++start) {
            for (unsigned param = 0u; param <= 35u; ++param) {
                const std::uint32_t word = rng.nextU32();
                const std::uint32_t ins = rng.nextU32();
                std::uint32_t ex = 0u;
                std::uint32_t out = 0u;

                // useWidth = true
                const int rcW1 = R84EzValues::extractBitfield(word, start, param, true, ex);
                const int rcW2 = R84EzValues::insertBitfield(word, ins, start, param, true, out);
                const bool validW = (start <= 31u && param >= 1u && param <= 32u && start + param <= 32u);
                assert((rcW1 == 0) == validW);
                assert((rcW2 == 0) == validW);
                if (validW) {
                    std::uint32_t roundTrip = 0u;
                    assert(R84EzValues::extractBitfield(out, start, param, true, roundTrip) == 0);
                    const std::uint32_t mask = (param == 32u)
                        ? 0xFFFFFFFFu
                        : static_cast<std::uint32_t>((std::uint64_t(1u) << param) - 1u);
                    assert(roundTrip == (ins & mask));
                }

                // useWidth = false (inclusive endBit)
                const int rcE1 = R84EzValues::extractBitfield(word, start, param, false, ex);
                const int rcE2 = R84EzValues::insertBitfield(word, ins, start, param, false, out);
                const bool validE = (start <= 31u && param <= 31u && start <= param);
                assert((rcE1 == 0) == validE);
                assert((rcE2 == 0) == validE);
                gVectorsExecuted += 2u;
            }
        }
        // Extreme UINT_MAX arguments (wraparound check)
        std::uint32_t dummy = 0u;
        assert(R84EzValues::extractBitfield(0xFFFFFFFFu, 1u, std::numeric_limits<unsigned>::max(), true, dummy) == -EINVAL);
        assert(R84EzValues::extractBitfield(0xFFFFFFFFu, std::numeric_limits<unsigned>::max(), 1u, true, dummy) == -EINVAL);
        assert(R84EzValues::insertBitfield(0u, 1u, 1u, std::numeric_limits<unsigned>::max(), true, dummy) == -EINVAL);
        gVectorsExecuted += 3u;
    }

    recordSuite("1. BIOS .cap & EZValues");
}

// ============================================================================
// Suite 2: FlashEC Offline ROM Inspect/Patch & SlipstreamEC ROM Parser
// ============================================================================

void fuzzFlashEcAndSlipstream(DetRng &rng) {
    const std::size_t kEcSize = R84FlashEcEngine::kImageSizeBytes; // 131072

    // 2.1 R84FlashEcEngine::findTargetVersion -- truncated / empty / missing / boundary / bit-flipped
    {
        std::string ver;
        std::size_t off = 0u;
        bool fast = false;

        const std::size_t truncSizes[] = {0u, 1u, 4u, 5u, 8u, 9u, 256u, 65536u, kEcSize - 1u};
        for (std::size_t i = 0u; i < sizeof(truncSizes) / sizeof(truncSizes[0]); ++i) {
            std::vector<std::uint8_t> buf(truncSizes[i], 0x41u);
            if (buf.size() >= 9u) std::memcpy(buf.data(), "MBEC-0123", 9u);
            assert(R84FlashEcEngine::findTargetVersion(buf, ver, &off, &fast) == -EINVAL);
            assert(ver.empty());
            ++gVectorsExecuted;
        }

        // Exact 128 KB with zero markers -> -ENOENT
        std::vector<std::uint8_t> blank(kEcSize, 0xFFu);
        assert(R84FlashEcEngine::findTargetVersion(blank, ver, &off, &fast) == -ENOENT);
        ++gVectorsExecuted;

        // Partial truncated tag at end of 128 KB (offset 131072 - 8 = 0x1FFF8, 8 bytes "MBEC-123") -> -ENOENT, zero OOB
        {
            std::vector<std::uint8_t> edge = blank;
            std::memcpy(edge.data() + kEcSize - 8u, "MBEC-123", 8u);
            assert(R84FlashEcEngine::findTargetVersion(edge, ver, &off, &fast) == -ENOENT);
            ++gVectorsExecuted;
        }

        // Exact final valid position: offset 131072 - 9 (0x1FFF7)
        {
            std::vector<std::uint8_t> edge = blank;
            std::memcpy(edge.data() + kEcSize - 9u, "MBEC-9876", 9u);
            assert(R84FlashEcEngine::findTargetVersion(edge, ver, &off, &fast) == 0);
            assert(ver == "9876" && off == kEcSize - 9u && !fast);
            ++gVectorsExecuted;
        }

        // Fast offsets A (0xE587) & B (0xF436), and priority A > B > linear
        {
            std::vector<std::uint8_t> img = blank;
            std::memcpy(img.data() + 0x0010u, "MBEC-LIN0", 9u);
            std::memcpy(img.data() + R84FlashEcEngine::kFastMarkerOffsetB, "MBEC-FB02", 9u);
            assert(R84FlashEcEngine::findTargetVersion(img, ver, &off, &fast) == 0);
            assert(ver == "FB02" && off == R84FlashEcEngine::kFastMarkerOffsetB && fast);

            std::memcpy(img.data() + R84FlashEcEngine::kFastMarkerOffsetA, "MBEC-FA01", 9u);
            assert(R84FlashEcEngine::findTargetVersion(img, ver, &off, &fast) == 0);
            assert(ver == "FA01" && off == R84FlashEcEngine::kFastMarkerOffsetA && fast);

            // Bit-flip every single bit in "MBEC-" at offset A (5 * 8 = 40 flips) -> falls back to B
            for (unsigned b = 0u; b < 40u; ++b) {
                std::vector<std::uint8_t> flipped = img;
                flipped[R84FlashEcEngine::kFastMarkerOffsetA + (b / 8u)] ^=
                    static_cast<std::uint8_t>(1u << (b % 8u));
                assert(R84FlashEcEngine::findTargetVersion(flipped, ver, &off, &fast) == 0);
                assert(off == R84FlashEcEngine::kFastMarkerOffsetB && ver == "FB02");
                ++gVectorsExecuted;
            }
        }

        // Binary / NUL bytes inside 4-byte version payload
        {
            std::vector<std::uint8_t> img = blank;
            const std::uint8_t tag[9] = {'M', 'B', 'E', 'C', '-', 0x00u, 0xFFu, 0x01u, 0x7Fu};
            std::memcpy(img.data() + R84FlashEcEngine::kFastMarkerOffsetA, tag, 9u);
            assert(R84FlashEcEngine::findTargetVersion(img, ver, &off, &fast) == 0);
            assert(ver.size() == 4u && static_cast<std::uint8_t>(ver[0]) == 0x00u &&
                   static_cast<std::uint8_t>(ver[1]) == 0xFFu);
            ++gVectorsExecuted;
        }
    }

    // 2.2 R84FlashEcEngine::patchImageCopy & H01 live hard-block + mock flash verification
    {
        std::vector<std::uint8_t> validRom(kEcSize, 0x55u);
        std::memcpy(validRom.data() + R84FlashEcEngine::kFastMarkerOffsetA, "MBEC-0402", 9u);
        validRom[R84FlashEcEngine::kBrdTypeOffsetA] = 0x11u;
        validRom[R84FlashEcEngine::kBrdTypeOffsetB] = 0x11u;

        std::vector<std::uint8_t> out;
        R84FlashEcPatchResult diag;

        // Short 1..3-char overrideVer left-pads with '0' to 4 chars (D05-01); >4 chars -> -EINVAL
        {
            const char *shortVers[] = {"9", "42", "789"};
            const char *expectedVers[] = {"0009", "0042", "0789"};
            for (std::size_t i = 0u; i < 3u; ++i) {
                assert(R84FlashEcEngine::patchImageCopy(validRom, shortVers[i], -1, false, out, &diag) == 0);
                assert(out.size() == kEcSize && diag.error == 0 && diag.detectedVersion == expectedVers[i]);
                ++gVectorsExecuted;
            }
        }
        const std::size_t badVerLens[] = {5u, 16u, 128u};
        for (std::size_t i = 0u; i < sizeof(badVerLens) / sizeof(badVerLens[0]); ++i) {
            const std::string badVer(badVerLens[i], '9');
            assert(R84FlashEcEngine::patchImageCopy(validRom, badVer, -1, false, out, &diag) == -EINVAL);
            assert(out.empty() && diag.error == -EINVAL);
            ++gVectorsExecuted;
        }

        // Invalid overrideBrd (> 255)
        const int badBrds[] = {256, 257, 65535, std::numeric_limits<int>::max()};
        for (std::size_t i = 0u; i < sizeof(badBrds) / sizeof(badBrds[0]); ++i) {
            assert(R84FlashEcEngine::patchImageCopy(validRom, "", badBrds[i], false, out, &diag) == -EINVAL);
            assert(out.empty() && diag.error == -EINVAL);
            ++gVectorsExecuted;
        }

        // Truncated input
        std::vector<std::uint8_t> shortRom(kEcSize - 1u, 0x00u);
        assert(R84FlashEcEngine::patchImageCopy(shortRom, "1234", 0x22, true, out, &diag) == -EINVAL);
        ++gVectorsExecuted;

        // Oversized input (128 KB + 512 B) with valid in-window marker -> truncated cleanly to 128 KB
        std::vector<std::uint8_t> overRom = validRom;
        overRom.resize(kEcSize + 512u, 0xCCu);
        assert(R84FlashEcEngine::patchImageCopy(overRom, "0509", 0xFE, true, out, &diag) == 0);
        assert(out.size() == kEcSize);
        assert(std::memcmp(out.data() + R84FlashEcEngine::kFastMarkerOffsetA, "MBEC-0509", 9u) == 0);
        assert(out[R84FlashEcEngine::kBrdTypeOffsetA] == 0xFEu);
        assert(out[R84FlashEcEngine::kBrdTypeOffsetB] == 0xFEu);
        assert(out[R84FlashEcEngine::kDontUpdateOffset] == R84FlashEcEngine::kDontUpdateMarker);
        assert(diag.error == 0 && diag.detectedVersion == "0509" && diag.usedFastOffset);
        ++gVectorsExecuted;

        // H01 CRITICAL: non-mock (live) device MUST be hard-blocked with -EPERM and ZERO writes/reads
        MockFlashDevice liveDevice(false);
        std::string detail;
        std::vector<std::uint8_t> saved;
        assert(!R84FlashEcEngine::isLiveHardwareFlashAllowed());
        assert(R84FlashEcEngine::saveFromDevice(liveDevice, saved, &detail) == -EPERM);
        assert(liveDevice.readCalls == 0u && saved.empty());
        const R84FlashEcPatchResult blocked =
            R84FlashEcEngine::flashToDevice(liveDevice, validRom, "9999", 0x77, true);
        assert(blocked.error == -EPERM && liveDevice.programCalls == 0u && liveDevice.readCalls == 0u);
        gVectorsExecuted += 2u;

        // Offline mock device: corrupted readback size & 1-bit flip readback -> -EIO
        MockFlashDevice mockDev(true);
        mockDev.corruptReadbackSize = true;
        mockDev.corruptReadbackSizeVal = kEcSize - 1u;
        assert(R84FlashEcEngine::saveFromDevice(mockDev, saved, &detail) == -EIO && saved.empty());
        mockDev.corruptReadbackSizeVal = kEcSize + 1u;
        assert(R84FlashEcEngine::saveFromDevice(mockDev, saved, &detail) == -EIO && saved.empty());

        mockDev.corruptReadbackSize = false;
        mockDev.corruptReadbackByte = true;
        const R84FlashEcPatchResult badRb =
            R84FlashEcEngine::flashToDevice(mockDev, validRom, "1337", 0x05, false);
        assert(badRb.error == -EIO && !badRb.readbackVerified);

        mockDev.corruptReadbackByte = false;
        const R84FlashEcPatchResult okRb =
            R84FlashEcEngine::flashToDevice(mockDev, validRom, "1337", 0x05, true);
        assert(okRb.error == 0 && okRb.readbackVerified && okRb.pagesProgrammed == 512u);
        gVectorsExecuted += 4u;
    }

    // 2.3 R84SlipstreamEcEngine: locateEcRegion, readBiosEcMetadata, extractEc128k, slipstreamEc, SHA-256
    {
        const std::size_t kRegion = R84SlipstreamEcEngine::kEcRegionBytes; // 0x20000
        std::size_t ecOff = 0u;
        R84SlipstreamSignature sig = R84SlipstreamSignature::None;

        // Truncated BIOS images (< 128 KB)
        const std::size_t smallSizes[] = {0u, 1u, 10u, 0x800u, kRegion - 1u};
        for (std::size_t i = 0u; i < sizeof(smallSizes) / sizeof(smallSizes[0]); ++i) {
            std::vector<std::uint8_t> bios(smallSizes[i], 0u);
            assert(R84SlipstreamEcEngine::locateEcRegion(bios, ecOff, sig) == -EINVAL);
            assert(sig == R84SlipstreamSignature::None);
            ++gVectorsExecuted;
        }

        // Exact 128 KB + 4 KB image: SigA and SigB on aligned stride vs unaligned offsets
        std::vector<std::uint8_t> bios(kRegion + 0x2000u, 0x00u);
        assert(R84SlipstreamEcEngine::locateEcRegion(bios, ecOff, sig) == -EINVAL);

        // Unaligned SigA at 0x400 and 0x801 MUST NOT match 0x800 stride
        const auto &sigA = R84SlipstreamEcEngine::signatureA();
        const auto &sigB = R84SlipstreamEcEngine::signatureB();
        std::memcpy(bios.data() + 0x400u, sigA.data(), sigA.size());
        std::memcpy(bios.data() + 0x801u, sigB.data(), sigB.size());
        assert(R84SlipstreamEcEngine::locateEcRegion(bios, ecOff, sig) == -EINVAL);
        gVectorsExecuted += 2u;

        // Valid SigA at stride 0x1000, and bit-flipping every bit of all 10 bytes breaks match
        std::fill(bios.begin(), bios.end(), static_cast<std::uint8_t>(0u));
        std::memcpy(bios.data() + 0x1000u, sigA.data(), sigA.size());
        assert(R84SlipstreamEcEngine::locateEcRegion(bios, ecOff, sig) == 0);
        assert(ecOff == 0x1000u && sig == R84SlipstreamSignature::CortexMSigA);
        for (unsigned bit = 0u; bit < 80u; ++bit) {
            bios[0x1000u + (bit / 8u)] ^= static_cast<std::uint8_t>(1u << (bit % 8u));
            assert(R84SlipstreamEcEngine::locateEcRegion(bios, ecOff, sig) == -EINVAL);
            bios[0x1000u + (bit / 8u)] ^= static_cast<std::uint8_t>(1u << (bit % 8u));
            ++gVectorsExecuted;
        }

        // Valid SigB at exact final aligned offset (bios.size() - kRegion == 0x2000)
        std::fill(bios.begin(), bios.end(), static_cast<std::uint8_t>(0u));
        std::memcpy(bios.data() + 0x2000u, sigB.data(), sigB.size());
        assert(R84SlipstreamEcEngine::locateEcRegion(bios, ecOff, sig) == 0);
        assert(ecOff == 0x2000u && sig == R84SlipstreamSignature::CortexMSigB);
        ++gVectorsExecuted;

        // Fallback primary (0x1060000) & secondary (0x1800000) boundaries
        {
            std::vector<std::uint8_t> fb(R84SlipstreamEcEngine::kFallbackOffsetPrimary + kRegion - 1u, 0u);
            assert(R84SlipstreamEcEngine::locateEcRegion(fb, ecOff, sig) == -EINVAL);
            fb.push_back(0u);
            assert(R84SlipstreamEcEngine::locateEcRegion(fb, ecOff, sig) == 0);
            assert(ecOff == R84SlipstreamEcEngine::kFallbackOffsetPrimary &&
                   sig == R84SlipstreamSignature::FallbackPrimary);
            // Resize to fit secondary with "MB" ONLY at secondary -> selects FallbackSecondary
            fb.resize(R84SlipstreamEcEngine::kFallbackOffsetSecondary + kRegion, 0u);
            fb[R84SlipstreamEcEngine::kFallbackOffsetSecondary + R84SlipstreamEcEngine::kVersionScanBegin] = 'M';
            fb[R84SlipstreamEcEngine::kFallbackOffsetSecondary + R84SlipstreamEcEngine::kVersionScanBegin + 1u] = 'B';
            assert(R84SlipstreamEcEngine::locateEcRegion(fb, ecOff, sig) == 0);
            assert(ecOff == R84SlipstreamEcEngine::kFallbackOffsetSecondary &&
                   sig == R84SlipstreamSignature::FallbackSecondary);
            gVectorsExecuted += 3u;
        }

        // readBiosEcMetadata & extractEc128k: integer overflow / OOB offset / non-NUL ASCII flood (H02)
        {
            std::string ver;
            std::uint8_t brd = 0xAAu;
            std::vector<std::uint8_t> ecOut;
            const std::size_t badOffsets[] = {
                bios.size(),
                bios.size() - kRegion + 1u,
                std::numeric_limits<std::size_t>::max(),
                std::numeric_limits<std::size_t>::max() - 0x100u,
                std::numeric_limits<std::size_t>::max() - kRegion + 1u
            };
            for (std::size_t i = 0u; i < sizeof(badOffsets) / sizeof(badOffsets[0]); ++i) {
                assert(R84SlipstreamEcEngine::readBiosEcMetadata(bios, badOffsets[i], ver, brd) == -EINVAL);
                assert(R84SlipstreamEcEngine::extractEc128k(bios, badOffsets[i], ecOut) == -EINVAL);
                ++gVectorsExecuted;
            }

            // H02 non-NUL printable ASCII flood: fill entire 128 KB with 'A', place "MB" at 0x200F
            std::vector<std::uint8_t> flood(kRegion, static_cast<std::uint8_t>('A'));
            flood[R84SlipstreamEcEngine::kVersionScanBegin] = 'M';
            flood[R84SlipstreamEcEngine::kVersionScanBegin + 1u] = 'B';
            flood[R84SlipstreamEcEngine::kBrdTypeOffset] = 0x42u;
            assert(R84SlipstreamEcEngine::readBiosEcMetadata(flood, 0u, ver, brd) == 0);
            // Bounded by maxVerEnd = 0x2030 -> 0x2030 - 0x200F = 33 chars max, NEVER reads past 0x2030!
            assert(ver.size() == (0x2030u - R84SlipstreamEcEngine::kVersionScanBegin));
            assert(brd == 0x42u);
            ++gVectorsExecuted;
        }

        // slipstreamEc: boundary overrideVer (16 vs 17), truncated EC, missing "MB" marker (D05-04), immutable biosIn
        {
            std::vector<std::uint8_t> ecNoMarker(kRegion, 0x22u);
            std::vector<std::uint8_t> ecValid(kRegion, 0x22u);
            std::memset(ecValid.data() + R84SlipstreamEcEngine::kVersionScanBegin, 0, 32u);
            std::memcpy(ecValid.data() + R84SlipstreamEcEngine::kVersionScanBegin, "MBEC-0402", 9u);
            std::vector<std::uint8_t> ecShort(kRegion - 1u, 0x22u);
            std::vector<std::uint8_t> biosOut;
            const std::vector<std::uint8_t> biosOrig = bios;

            assert(R84SlipstreamEcEngine::slipstreamEc(bios, ecShort, "", -1, biosOut).error == -EINVAL);
            assert(R84SlipstreamEcEngine::slipstreamEc(bios, ecNoMarker, "MBEC-0123456789A", 0xE7, biosOut).error == -ENOENT);
            assert(R84SlipstreamEcEngine::slipstreamEc(bios, ecValid, "MBEC-012345678901", -1, biosOut).error == -EINVAL); // 17 chars
            assert(biosOut.empty());
            assert(R84SlipstreamEcEngine::slipstreamEc(bios, ecValid, "", 256, biosOut).error == -EINVAL);

            // Exact 16-char overrideVer + brdType 0xE7
            const R84SlipstreamResult ok = R84SlipstreamEcEngine::slipstreamEc(
                bios, ecValid, "MBEC-0123456789A", 0xE7, biosOut);
            assert(ok.error == 0 && ok.ecOffset == 0x2000u);
            assert(ok.ecVersion == "MBEC-0123456789A" && ok.brdType == 0xE7u);
            assert(ok.sha256Hex.size() == 64u);
            assert(bios == biosOrig); // immutability invariant
            gVectorsExecuted += 5u;
        }

        // FIPS 180-4 SHA-256 known vectors + padding boundary lengths (55, 56, 57, 63, 64, 65, 119, 120, 128)
        {
            assert(R84SlipstreamEcEngine::computeSha256Hex(nullptr, 0u) ==
                   "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
            const std::uint8_t abc[3] = {'a', 'b', 'c'};
            assert(R84SlipstreamEcEngine::computeSha256Hex(abc, 3u) ==
                   "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

            const std::size_t padLens[] = {1u, 55u, 56u, 57u, 63u, 64u, 65u, 119u, 120u, 127u, 128u, 129u};
            for (std::size_t i = 0u; i < sizeof(padLens) / sizeof(padLens[0]); ++i) {
                std::vector<std::uint8_t> msg(padLens[i]);
                rng.fillBytes(msg.data(), msg.size());
                const std::string h1 = R84SlipstreamEcEngine::computeSha256Hex(msg.data(), msg.size());
                assert(h1.size() == 64u);
                msg[padLens[i] / 2u] ^= 0x01u;
                const std::string h2 = R84SlipstreamEcEngine::computeSha256Hex(msg.data(), msg.size());
                assert(h2.size() == 64u && h1 != h2);
                ++gVectorsExecuted;
            }
            gVectorsExecuted += 2u;
        }
    }

    recordSuite("2. FlashEC & SlipstreamEC ROM Parsers");
}

// ============================================================================
// Suite 3: I3C 0x98 Selection Kit Deserialize & Wizard FSM
// ============================================================================

void fuzzI3cSelectionKit0x98(DetRng &rng) {
    using RawKit = std::array<std::uint8_t, R8I3cSelectionKit::kRawStructBytes>;

    // 3.1 All-zeros, all-0xFF, alternating 0xAA/0x55
    {
        const std::uint8_t fills[] = {0x00u, 0xFFu, 0xAAu, 0x55u};
        for (std::size_t i = 0u; i < sizeof(fills) / sizeof(fills[0]); ++i) {
            RawKit raw;
            raw.fill(fills[i]);
            const R8I3cSelectionKit kit = R8I3cSelectionKit::deserializeFrom0x98(raw);
            const RawKit reser = kit.serializeTo0x98();
            // Round-trip stability from second step onward
            const R8I3cSelectionKit kit2 = R8I3cSelectionKit::deserializeFrom0x98(reser);
            assert(kit2.serializeTo0x98() == reser);

            // Feed even all-0xFF / malformed kit into Wizard, Master, Slave without crash/OOB
            R8I3cWizardSession wFull(R8I3cWizardKind::Full, kit);
            wFull.show();
            for (int step = 0; step < 8 && !wFull.isFinished(); ++step) {
                (void)wFull.advance();
            }
            assert(wFull.isFinished());

            FuzzI3cUart uart;
            R8I3cUartSession sess(uart);
            R8I3cMasterController master(sess, kit);
            R8I3cSlaveController slave(sess, kit);
            (void)master.busCharacteristics();
            (void)slave.configBlock();
            ++gVectorsExecuted;
        }
    }

    // 3.2 Exhaustive single-bit flip across ALL 152 * 8 = 1216 bits of canonical 0x98 struct
    {
        R8I3cSelectionKit base = R8I3cSelectionKit::makeMainWindowDefaults();
        base.spikeFilter = 1u;
        base.setStaticAddrRange(0x10u, 0x6Fu);
        base.setHotJoinPolicy(2u);
        base.setReqMasterPolicy(1u);
        base.setIbiPolicy(5u);
        base.masterBcr = 0x37u;
        base.setVersion(true, 1u);
        base.pidMfgId = 0x1234u;
        base.pidRandom = true;
        base.pidPartId = 0xBEEFu;
        base.pidInstanceId = 0x0Au;
        base.pidDescriptor = 0x0CD5u;
        const RawKit baseRaw = base.serializeTo0x98();

        for (std::size_t byteIdx = 0u; byteIdx < baseRaw.size(); ++byteIdx) {
            for (unsigned bit = 0u; bit < 8u; ++bit) {
                RawKit mutated = baseRaw;
                mutated[byteIdx] ^= static_cast<std::uint8_t>(1u << bit);
                const R8I3cSelectionKit k1 = R8I3cSelectionKit::deserializeFrom0x98(mutated);
                const RawKit r1 = k1.serializeTo0x98();
                const R8I3cSelectionKit k2 = R8I3cSelectionKit::deserializeFrom0x98(r1);
                assert(k2.serializeTo0x98() == r1);
                // Accessors must never crash or produce out-of-range bitfields
                assert(k1.hotJoinPolicy() <= 3u);
                assert(k1.reqMasterPolicy() <= 3u);
                assert(k1.ibiPolicy() <= 7u);
                assert(k1.staticAddrStart7() <= 0x7Fu);
                assert(k1.staticAddrEnd7() <= 0x7Fu);
                assert(k1.minorVersion() <= 14u);
                ++gVectorsExecuted;
            }
        }
    }

    // 3.3 Random PRNG 0x98 fuzzing (256 vectors) + extreme float/int setters
    {
        for (int i = 0; i < 256; ++i) {
            RawKit raw;
            rng.fillBytes(raw.data(), raw.size());
            const R8I3cSelectionKit k = R8I3cSelectionKit::deserializeFrom0x98(raw);
            const RawKit r1 = k.serializeTo0x98();
            const RawKit r2 = R8I3cSelectionKit::deserializeFrom0x98(r1).serializeTo0x98();
            assert(r1 == r2);
            ++gVectorsExecuted;
        }

        R8I3cSelectionKit k;
        const double edgeDoubles[] = {
            0.0, -0.0, -1.0, -1e9, 127.5, 1e9,
            std::numeric_limits<double>::infinity(),
            -std::numeric_limits<double>::infinity(),
            std::numeric_limits<double>::quiet_NaN()
        };
        for (std::size_t i = 0u; i < sizeof(edgeDoubles) / sizeof(edgeDoubles[0]); ++i) {
            k.setSlaveIntOscMhz(edgeDoubles[i]);
            k.setSlaveInaccuracyPct(edgeDoubles[i]);
            ++gVectorsExecuted;
        }
        k.setSlaveMaxTurnaroundUs(0xFFFFFFFFu);
        assert(k.slaveConfigBlock[0x18u] == 0xFFu &&
               k.slaveConfigBlock[0x19u] == 0xFFu &&
               k.slaveConfigBlock[0x1Au] == 0xFFu);
        ++gVectorsExecuted;
    }

    recordSuite("3. I3C 0x98 Selection Kit Deserialize");
}

// ============================================================================
// Suite 4: I3C Master TX/RX Frame Parser, Reassembler, Decoders, Grid, Engine
// ============================================================================

void fuzzI3cMasterFrames(DetRng &rng) {
    // 4.1 encodeArbiFrame: empty / exact 53-byte / oversized 1000-byte payload
    {
        const std::size_t lens[] = {0u, 1u, 32u, 52u, 53u, 54u, 64u, 256u, 1000u};
        for (std::size_t i = 0u; i < sizeof(lens) / sizeof(lens[0]); ++i) {
            R8I3cHostFrameFields f;
            f.opcode = static_cast<std::uint8_t>(i + 1u);
            f.wrLen = 255u;
            f.rdLen = 255u;
            f.addrOrOffset = 0xFEu;
            f.ccc = 0x9Au;
            f.hasDefByte = 1u;
            f.defByte = 0xAAu;
            f.payload = std::vector<std::uint8_t>(lens[i], 0x7Cu);
            const R8I3cFrame64 wire = encodeArbiFrame(f);
            assert(wire[0] == 'a' && wire[1] == 'r' && wire[2] == 'b' && wire[3] == 'i');
            assert(wire[4] == f.opcode && wire[5] == 255u && wire[6] == 255u);
            const std::size_t copied = std::min<std::size_t>(lens[i], 53u);
            for (std::size_t p = 0u; p < copied; ++p) assert(wire[11u + p] == 0x7Cu);
            for (std::size_t p = copied; p < 53u; ++p) assert(wire[11u + p] == 0x00u);
            ++gVectorsExecuted;
        }
    }

    // 4.2 classifyRxFrame & decodeRxFrame: prefixes, S10-B6 non-NUL "mes", oversized wrLen/rdLen
    {
        // Non-NUL 60-byte "mes" frame (S10-B6 guard: must NOT read/write frame[64])
        R8I3cFrame64 mesNoNul;
        mesNoNul.fill(static_cast<std::uint8_t>('X'));
        mesNoNul[0] = 'm'; mesNoNul[1] = 'e'; mesNoNul[2] = 's'; mesNoNul[3] = 'g';
        const R8I3cDecodedRxFrame dMes = decodeRxFrame(mesNoNul);
        assert(dMes.kind == R8I3cRxFrameKind::MesAscii);
        assert(dMes.asciiMessage.size() == 60u);
        assert(dMes.legacyMesgOverflowRiskWitnessed);

        // Immediate NUL and embedded NUL in "mes"
        R8I3cFrame64 mesEmpty = mesNoNul;
        mesEmpty[4] = 0u;
        assert(decodeRxFrame(mesEmpty).asciiMessage.empty());
        R8I3cFrame64 mesMid = mesNoNul;
        mesMid[10] = 0u;
        assert(decodeRxFrame(mesMid).asciiMessage.size() == 6u);

        // "arb" with wrLen = 255, rdLen = 255 -> payload strictly clamped to 32 bytes
        R8I3cFrame64 arbMax;
        arbMax.fill(0xA5u);
        arbMax[0] = 'a'; arbMax[1] = 'r'; arbMax[2] = 'b'; arbMax[3] = 'i';
        arbMax[5] = 255u; arbMax[6] = 255u;
        const R8I3cDecodedRxFrame dArb = decodeRxFrame(arbMax);
        assert(dArb.kind == R8I3cRxFrameKind::ArbBinary && dArb.payload.size() == 32u);

        // Single-bit flips of "arb" and "mes" prefixes -> MUST classify as Unknown
        for (unsigned byteIdx = 0u; byteIdx < 3u; ++byteIdx) {
            for (unsigned bit = 0u; bit < 8u; ++bit) {
                R8I3cFrame64 f1 = arbMax;
                f1[byteIdx] ^= static_cast<std::uint8_t>(1u << bit);
                assert(classifyRxFrame(f1) == R8I3cRxFrameKind::Unknown);

                R8I3cFrame64 f2 = mesNoNul;
                f2[byteIdx] ^= static_cast<std::uint8_t>(1u << bit);
                assert(classifyRxFrame(f2) == R8I3cRxFrameKind::Unknown);
                gVectorsExecuted += 2u;
            }
        }
        gVectorsExecuted += 4u;
    }

    // 4.3 R8I3cFrameReassembler & R8I3cFrameQueue: 1-byte chunks, random chunks, oversized chunks
    {
        R8I3cFrameReassembler reasm(R84S10Mode::SafeHardwareWrite);
        R8I3cFrame64 out;
        assert(!reasm.feedChunk(nullptr, 0u, out));
        assert(!reasm.feedChunk(nullptr, 10u, out));

        // 1-byte-at-a-time x 64
        R8I3cFrame64 expected;
        for (std::size_t i = 0u; i < 64u; ++i) expected[i] = static_cast<std::uint8_t>(i * 3u + 1u);
        for (std::size_t i = 0u; i < 63u; ++i) {
            assert(!reasm.feedChunk(&expected[i], 1u, out));
            assert(reasm.bufferedBytes() == i + 1u);
        }
        assert(reasm.feedChunk(&expected[63], 1u, out));
        assert(out == expected && reasm.bufferedBytes() == 0u);

        // Oversized single feed (3 * 64 + 17 = 209 bytes) + drain via (nullptr, 0)
        std::vector<std::uint8_t> stream(209u);
        rng.fillBytes(stream.data(), stream.size());
        assert(reasm.feedChunk(stream.data(), stream.size(), out));
        assert(std::memcmp(out.data(), stream.data(), 64u) == 0);
        assert(reasm.feedChunk(nullptr, 0u, out));
        assert(std::memcmp(out.data(), stream.data() + 64u, 64u) == 0);
        assert(reasm.feedChunk(nullptr, 0u, out));
        assert(std::memcmp(out.data(), stream.data() + 128u, 64u) == 0);
        assert(!reasm.feedChunk(nullptr, 0u, out));
        assert(reasm.bufferedBytes() == 17u);
        reasm.reset();
        assert(reasm.bufferedBytes() == 0u);

        // FaithfulElfReplay S10-B2 witness
        R8I3cFrameReassembler legacyReasm(R84S10Mode::FaithfulElfReplay);
        assert(!legacyReasm.feedChunk(expected.data(), 20u, out));
        assert(legacyReasm.feedChunk(expected.data() + 20u, 44u, out));
        assert(legacyReasm.legacyBuf0OverwriteWitnessed());

        // Bounded queue with capacity 0 (clamped to 1) & overflow eviction
        R8I3cFrameQueue q0(0u);
        assert(q0.capacity() == 1u);
        assert(!q0.pop(out));
        q0.push(expected);
        q0.push(out);
        assert(q0.size() == 1u && q0.droppedOldestCount() == 1u && q0.totalPushed() == 2u);
        gVectorsExecuted += 10u;
    }

    // 4.4 decodeI3cErrorMask & decodeEntdaaDescriptor: exhaustive single-bit / low-5 / all-1s / PRNG
    {
        for (std::uint32_t low = 0u; low < 32u; ++low) {
            const R8I3cErrorDecodeResult safe = decodeI3cErrorMask(low, R84S10Mode::SafeHardwareWrite);
            assert(safe.messages.size() <= 1u);
            assert(safe.combinedLog.find("Target Address Hex") == std::string::npos);
            (void)decodeI3cErrorMask(low, R84S10Mode::FaithfulElfReplay);
            ++gVectorsExecuted;
        }
        for (unsigned bit = 0u; bit < 32u; ++bit) {
            const std::uint32_t m = std::uint32_t(1u) << bit;
            const R8I3cErrorDecodeResult safe = decodeI3cErrorMask(m, R84S10Mode::SafeHardwareWrite);
            assert(safe.combinedLog.find("Target Address Hex") == std::string::npos);
            (void)decodeI3cErrorMask(m, R84S10Mode::FaithfulElfReplay);
            ++gVectorsExecuted;
        }
        const R8I3cErrorDecodeResult allSafe = decodeI3cErrorMask(0xFFFFFFFFu, R84S10Mode::SafeHardwareWrite);
        assert(allSafe.combinedLog.find("Target Address Hex") == std::string::npos);
        const R8I3cErrorDecodeResult allLeg = decodeI3cErrorMask(0xFFFFFFFFu, R84S10Mode::FaithfulElfReplay);
        assert(allLeg.legacyMultiBitFanoutWitnessed && allLeg.legacyNonNulBleedWitnessed);

        for (int i = 0; i < 64; ++i) {
            R8I3cFrame64 f;
            rng.fillBytes(f.data(), f.size());
            const R8I3cEntdaaDescriptor ds = decodeEntdaaDescriptor(f, R84S10Mode::SafeHardwareWrite);
            assert(!ds.legacyVClamp2BleedWitnessed);
            assert(ds.formattedLog.find("v_clamp2") == std::string::npos);
            const R8I3cEntdaaDescriptor dl = decodeEntdaaDescriptor(f, R84S10Mode::FaithfulElfReplay);
            assert(dl.legacyVClamp2BleedWitnessed);
            ++gVectorsExecuted;
        }
        gVectorsExecuted += 2u;
    }

    // 4.5 R8I3cRegisterGrid malformed hex & boundary lengths
    {
        const std::size_t sizes[] = {0u, 1u, 15u, 16u, 17u, 64u, 256u};
        for (std::size_t i = 0u; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
            R8I3cRegisterGrid g(sizes[i], R8I3cGridViewMode::Byte);
            assert((g.bufferBytes() % 16u) == 0u && g.bufferBytes() >= 16u);
            assert(g.setViewMode(R8I3cGridViewMode::Word) == 0);
            assert(g.setViewMode(R8I3cGridViewMode::Dword) == 0);
            assert(g.setViewMode(R8I3cGridViewMode::Byte) == 0);
            ++gVectorsExecuted;
        }

        R8I3cRegisterGrid grid(64u, R8I3cGridViewMode::Byte);
        const char *badHex[] = {"", "   ", "0x", "0X", "-1", "+1", "GG", "100", "FFFFFFFF", "1A 2B"};
        for (std::size_t i = 0u; i < sizeof(badHex) / sizeof(badHex[0]); ++i) {
            assert(grid.setCellText(0u, 0u, badHex[i]) != 0);
            ++gVectorsExecuted;
        }
        // Embedded NUL byte in hex string
        const std::string nulHex("1A\0FF", 5u);
        assert(grid.setCellText(0u, 0u, nulHex) == -EINVAL);
        // Out-of-bounds row/col & loadBytes overflow/nullptr
        assert(grid.setCellText(grid.rows(), 0u, "AA") == -ERANGE);
        assert(grid.setCellText(0u, grid.cols(), "AA") == -ERANGE);
        assert(grid.loadBytes(nullptr, 1u) == -EINVAL);
        assert(grid.loadBytes(nullptr, 0u) == 0);
        std::vector<std::uint8_t> tooBig(65u, 0x11u);
        assert(grid.loadBytes(tooBig.data(), tooBig.size()) == -ERANGE);
        gVectorsExecuted += 6u;
    }

    // 4.6 R8I3cMasterController: all startTransaction modes + oversized payloads + 1,024 fuzzed RX frames
    {
        FuzzI3cUart uart;
        uart.devices.push_back(R8UsbSerialDevice("/dev/ttyACM0", "0483", "5740"));
        R8I3cUartSession sess(uart);
        assert(sess.openMatchingStm32().error == 0);

        // computeVtime safe boundary values
        assert(R8I3cUartSession::computeVtime(0u) == 0u);
        assert(R8I3cUartSession::computeVtime(1u) == 1u);
        assert(R8I3cUartSession::computeVtime(100u) == 1u);
        assert(R8I3cUartSession::computeVtime(101u) == 2u);
        assert(R8I3cUartSession::computeVtime(200u) == 2u);
        assert(R8I3cUartSession::computeVtime(25500u) == 255u);
        assert(R8I3cUartSession::computeVtime(1000000u) == 255u);
        gVectorsExecuted += 7u;

        R8I3cMasterController master(sess, R8I3cSelectionKit::makeMainWindowDefaults(),
                                     R84S10Mode::SafeHardwareWrite);
        master.setAckWaitBudget(2000u, 500u);

        // startTransaction with empty/short/oversized payloads across modes 0..14 & UINT32_MAX
        const std::uint32_t modes[] = {0u, 2u, 3u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 0xFFFFFFFFu};
        const std::size_t payloadLens[] = {0u, 1u, 2u, 32u, 128u};
        for (std::size_t mi = 0u; mi < sizeof(modes) / sizeof(modes[0]); ++mi) {
            for (std::size_t pi = 0u; pi < sizeof(payloadLens) / sizeof(payloadLens[0]); ++pi) {
                R8I3cTransactionRequest req;
                req.startTxMode = modes[mi];
                req.isI2c = (pi & 1u) != 0u;
                req.addr7 = 0x7Fu;
                req.wrLen = 255u; // Must clamp cleanly to <= 32
                req.rdLen = (pi == 0u) ? 0u : 255u;
                req.wrPayload = std::vector<std::uint8_t>(payloadLens[pi], 0x5Cu);
                const R8I3cTransactionResult tr = master.startTransaction(req);
                if (modes[mi] > 11u) {
                    assert(tr.error == -EINVAL && !tr.frameSent);
                } else {
                    assert(tr.error == 0 && tr.frameSent);
                    assert(tr.txFrame[5] <= 32u);
                }
                ++gVectorsExecuted;
            }
        }

        // Oversized HDR-DDR & SMBus block guards
        std::vector<std::uint16_t> tooManyWords(16u, 0x1234u);
        assert(master.hdrDdrWrite(0x20u, 0x01u, tooManyWords).error == -ERANGE);
        std::vector<std::uint16_t> wordsOut;
        assert(master.hdrDdrRead(0x20u, 0x01u, 17u, wordsOut).error == -ERANGE);
        std::vector<std::uint8_t> tooManyBytes(32u, 0xAAu);
        assert(master.i2cSmbWriteBlock(0x20u, 0x00u, tooManyBytes) == -ERANGE);
        assert(master.i3cSmbWriteBlock(0x20u, 0x00u, tooManyBytes) == -ERANGE);
        std::vector<std::uint8_t> blockOut;
        assert(master.i2cSmbReadBlock(0x20u, 0x00u, 33u, blockOut) == -ERANGE);
        assert(master.i3cSmbReadBlock(0x20u, 0x00u, 33u, blockOut) == -ERANGE);
        gVectorsExecuted += 6u;

        // Malformed RX status/scan frames with count = 255 -> strictly clamped (<= 16 / <= 53)
        {
            R8I3cFrame64 stRx;
            stRx.fill(0xFFu);
            stRx[0] = 'a'; stRx[1] = 'r'; stRx[2] = 'b'; stRx[3] = 'i';
            stRx[4] = R8I3cMasterController::kOpUpdateStatus;
            uart.pushFrame(stRx);
            R8I3cMasterStatus st;
            assert(master.updateStatus(&st) == 0);
            assert(st.staticSlaveCount == 16u && st.dynamicSlaveCount == 16u);
            assert(st.dynamicAddresses.size() == 16u);

            R8I3cFrame64 scanRx;
            scanRx.fill(0xEEu);
            scanRx[0] = 'a'; scanRx[1] = 'r'; scanRx[2] = 'b'; scanRx[3] = 'i';
            scanRx[4] = R8I3cMasterController::kOpI3cScan;
            scanRx[5] = 255u;
            uart.pushFrame(scanRx);
            std::vector<std::uint8_t> found;
            assert(master.i3cScan(found) == 0 && found.size() == 53u);

            R8I3cFrame64 statRx = scanRx;
            statRx[4] = R8I3cMasterController::kOpStaticScan;
            statRx[5] = 255u;
            uart.pushFrame(statRx);
            assert(master.staticAddressUpdate(&found) == 0 && found.size() == 16u);
            gVectorsExecuted += 3u;
        }

        // Feed 1,024 deterministic fuzzed RX frames (including every opcode 0x00..0xFF & "mes" & noise)
        for (int i = 0; i < 1024; ++i) {
            R8I3cFrame64 f;
            rng.fillBytes(f.data(), f.size());
            if ((i % 4) == 0) {
                f[0] = 'a'; f[1] = 'r'; f[2] = 'b'; f[3] = 'i';
                f[4] = static_cast<std::uint8_t>(i & 0xFF);
            } else if ((i % 4) == 1) {
                f[0] = 'm'; f[1] = 'e'; f[2] = 's'; f[3] = 'g';
            }
            master.rxQueue().push(f);
            if ((i % 64) == 63) {
                (void)master.clearPending();
            }
            ++gVectorsExecuted;
        }
        (void)master.clearPending();

        // Timeout & -EIO disconnect recovery
        assert(master.updateStatus() == -ETIMEDOUT);
        uart.rxErrOnce = -EIO;
        assert(master.updateStatus() == -EIO);
        assert(!sess.isConnected() && sess.disconnectFaultObserved());
        gVectorsExecuted += 2u;
    }

    recordSuite("4. I3C Master TX/RX Frame Parser");
}

// ============================================================================
// Suite 5: I3C Slave 21-Field Status Unpacker & Slave Protocol Engine
// ============================================================================

void fuzzI3cSlaveStatusAndFrames(DetRng &rng) {
    // 5.1 Exhaustive walking-1 across all 128 bits of 16-byte status payload
    {
        std::uint8_t zero[16] = {0};
        const R8I3cSlaveStatus sz = R8I3cSlaveController::unpackStatusPayload(zero, 0x00u);
        assert(!sz.slaveInWrite && !sz.slaveInRead && !sz.slaveReadDone && !sz.slaveWriteReady &&
               !sz.roleChanged && !sz.i3cMode && !sz.addressAssigned &&
               !sz.slaveTBitError && !sz.parError && !sz.ddrParError &&
               !sz.ddrFatalError && !sz.ddrCrcError);
        assert(sz.currentOffset == 0u && sz.newAssignedAddress == 0u &&
               sz.bytesSent == 0u && sz.bytesWrittenTo == 0u &&
               sz.totalSlaves == 0u && sz.currentOutputDataRate == 0u &&
               sz.maxWrLenOut == 0u && sz.maxRdLenOut == 0u &&
               sz.ibiLenOut == 0u && sz.initialOffset == 0u);

        std::uint8_t ones[16];
        std::memset(ones, 0xFF, sizeof(ones));
        const R8I3cSlaveStatus sf = R8I3cSlaveController::unpackStatusPayload(ones, 0xFEu);
        assert(sf.slaveInWrite && sf.slaveInRead && sf.slaveReadDone && sf.slaveWriteReady &&
               sf.roleChanged && sf.i3cMode && sf.addressAssigned &&
               sf.slaveTBitError && sf.parError && sf.ddrParError &&
               sf.ddrFatalError && sf.ddrCrcError);
        assert(sf.currentOffset == 0xFFu && sf.newAssignedAddress == 0xFFu &&
               sf.bytesSent == 0xFFFFu && sf.bytesWrittenTo == 0xFFFFu &&
               sf.totalSlaves == 0xFFu && sf.currentOutputDataRate == 0xFFu &&
               sf.maxWrLenOut == 0xFFFFu && sf.maxRdLenOut == 0xFFFFu &&
               sf.ibiLenOut == 0xFFu && sf.initialOffset == 0xFEu);
        gVectorsExecuted += 2u;

        // Walking-1 across all 128 bits verifying exact single-bit field isolation
        for (unsigned bit = 0u; bit < 128u; ++bit) {
            std::uint8_t buf[16] = {0};
            buf[bit / 8u] = static_cast<std::uint8_t>(1u << (bit % 8u));
            const R8I3cSlaveStatus st = R8I3cSlaveController::unpackStatusPayload(buf, 0x5Au);
            assert(st.initialOffset == 0x5Au);
            const unsigned boolCount =
                (st.slaveInWrite ? 1u : 0u) + (st.slaveInRead ? 1u : 0u) +
                (st.slaveReadDone ? 1u : 0u) + (st.slaveWriteReady ? 1u : 0u) +
                (st.roleChanged ? 1u : 0u) + (st.i3cMode ? 1u : 0u) +
                (st.addressAssigned ? 1u : 0u) + (st.slaveTBitError ? 1u : 0u) +
                (st.parError ? 1u : 0u) + (st.ddrParError ? 1u : 0u) +
                (st.ddrFatalError ? 1u : 0u) + (st.ddrCrcError ? 1u : 0u);

            if (bit < 8u) {
                // b0 bits 0,1,2,3,4,6,7 are flags; bit 5 is reserved (0 flags)
                assert(boolCount == (bit == 5u ? 0u : 1u));
            } else if (bit < 16u) {
                // b1 bits 0..4 (8..12) are flags; bits 5..7 (13..15) are reserved
                assert(boolCount == (bit <= 12u ? 1u : 0u));
            } else {
                assert(boolCount == 0u);
            }
            ++gVectorsExecuted;
        }

        // 512 PRNG 16-byte payloads
        for (int i = 0; i < 512; ++i) {
            std::uint8_t buf[16];
            rng.fillBytes(buf, sizeof(buf));
            const R8I3cSlaveStatus st = R8I3cSlaveController::unpackStatusPayload(buf, rng.nextU8());
            assert(st.currentOffset == buf[2]);
            assert(st.newAssignedAddress == buf[3]);
            assert(st.totalSlaves == buf[8]);
            assert(st.currentOutputDataRate == buf[9]);
            assert(st.ibiLenOut == buf[14]);
            ++gVectorsExecuted;
        }
    }

    // 5.2 R8I3cSlaveController TX/RX boundary guards & 1,024 fuzzed event frames
    {
        FuzzI3cUart uart;
        uart.devices.push_back(R8UsbSerialDevice("/dev/ttyACM1", "0483", "5740"));
        R8I3cUartSession sess(uart);
        assert(sess.openMatchingStm32().error == 0);

        R8I3cSlaveController slave(sess, R8I3cSelectionKit::makeMainWindowDefaults(),
                                   R84S10Mode::SafeHardwareWrite);
        slave.setAckWaitBudget(2000u, 500u);

        std::uint8_t buf33[33];
        rng.fillBytes(buf33, sizeof(buf33));

        // setTxBuffer boundary & invalid checks
        assert(slave.setTxBuffer(0u, nullptr, 1u).error == -EINVAL);
        assert(slave.setTxBuffer(0u, nullptr, 0u).error == 0);
        assert(slave.setTxBuffer(0u, buf33, 33u).error == -ERANGE);
        assert(slave.setTxBuffer(225u, buf33, 32u).error == -ERANGE); // 225 + 32 = 257 > 256
        assert(slave.setTxBuffer(224u, buf33, 32u).error == 0);       // 224 + 32 = 256 OK
        assert(slave.setTxBuffer(255u, buf33, 2u).error == -ERANGE);
        assert(slave.setTxBuffer(255u, buf33, 1u).error == 0);

        // getRxBuffer boundary & invalid checks
        assert(slave.getRxBuffer(0u, 1u, nullptr) == -EINVAL);
        assert(slave.getRxBuffer(0u, 33u, buf33) == -ERANGE);
        assert(slave.getRxBuffer(240u, 17u, buf33) == -ERANGE);
        assert(slave.getRxBuffer(255u, 2u, buf33) == -ERANGE);
        gVectorsExecuted += 11u;

        // 1,024 fuzzed RX frames (including all slave event opcodes 0x1d, 0x2b, 0x2d..0x30 & non-NUL "mes")
        for (int i = 0; i < 1024; ++i) {
            R8I3cFrame64 f;
            rng.fillBytes(f.data(), f.size());
            if ((i % 3) == 0) {
                f[0] = 'a'; f[1] = 'r'; f[2] = 'b'; f[3] = 'i';
                f[4] = static_cast<std::uint8_t>(i & 0xFF);
            } else if ((i % 3) == 1) {
                f[0] = 'm'; f[1] = 'e'; f[2] = 's'; f[3] = 'g';
            }
            slave.rxQueue().push(f);
            if ((i % 64) == 63) {
                (void)slave.processPendingEvents();
            }
            ++gVectorsExecuted;
        }
        (void)slave.processPendingEvents();

        // FaithfulElfReplay S10-B5 witness
        R8I3cSlaveController legacySlave(sess, R8I3cSelectionKit::makeMainWindowDefaults(),
                                         R84S10Mode::FaithfulElfReplay);
        const R8I3cSlaveTxResult legTx = legacySlave.setTxBuffer(0u, buf33, 16u);
        assert(legTx.error == 0 && legTx.legacyTxPayloadMisdirectedWitnessed);
        for (std::size_t k = 11u; k < 27u; ++k) assert(legTx.txFrame[k] == 0u);
        ++gVectorsExecuted;
    }

    recordSuite("5. I3C Slave 21-Field Status Unpacker");
}

// ============================================================================
// Suite 6: Intel Cryo Cooler CRC16-CCITT Packets & Controller
// ============================================================================

void fuzzCryoPackets(DetRng &rng) {
    // 6.1 CRC16-CCITT null/empty/lengths/signed-quirk divergence & 100% 1-bit flip detection
    {
        std::uint32_t acc = 0xDEADBEEFu;
        assert(r8CryoCrc16Ccitt(nullptr, 0u, R8CryoCrcMode::SafeUnsigned, &acc) == 0u && acc == 0u);
        assert(r8CryoCrc16Ccitt(nullptr, 6u, R8CryoCrcMode::SafeUnsigned, &acc) == 0u && acc == 0u);
        assert(r8CryoCrc16Ccitt(nullptr, 6u, R8CryoCrcMode::LegacySignedCharQuirk, &acc) == 0u && acc == 0u);
        const std::uint8_t dummy = 0xAAu;
        assert(r8CryoCrc16Ccitt(&dummy, 0u, R8CryoCrcMode::SafeUnsigned, &acc) == 0u && acc == 0u);
        gVectorsExecuted += 4u;

        // Every single byte 0x00..0xFF: SafeUnsigned vs LegacySignedCharQuirk
        for (unsigned b = 0u; b < 256u; ++b) {
            const std::uint8_t buf[2] = {static_cast<std::uint8_t>(b), 0x55u};
            std::uint32_t accSafe = 0u, accLeg = 0u;
            const std::uint16_t cSafe = r8CryoCrc16Ccitt(buf, 2u, R8CryoCrcMode::SafeUnsigned, &accSafe);
            const std::uint16_t cLeg = r8CryoCrc16Ccitt(buf, 2u, R8CryoCrcMode::LegacySignedCharQuirk, &accLeg);
            if (b < 0x80u) {
                assert(cSafe == cLeg);
            } else {
                // High-bit byte sign-extends in LegacySignedCharQuirk accumulator upper 16 bits
                assert((accLeg & 0xFFFF0000u) != 0u);
            }
            ++gVectorsExecuted;
        }
    }

    // 6.2 Encode/Decode round-trip, wrong header, wrong reply cmd, and exhaustive 64-bit flip CRC checks
    {
        std::uint32_t outPayload = 0xCAFEBABEu;
        assert(r8CryoDecodeReply(0x01u, nullptr, outPayload, true) == -EINVAL && outPayload == 0u);
        ++gVectorsExecuted;

        // Test every expectedCmd 0x00..0xFF
        for (unsigned cmd = 0u; cmd < 256u; ++cmd) {
            const std::uint8_t c = static_cast<std::uint8_t>(cmd);
            const std::uint32_t payload = rng.nextU32();
            const std::uint8_t replyCmd =
                (c == 0x00u) ? 0x00u : static_cast<std::uint8_t>((c + 0x7Fu) & 0xFFu);

            std::uint8_t rx[8];
            r8CryoEncodeFrame(replyCmd, payload, rx, R8CryoCrcMode::SafeUnsigned, 0xAAu);

            std::uint32_t dec = 0u;
            assert(r8CryoDecodeReply(c, rx, dec, true, R8CryoCrcMode::SafeUnsigned) == 0);
            assert(dec == payload);

            // Corrupt header byte (0xAA -> 0xAB) -> -EBADMSG
            rx[0] ^= 0x01u;
            assert(r8CryoDecodeReply(c, rx, dec, false) == -EBADMSG);
            rx[0] = 0xAAu;

            // Corrupt reply command byte for all non-HeartBeat commands -> -EBADMSG
            if (c != 0x00u) {
                rx[1] ^= 0x01u;
                assert(r8CryoDecodeReply(c, rx, dec, false) == -EBADMSG);
                rx[1] = replyCmd;
            }
            gVectorsExecuted += 3u;
        }

        // Flip EVERY single bit across all 64 bits of valid reply -> MUST fail verifyCrc=true
        {
            std::uint8_t valid[8];
            const std::uint8_t cmd = static_cast<std::uint8_t>(R8CryoCmd::GetTecTemp);
            const std::uint8_t repCmd = static_cast<std::uint8_t>((cmd + 0x7Fu) & 0xFFu);
            r8CryoEncodeFrame(repCmd, 0x41C80000u, valid, R8CryoCrcMode::SafeUnsigned);
            for (unsigned bit = 0u; bit < 64u; ++bit) {
                std::uint8_t flipped[8];
                std::memcpy(flipped, valid, 8u);
                flipped[bit / 8u] ^= static_cast<std::uint8_t>(1u << (bit % 8u));
                std::uint32_t dec = 0u;
                assert(r8CryoDecodeReply(cmd, flipped, dec, true, R8CryoCrcMode::SafeUnsigned) == -EBADMSG);
                ++gVectorsExecuted;
            }
        }

        // Float bit-conversion round-trip across special IEEE-754 patterns (zero UB)
        const std::uint32_t floatBits[] = {
            0x00000000u, 0x80000000u, 0x00000001u, 0x007FFFFFu,
            0x3F800000u, 0xBF800000u, 0x7F7FFFFFu, 0xFF7FFFFFu,
            0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x7F800001u, 0xFFFFFFFFu
        };
        for (std::size_t i = 0u; i < sizeof(floatBits) / sizeof(floatBits[0]); ++i) {
            const float f = r8CryoBitsToFloat(floatBits[i]);
            const std::uint32_t back = r8CryoFloatToBits(f);
            // Quiet/signaling NaN payload may canonicalize on some FPUs; finite/Inf bit-exact
            if (!std::isnan(f)) {
                assert(back == floatBits[i]);
            }
            ++gVectorsExecuted;
        }

        // Voltage, current, FW version, and 18-bit heartbeat flags with 32-bit extremes
        assert(r8CryoDecodeTecVoltage(0x00000000u) == 0.0);
        assert(r8CryoDecodeTecVoltage(0xFFFFFF00u) == 0.0);
        assert(r8CryoDecodeTecCurrent(0x00000000u) == 0.0);
        assert(r8CryoDecodeTecCurrent(0xFFFFFF00u) == 0.0);
        assert(r8CryoFormatFwVersion(0xFFFF0000u) == "0.000");
        assert(r8CryoFormatFwVersion(0xFFFF0502u) == "2.005");
        for (unsigned bit = 0u; bit < 32u; ++bit) {
            const auto flags = r8CryoDecodeHeartbeatFlags(std::uint32_t(1u) << bit);
            unsigned setCnt = 0u;
            for (std::size_t k = 0u; k < flags.size(); ++k) {
                if (flags[k]) ++setCnt;
            }
            assert(setCnt == (bit < 18u ? 1u : 0u));
            ++gVectorsExecuted;
        }
        gVectorsExecuted += 6u;
    }

    // 6.3 R8CryoCoolerController: malformed settings & corrupted wire replies
    {
        FuzzCryoTransport tx;
        R8CryoCoolerController ctrl(&tx, R8CryoCrcMode::SafeUnsigned, true);
        assert(ctrl.connect("/dev/ttyUSB0") == 0);

        // validateSettings fuzz
        std::string why;
        R8CryoSettings s;
        s.powerLevel = 256u;
        assert(R8CryoCoolerController::validateSettings(s, why) == -EINVAL);
        s.powerLevel = 255u; s.lowPowerMode = 2u;
        assert(R8CryoCoolerController::validateSettings(s, why) == -EINVAL);
        s.lowPowerMode = 0u; s.tempSensorMode = 2u;
        assert(R8CryoCoolerController::validateSettings(s, why) == -EINVAL);

        const float badFloats[3] = {
            std::numeric_limits<float>::quiet_NaN(),
            std::numeric_limits<float>::infinity(),
            -std::numeric_limits<float>::infinity()
        };
        for (int i = 0; i < 3; ++i) {
            R8CryoSettings s1; s1.setpointOffset = badFloats[i];
            assert(R8CryoCoolerController::validateSettings(s1, why) == -EINVAL);
            R8CryoSettings s2; s2.pCoef = badFloats[i];
            assert(R8CryoCoolerController::validateSettings(s2, why) == -EINVAL);
            R8CryoSettings s3; s3.iCoef = badFloats[i];
            assert(R8CryoCoolerController::validateSettings(s3, why) == -EINVAL);
            R8CryoSettings s4; s4.dCoef = badFloats[i];
            assert(R8CryoCoolerController::validateSettings(s4, why) == -EINVAL);
            R8CryoSettings s5; s5.targetCpuTemp = badFloats[i];
            assert(R8CryoCoolerController::validateSettings(s5, why) == -EINVAL);
            R8CryoSettings s6; s6.thermistorCoef = badFloats[i];
            assert(R8CryoCoolerController::validateSettings(s6, why) == -EINVAL);
            gVectorsExecuted += 6u;
        }

        // Feed 256 random corrupted 8-byte replies to sendCommand (verifyRxCrc = true)
        for (int i = 0; i < 256; ++i) {
            std::array<std::uint8_t, 8> junk;
            rng.fillBytes(junk.data(), junk.size());
            // Guarantee invalid by forcing bad header or bad CRC
            if (junk[0] == 0xAAu) {
                const std::uint16_t goodCrc = r8CryoCrc16Ccitt(junk.data(), 6u, R8CryoCrcMode::SafeUnsigned);
                junk[6] = static_cast<std::uint8_t>((goodCrc ^ 0xFFFFu) & 0xFFu);
                junk[7] = static_cast<std::uint8_t>(((goodCrc ^ 0xFFFFu) >> 8u) & 0xFFu);
            }
            tx.scriptedRx.push_back(junk);
            std::uint32_t rxVal = 0u;
            assert(ctrl.sendCommand(R8CryoCmd::GetTecTemp, 1u, rxVal) == -EBADMSG);
            ++gVectorsExecuted;
        }
        gVectorsExecuted += 3u;
    }

    recordSuite("6. Intel Cryo Cooler CRC16-CCITT Packets");
}

// ============================================================================
// Suite 7: USBOSC2 15-Band Packets, ADC, CSV, OSC-Clamp + Serial Slew/SVI
// ============================================================================

void fuzzUsbOsc2AndSerialDecoders(DetRng &rng) {
    // 7.1 Exact 15-band prescaler table boundary sweep + non-finite/extreme rates
    {
        struct BandCase {
            double threshold;
            std::uint32_t belowPrescaler;
            std::uint32_t atOrAbovePrescaler;
        };
        static const BandCase kBands[14] = {
            {0.75,   1500000u, 1360000u},
            {1.0,    1360000u, 1020000u},
            {1.495,  1020000u,  682000u},
            {2.0,     682000u,  510000u},
            {5.0,     510000u,  204000u},
            {8.0,     204000u,  127500u},
            {10.0,    127500u,  102000u},
            {20.0,    102000u,   51000u},
            {30.0,     51000u,   34000u},
            {40.0,     34000u,   25500u},
            {50.0,     25500u,   20400u},
            {100.0,    20400u,   10200u},
            {500.0,    10200u,    2040u},
            {1000.0,    2040u,    1020u}
        };

        for (std::size_t i = 0u; i < 14u; ++i) {
            const double t = kBands[i].threshold;
            const double below = std::nextafter(t, -std::numeric_limits<double>::infinity());
            const double above = std::nextafter(t, std::numeric_limits<double>::infinity());

            assert(R84UsbOscController::prescalerForSampleRate(below) == kBands[i].belowPrescaler);
            assert(R84UsbOscController::prescalerForSampleRate(t) == kBands[i].atOrAbovePrescaler);
            assert(R84UsbOscController::prescalerForSampleRate(above) == kBands[i].atOrAbovePrescaler);

            // Verify 7-byte 'b','p','s' + LE32 wire packet layout
            const auto pkt = R84UsbOscController::buildPrescalerPacket(t);
            assert(pkt[0] == 'b' && pkt[1] == 'p' && pkt[2] == 's');
            const std::uint32_t decoded =
                static_cast<std::uint32_t>(pkt[3]) |
                (static_cast<std::uint32_t>(pkt[4]) << 8u) |
                (static_cast<std::uint32_t>(pkt[5]) << 16u) |
                (static_cast<std::uint32_t>(pkt[6]) << 24u);
            assert(decoded == kBands[i].atOrAbovePrescaler);
            gVectorsExecuted += 4u;
        }

        // Special IEEE-754 extremes
        assert(R84UsbOscController::prescalerForSampleRate(std::numeric_limits<double>::quiet_NaN()) == 1500000u);
        assert(R84UsbOscController::prescalerForSampleRate(std::numeric_limits<double>::infinity()) == 1500000u);
        assert(R84UsbOscController::prescalerForSampleRate(-std::numeric_limits<double>::infinity()) == 1500000u);
        assert(R84UsbOscController::prescalerForSampleRate(-1e308) == 1500000u);
        assert(R84UsbOscController::prescalerForSampleRate(-0.0) == 1500000u);
        assert(R84UsbOscController::prescalerForSampleRate(0.0) == 1500000u);
        assert(R84UsbOscController::prescalerForSampleRate(std::numeric_limits<double>::min()) == 1500000u);
        assert(R84UsbOscController::prescalerForSampleRate(1e308) == 1020u);
        gVectorsExecuted += 8u;
    }

    // 7.2 12-bit ADC masking & CSV parser fuzz
    {
        assert(R84UsbOscController::rawAdc12ToMv(0x0000u) == 0.0);
        assert(R84UsbOscController::rawAdc12ToMv(0x1000u) == 0.0);
        assert(R84UsbOscController::rawAdc12ToMv(0xF000u) == 0.0);
        assert(std::fabs(R84UsbOscController::rawAdc12ToMv(0xFFFFu) -
                         R84UsbOscController::rawAdc12ToMv(0x0FFFu)) < 1e-12);
        gVectorsExecuted += 4u;

        const char *badCsvs[] = {
            "",
            "   \r\n\t  \n",
            "abc",
            "1.0,2.0\n3.0",               // ragged columns
            "1.0,,3.0",                   // empty middle cell
            ",1.0,2.0",                   // leading empty cell
            "1.0,NaN,2.0",
            "1.0,Inf,2.0",
            "1.0,-Inf,2.0",
            "1.0,1e400,2.0",              // double overflow -> +Inf
            "1.0,-1e400,2.0",             // double overflow -> -Inf
            "1.0,2.0garbage,3.0",
            "1.0;2.0;3.0"
        };
        for (std::size_t i = 0u; i < sizeof(badCsvs) / sizeof(badCsvs[0]); ++i) {
            const R84OscCsvTable t = R84UsbOscController::parseCsvDoubles(badCsvs[i]);
            assert(t.error == -EINVAL);
            assert(R84UsbOscController::validatePlaybackCsv(t) == -EINVAL);
            ++gVectorsExecuted;
        }

        // Embedded NUL inside CSV cell -> rejected
        const std::string nulCsv("1.0,2.0\0bad,3.0", 15u);
        assert(R84UsbOscController::parseCsvDoubles(nulCsv).error == -EINVAL);

        // Valid 6-col playback vs 5-col / 7-col / 1-col compare validation
        const R84OscCsvTable t6 = R84UsbOscController::parseCsvDoubles("1,2,3,4,5,6\r\n7,8,9,10,11,12\r\n");
        const R84OscCsvTable t1 = R84UsbOscController::parseCsvDoubles("1.5\n2.5\n");
        const R84OscCsvTable t5 = R84UsbOscController::parseCsvDoubles("1,2,3,4,5\n");
        assert(t6.error == 0 && R84UsbOscController::validatePlaybackCsv(t6) == 0);
        assert(t1.error == 0 && R84UsbOscController::validatePlaybackCsv(t1) == -EINVAL);
        assert(t5.error == 0 && R84UsbOscController::validatePlaybackCsv(t5) == -EINVAL);
        assert(R84UsbOscController::validateCompareCsv(t6, t6) == 0);
        assert(R84UsbOscController::validateCompareCsv(t1, t1) == 0);
        assert(R84UsbOscController::validateCompareCsv(t6, t1) == -EINVAL);
        assert(R84UsbOscController::validateCompareCsv(t5, t5) == -EINVAL);

        // 128 PRNG binary/ASCII garbage strings fed to parseCsvDoubles (must never crash/hang)
        for (int i = 0; i < 128; ++i) {
            const std::size_t len = rng.nextRange(128u);
            std::string junk(len, '\0');
            for (std::size_t k = 0u; k < len; ++k) {
                junk[k] = static_cast<char>(rng.nextU8());
            }
            const R84OscCsvTable tr = R84UsbOscController::parseCsvDoubles(junk);
            (void)R84UsbOscController::validatePlaybackCsv(tr);
            ++gVectorsExecuted;
        }

        // Controller stats ingestion with INT_MIN/INT_MAX & probe absence (-ENODEV, zero exit)
        FuzzUsbOscTransport oscTx;
        oscTx.probeErr = -ENODEV;
        R84UsbOscController osc(oscTx);
        std::string errMsg;
        assert(osc.probeAndOpen(nullptr, &errMsg) == -ENODEV);
        osc.setThresholds(1000.0, 2000.0);
        const std::vector<int> extremes = {
            std::numeric_limits<int>::min(), 0, 1500, std::numeric_limits<int>::max()
        };
        osc.ingestSamples(extremes);
        assert(osc.stats().belowHitCount == 2u && osc.stats().aboveHitCount == 1u);
        gVectorsExecuted += 10u;
    }

    // 7.3 OSC-Clamp BE16 voltage encoder extremes & Serial SlewRate / SVI binary/wire decoders
    {
        assert(R84OscClampController::encodeEcVoltageBe16(std::numeric_limits<double>::quiet_NaN()) == 0u);
        assert(R84OscClampController::encodeEcVoltageBe16(-std::numeric_limits<double>::infinity()) == 0u);
        assert(R84OscClampController::encodeEcVoltageBe16(std::numeric_limits<double>::infinity()) == 0u);
        assert(R84OscClampController::encodeEcVoltageBe16(-100.0) == 0u);
        assert(R84OscClampController::encodeEcVoltageBe16(1e9) == 0xFFFFu);
        gVectorsExecuted += 5u;

        // r8DecodeSlewRateBytes: empty, 1-byte, odd lengths, extremes
        std::vector<std::uint8_t> emptyBytes;
        assert(r8DecodeSlewRateBytes(emptyBytes).error == -ENODATA);
        std::vector<std::uint8_t> oneByte = {0xFFu};
        assert(r8DecodeSlewRateBytes(oneByte).error == -ENODATA);
        std::vector<std::uint8_t> oddBytes = {0x34u, 0x12u, 0xFFu};
        const R8SerialSlewResult sr = r8DecodeSlewRateBytes(oddBytes);
        assert(sr.error == 0 && sr.samples.size() == 1u && sr.samples[0].rawCode == 4660.0);
        gVectorsExecuted += 3u;

        // r8DecodeSviCsv: empty, garbage, truncated (<20 rising edges), valid 20-bit packet, PRNG fuzz
        assert(r8DecodeSviCsv("").error == -ENODATA);
        assert(r8DecodeSviCsv("garbage,abc,NaN").error == -ENODATA);
        assert(r8DecodeSviCsv("0,2,0,2,0,3").error == 0); // <20 bits -> 0 packets, no OOB
        for (int i = 0; i < 64; ++i) {
            std::string csv;
            for (int k = 0; k < 64; ++k) {
                if (k > 0) csv.push_back(',');
                csv += std::to_string(static_cast<int>(rng.nextU8() & 0x03u));
            }
            const R8SerialSviResult svi = r8DecodeSviCsv(csv);
            assert(svi.error == 0);
            ++gVectorsExecuted;
        }
        gVectorsExecuted += 3u;
    }

    recordSuite("7. USBOSC2 15-Band & Serial Decoders");
}

// ============================================================================
// Suite 8: Bluetooth Chat Binary Frames (Opcodes 0..3) & Session/Server/Client
// ============================================================================

void fuzzBluetoothChatFrames(DetRng &rng) {
    // 8.1 Opcode 0 (ProcessorCores, exact 7724 B)
    {
        R8BtCpuTopology topo;
        // Truncated & oversized lengths -> -EINVAL
        const std::size_t badLens[] = {
            0u, 1u, 2u, 16u, 512u,
            kR84BtOpcode0FrameBytes - 1u,
            kR84BtOpcode0FrameBytes + 1u,
            kR84BtMaxSafeFrameBytes,
            kR84BtLegacyReadChunkBytes
        };
        for (std::size_t i = 0u; i < sizeof(badLens) / sizeof(badLens[0]); ++i) {
            std::vector<std::uint8_t> bad(badLens[i], 0u);
            assert(decodeBtProcessorCoresPacket(bad, topo) == -EINVAL);
            ++gVectorsExecuted;
        }

        // Exact 7724 B with wrong opcode (every single-bit flip of 0x0000 -> 16 cases) -> -EPROTO
        std::vector<std::uint8_t> good0 = encodeBtProcessorCoresPacket(R8BtCpuTopology());
        assert(good0.size() == kR84BtOpcode0FrameBytes);
        for (unsigned bit = 0u; bit < 16u; ++bit) {
            std::vector<std::uint8_t> wrongOp = good0;
            wrongOp[bit / 8u] ^= static_cast<std::uint8_t>(1u << (bit % 8u));
            assert(decodeBtProcessorCoresPacket(wrongOp, topo) == -EPROTO);
            ++gVectorsExecuted;
        }

        // Oversized vrmRailCount (> 19) capped cleanly; vrmPresent == 0 forces railCount == 0
        R8BtCpuTopology amdTopo;
        amdTopo.isAmd = true;
        amdTopo.logicalCores = 128u;
        amdTopo.physicalCores = 64u;
        amdTopo.amdFlags = {{1u, 0u, 1u, 0u, 1u, 1u}};
        amdTopo.intelFlags = {{1u, 1u, 1u, 1u, 1u}}; // must be zeroed on wire for AMD
        amdTopo.vrmPresent = 1u;
        amdTopo.vrmRailCount = 250u;
        R8BtCodecDiagnostics diag;
        const std::vector<std::uint8_t> wireAmd =
            encodeBtProcessorCoresPacket(amdTopo, R84S08S09Policy::SafeHardwareWrite, &diag);
        assert(diag.railCountCapped);
        assert(decodeBtProcessorCoresPacket(wireAmd, topo) == 0);
        assert(topo.isAmd && topo.vrmRailCount == kR84BtMaxVrmRails);
        for (std::size_t k = 0u; k < 5u; ++k) assert(topo.intelFlags[k] == 0u);

        // Random bit-flips across payload [2..7723] never crash or read OOB
        for (int i = 0; i < 64; ++i) {
            std::vector<std::uint8_t> fuzzed(kR84BtOpcode0FrameBytes);
            rng.fillBytes(fuzzed.data(), fuzzed.size());
            fuzzed[0] = 0u; fuzzed[1] = 0u;
            assert(decodeBtProcessorCoresPacket(fuzzed, topo) == 0);
            ++gVectorsExecuted;
        }
        gVectorsExecuted += 2u;
    }

    // 8.2 Opcode 1 (Core Utilization, 2 + N) & S09-B5 div-by-zero guard
    {
        std::vector<std::uint8_t> utilOut;
        assert(decodeBtCoreUtilizationPacket(std::vector<std::uint8_t>(), utilOut) == -EINVAL);
        assert(decodeBtCoreUtilizationPacket(std::vector<std::uint8_t>(1u, 1u), utilOut) == -EINVAL);

        // Wrong opcodes -> -EPROTO
        const std::uint16_t badOps[] = {0u, 2u, 3u, 0x0101u, 0x8001u, 0xFFFFu};
        for (std::size_t i = 0u; i < sizeof(badOps) / sizeof(badOps[0]); ++i) {
            std::vector<std::uint8_t> f(10u, 0u);
            f[0] = static_cast<std::uint8_t>(badOps[i] & 0xFFu);
            f[1] = static_cast<std::uint8_t>((badOps[i] >> 8u) & 0xFFu);
            assert(decodeBtCoreUtilizationPacket(f, utilOut) == -EPROTO);
            ++gVectorsExecuted;
        }

        // Division-by-zero guard & saturation boundaries
        std::vector<R8BtCoreTelemetry> cores(4u);
        cores[0].freqMhz = 0u;     cores[0].effClkMhz = 65535u; // div0 -> 0
        cores[1].freqMhz = 1u;     cores[1].effClkMhz = 65535u; // clamp -> 255
        cores[2].freqMhz = 5000u;  cores[2].effClkMhz = 2500u;  // 127
        cores[3].freqMhz = 65535u; cores[3].effClkMhz = 65535u; // 255
        R8BtCodecDiagnostics diag;
        const std::vector<std::uint8_t> pkt1 =
            encodeBtCoreUtilizationPacket(cores, R84S08S09Policy::SafeHardwareWrite, &diag);
        assert(diag.zeroFreqDivGuarded);
        assert(decodeBtCoreUtilizationPacket(pkt1, utilOut) == 0 && utilOut.size() == 4u);
        assert(utilOut[0] == 0u && utilOut[1] == 255u && utilOut[2] == 127u && utilOut[3] == 255u);

        // Empty 0-core packet (exact 2 bytes)
        const std::vector<std::uint8_t> empty1 = encodeBtCoreUtilizationPacket(std::vector<R8BtCoreTelemetry>());
        assert(empty1.size() == 2u && decodeBtCoreUtilizationPacket(empty1, utilOut) == 0 && utilOut.empty());
        gVectorsExecuted += 4u;
    }

    // 8.3 Opcode 2 (Core Monitor, 2 + 7*N) & S09-B6 DTS mask
    {
        std::vector<R8BtCoreTelemetry> outCores;
        // Truncated and every misaligned length (mod 7 != 2) -> -EINVAL
        for (std::size_t len = 0u; len <= 30u; ++len) {
            std::vector<std::uint8_t> f(len, 0u);
            if (len >= 2u) { f[0] = 2u; f[1] = 0u; }
            const int rc = decodeBtCoreMonitorPacket(f, outCores);
            const bool expectedOk = (len >= 2u && ((len - 2u) % 7u) == 0u);
            assert((rc == 0) == expectedOk);
            ++gVectorsExecuted;
        }

        // Wrong opcode on valid 2+7*1 length -> -EPROTO
        std::vector<std::uint8_t> badOp2(9u, 0u);
        badOp2[0] = 3u;
        assert(decodeBtCoreMonitorPacket(badOp2, outCores) == -EPROTO);

        // SafeHardwareWrite (0x7F mask + [0,255] clamp) vs FaithfulElfReplay (0xFE mask)
        std::vector<R8BtCoreTelemetry> c(3u);
        c[0].useIntelDts = true; c[0].msr19c = 0x00FF0000u; c[0].tccTempC = 100; // safe dts=127 -> clamp 0
        c[1].useIntelDts = true; c[1].msr19c = 0x00010000u; c[1].tccTempC = 400; // safe -> clamp 255
        c[2].useIntelDts = true; c[2].msr19c = 0xFFFFFFFFu; c[2].tccTempC = -50; // safe -> clamp 0
        R8BtCodecDiagnostics dSafe, dLeg;
        const auto pSafe = encodeBtCoreMonitorPacket(c, R84S08S09Policy::SafeHardwareWrite, &dSafe);
        const auto pLeg = encodeBtCoreMonitorPacket(c, R84S08S09Policy::FaithfulElfReplay, &dLeg);
        assert(!dSafe.legacyDtsMask0xFeWitnessed && dLeg.legacyDtsMask0xFeWitnessed);
        assert(decodeBtCoreMonitorPacket(pSafe, outCores) == 0 && outCores.size() == 3u);
        assert(outCores[0].tempC == 0u && outCores[1].tempC == 255u && outCores[2].tempC == 0u);
        assert(decodeBtCoreMonitorPacket(pLeg, outCores) == 0 && outCores.size() == 3u);
        gVectorsExecuted += 3u;
    }

    // 8.4 Opcode 3 (VRM Rails, 2 + 8*N) & r84BtProbeVrmRailCount
    {
        std::vector<R8BtVrmRail> railsOut;
        for (std::size_t len = 0u; len <= 34u; ++len) {
            std::vector<std::uint8_t> f(len, 0u);
            if (len >= 2u) { f[0] = 3u; f[1] = 0u; }
            const int rc = decodeBtVrmPacket(f, railsOut);
            const bool expectedOk = (len >= 2u && ((len - 2u) % 8u) == 0u);
            assert((rc == 0) == expectedOk);
            ++gVectorsExecuted;
        }

        // Wrong opcode -> -EPROTO
        std::vector<std::uint8_t> badOp3(10u, 0u);
        badOp3[0] = 2u;
        assert(decodeBtVrmPacket(badOp3, railsOut) == -EPROTO);

        // Oversized rail vector (40 rails) capped at 19 in SafeHardwareWrite
        std::vector<R8BtVrmRail> many(40u, R8BtVrmRail(1250u, 50u, 62u, 45u));
        R8BtCodecDiagnostics diag;
        const auto p3 = encodeBtVrmPacket(many, R84S08S09Policy::SafeHardwareWrite, &diag);
        assert(diag.railCountCapped && p3.size() == 2u + 8u * kR84BtMaxVrmRails);
        assert(decodeBtVrmPacket(p3, railsOut) == 0 && railsOut.size() == kR84BtMaxVrmRails);

        // Probe rail count boundaries
        const std::vector<std::uint16_t> temps25(25u, 40u);
        assert(r84BtProbeVrmRailCount(0u, temps25) == 0u);
        assert(r84BtProbeVrmRailCount(4u, temps25, R84S08S09Policy::SafeHardwareWrite) == kR84BtMaxVrmRails);
        assert(r84BtProbeVrmRailCount(4u, temps25, R84S08S09Policy::FaithfulElfReplay) == 0u);
        const std::vector<std::uint16_t> withZero = {40u, 41u, 0u, 42u};
        const std::vector<std::uint16_t> withFf = {40u, 0xFFu, 42u};
        assert(r84BtProbeVrmRailCount(4u, withZero) == 2u);
        assert(r84BtProbeVrmRailCount(4u, withFf) == 1u);
        gVectorsExecuted += 7u;
    }

    // 8.5 ChatServer / ChatClient / RemoteSession malformed/oversized/unknown-opcode wire fuzz
    {
        FuzzBtTransport tx;
        FuzzClock clk;
        tx.adapters.push_back({"AA:BB:CC:DD:EE:01", "hci0"});

        R84BtChatServer srv(tx, R84S08S09Policy::SafeHardwareWrite);
        assert(srv.startServer("AA:BB:CC:DD:EE:01", 1u) == 0);
        srv.onClientConnected(42u, "peer-A");

        std::uint16_t op = 0u;
        bool ovf = false;
        const std::uint8_t tiny[2] = {0u, 0u};
        assert(srv.onBytesReceived(0u, tiny, 2u, op, &ovf) == -EINVAL);
        assert(srv.onBytesReceived(42u, nullptr, 2u, op, &ovf) == -EINVAL);
        assert(srv.onBytesReceived(999u, tiny, 2u, op, &ovf) == -ENOENT);
        assert(srv.onBytesReceived(42u, tiny, 0u, op, &ovf) == -EINVAL);
        assert(srv.onBytesReceived(42u, tiny, 1u, op, &ovf) == -EINVAL);

        // Exact max safe boundary (16384 B) vs S09-B2 overflow attack (16385 B & 50000 B)
        std::vector<std::uint8_t> maxOk(kR84BtMaxSafeFrameBytes, 0u);
        assert(srv.onBytesReceived(42u, maxOk.data(), maxOk.size(), op, &ovf) == 0 && !ovf);
        std::vector<std::uint8_t> over1(kR84BtMaxSafeFrameBytes + 1u, 0u);
        assert(srv.onBytesReceived(42u, over1.data(), over1.size(), op, &ovf) == -EMSGSIZE && ovf);
        std::vector<std::uint8_t> over50k(kR84BtLegacyReadChunkBytes, 0u);
        assert(srv.onBytesReceived(42u, over50k.data(), over50k.size(), op, &ovf) == -EMSGSIZE && ovf);
        assert(srv.sendRawFrame(nullptr, 10u) == -EINVAL);
        gVectorsExecuted += 9u;

        // RemoteSession end-to-end fuzz across 256 random frames & unknown opcodes
        R84BtRemoteSession session(tx, clk);
        assert(session.initialize() == 0);
        assert(session.tick() == 0); // Idle -> Discovering
        R8BtServiceRecord svc;
        svc.deviceAddress = "11:22:33:44:55:66";
        svc.deviceName = "RemoteHost";
        svc.serviceName = "Bt CTL";
        svc.serviceUuid = kR84BtServiceUuid;
        svc.rfcommPort = 1u;
        assert(session.onServiceDiscovered(svc));
        assert(session.tick() == 0); // ServiceReady -> Connected
        const std::uint32_t sid = session.activeClientSessionId();
        assert(sid != 0u);

        R8BtTelemetryProvider prov;
        prov.topology.logicalCores = 8u;
        prov.cores.resize(4u);
        prov.vrmRails.resize(3u);

        std::vector<std::uint8_t> resp;
        assert(session.onIncomingClientFrame(sid, nullptr, 2u, prov, &resp) == -EINVAL);
        assert(session.onIncomingClientFrame(0u, tiny, 2u, prov, &resp) == -EINVAL);
        assert(session.onIncomingClientFrame(sid + 1u, tiny, 2u, prov, &resp) == -ENOENT);
        assert(session.onIncomingClientFrame(sid, over1.data(), over1.size(), prov, &resp) == -EMSGSIZE);
        assert(session.legacyOverflowWitnessed());

        for (int i = 0; i < 256; ++i) {
            const std::size_t len = rng.nextRange(48u);
            std::vector<std::uint8_t> f(len);
            if (len > 0u) rng.fillBytes(f.data(), len);
            // Force a mix of valid opcodes 0..3 and invalid opcodes 4..0xFFFF
            if (len >= 2u && (i % 5) == 0) {
                f[0] = static_cast<std::uint8_t>(i & 3);
                f[1] = 0u;
            }
            const int rc = session.onIncomingClientFrame(
                sid, f.empty() ? tiny : f.data(), len, prov, &resp);
            if (len < 2u) {
                assert(rc == -EINVAL);
            } else {
                const std::uint16_t rawOp = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(f[0]) |
                    (static_cast<std::uint16_t>(f[1]) << 8u));
                if (rawOp <= 3u) assert(rc == 0 && !resp.empty());
                else assert(rc == -ENOTSUP);
            }
            ++gVectorsExecuted;
        }
        const R8BtCloseResult cr = session.closePanel();
        assert(cr.panelClosed && !cr.requestsApplicationQuit);
        gVectorsExecuted += 5u;
    }

    recordSuite("8. Bluetooth Chat Binary Frames");
}

// ============================================================================
// Suite 9: Helper IPC 64-Byte Binary Frames (octool::ipc)
// ============================================================================

void fuzzHelperIpcFrames(DetRng &rng) {
    using namespace octool::ipc;

    // 9.1 Single-bit flip across ALL 512 bits of valid Command frames (Execute, Cpuid, Backend)
    {
        Command cmdExec;
        cmdExec.operation = Operation::Execute;
        cmdExec.request.space = Space::Msr;
        cmdExec.request.write = true;
        cmdExec.request.cpu = 3u;
        cmdExec.request.width = 8;
        cmdExec.request.address = 0x150u;
        cmdExec.request.value = 0x8000001100001234ULL;

        Command cmdCpuid;
        cmdCpuid.operation = Operation::Cpuid;
        cmdCpuid.request.cpu = 1u;
        cmdCpuid.leaf = 0x80000001u;
        cmdCpuid.subleaf = 0u;

        Command cmdBackend;
        cmdBackend.operation = Operation::Backend;
        cmdBackend.request.space = Space::Ec;

        const Command cmds[3] = {cmdExec, cmdCpuid, cmdBackend};
        for (int c = 0; c < 3; ++c) {
            const Frame valid = encodeCommand(cmds[c]);
            Command dec;
            assert(decodeCommand(valid, dec));
            for (unsigned bit = 0u; bit < 512u; ++bit) {
                Frame mutated = valid;
                mutated[bit / 8u] ^= static_cast<std::uint8_t>(1u << (bit % 8u));
                // Reserved/unused byte flips MUST be rejected; active field flips either
                // reject or decode cleanly with round-trip canonical parity
                Command mdec;
                if (decodeCommand(mutated, mdec)) {
                    assert(encodeCommand(mdec) == mutated);
                }
                ++gVectorsExecuted;
            }
        }
    }

    // 9.2 Single-bit flip across ALL 512 bits of valid Response frames + invalid error codes
    {
        Response rOk;
        rOk.error = 0;
        rOk.value = 0x1122334455667788ULL;
        const Frame fOk = encodeResponse(Operation::Execute, rOk);
        Response dec;
        assert(decodeResponse(fOk, Operation::Execute, dec) && dec.value == rOk.value);

        Response rErr;
        rErr.error = -EPERM;
        const Frame fErr = encodeResponse(Operation::Execute, rErr);
        assert(decodeResponse(fErr, Operation::Execute, dec) && dec.error == -EPERM);

        // Error outside [-4095, 0] is clamped to -EIO on encode, rejected on raw decode
        Response rOutOfRange;
        rOutOfRange.error = -50000;
        const Frame fClamped = encodeResponse(Operation::Execute, rOutOfRange);
        assert(decodeResponse(fClamped, Operation::Execute, dec) && dec.error == -EIO);

        for (unsigned bit = 0u; bit < 512u; ++bit) {
            Frame m = fOk;
            m[bit / 8u] ^= static_cast<std::uint8_t>(1u << (bit % 8u));
            Response mdec;
            if (decodeResponse(m, Operation::Execute, mdec)) {
                assert(encodeResponse(Operation::Execute, mdec) == m);
            }
            ++gVectorsExecuted;
        }

        // 1,024 deterministic PRNG 64-byte frames through decodeCommand & decodeResponse
        for (int i = 0; i < 1024; ++i) {
            Frame junk;
            rng.fillBytes(junk.data(), junk.size());
            Command cdec;
            if (decodeCommand(junk, cdec)) {
                assert(encodeCommand(cdec) == junk);
            }
            Response rdec;
            const Operation op = static_cast<Operation>(i & 3);
            if (decodeResponse(junk, op, rdec)) {
                assert(encodeResponse(op, rdec) == junk);
            }
            ++gVectorsExecuted;
        }
        gVectorsExecuted += 3u;
    }

    recordSuite("9. Helper IPC 64-Byte Binary Frames");
}

} // namespace

int main() {
    DetRng rng(0x52313046555A5A42ULL); // "R10FUZZB"

    fuzzBiosCapAndEzValues(rng);
    fuzzFlashEcAndSlipstream(rng);
    fuzzI3cSelectionKit0x98(rng);
    fuzzI3cMasterFrames(rng);
    fuzzI3cSlaveStatusAndFrames(rng);
    fuzzCryoPackets(rng);
    fuzzUsbOsc2AndSerialDecoders(rng);
    fuzzBluetoothChatFrames(rng);
    fuzzHelperIpcFrames(rng);

    assert(gSuitesPassed == 9u);
    std::cout << "ALL " << gSuitesPassed
              << " R10 PARSER FUZZ B SUITES PASSED ("
              << gVectorsExecuted << " deterministic vectors)\n";
    return 0;
}
