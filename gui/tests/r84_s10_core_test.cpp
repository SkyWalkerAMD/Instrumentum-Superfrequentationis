// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s10_i3c.h"
#include "bounded_json.h"

#include <algorithm>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

using namespace octool::core;

namespace {

int gTestsPassed = 0;

void recordPass(const char *name) {
    ++gTestsPassed;
    std::cout << "[PASS] " << name << "\n";
}

class VirtualTestClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return nowUs_; }
    int delayUs(std::uint32_t us) override {
        ++delayCalls;
        if (cancelAfterCalls > 0u && delayCalls >= cancelAfterCalls) {
            return -ECANCELED;
        }
        nowUs_ += us;
        return 0;
    }

    std::uint64_t nowUs_ = 0u;
    unsigned delayCalls = 0u;
    unsigned cancelAfterCalls = 0u;
};

struct ScriptedRxChunk {
    std::vector<std::uint8_t> bytes;
    int errorCode; // 0 = deliver bytes, < 0 = return -errno

    ScriptedRxChunk() : errorCode(0) {}
    explicit ScriptedRxChunk(const std::vector<std::uint8_t> &b) : bytes(b), errorCode(0) {}
    explicit ScriptedRxChunk(int err) : errorCode(err) {}
};

class MockI3cUartTransport final : public R8I3cUartTransport {
public:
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
        return openReturnFd;
    }

    void closePort() override {
        ++closeCalls;
        connected = false;
    }

    bool isConnected() const override { return connected; }

    int send64(const std::uint8_t frame[64]) override {
        ++sendCalls;
        if (failSendAfter > 0u && sendCalls >= failSendAfter) {
            return sendError;
        }
        if (sendError != 0 && failSendAfter == 0u) {
            return sendError;
        }
        R8I3cFrame64 copy;
        std::memcpy(copy.data(), frame, 64u);
        sentFrames.push_back(copy);

        if (autoResponder) {
            R8I3cFrame64 reply;
            if (autoResponder(copy, reply)) {
                pushRxFrame(reply);
            }
        }
        return 64;
    }

    int receive64(std::uint8_t out[64], std::size_t maxLen) override {
        ++receiveCalls;
        if (rxChunks.empty()) {
            return 0; // VTIME timeout (no bytes ready)
        }
        ScriptedRxChunk chunk = rxChunks.front();
        rxChunks.pop_front();
        if (chunk.errorCode < 0) {
            return chunk.errorCode;
        }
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

    void pushRxError(int negErrno) {
        rxChunks.push_back(ScriptedRxChunk(negErrno));
    }

    std::vector<R8UsbSerialDevice> devices;
    int openError = 0;
    int openReturnFd = 7;
    int sendError = 0;
    unsigned failSendAfter = 0u;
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
    std::function<bool(const R8I3cFrame64 &, R8I3cFrame64 &)> autoResponder;
    VirtualTestClock testClock;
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
    f[3] = 0u;
    f[4] = opcode;
    f[5] = wrLen;
    f[6] = rdLen;
    f[7] = addrOrCmd;
    const std::size_t n = std::min<std::size_t>(payload.size(), 53u);
    if (n > 0u) {
        std::memcpy(&f[11], payload.data(), n);
    }
    return f;
}

R8I3cFrame64 makeMesRx(const std::string &text, bool fillNonNulTail = false) {
    R8I3cFrame64 f;
    f.fill(fillNonNulTail ? static_cast<std::uint8_t>('X') : 0u);
    f[0] = static_cast<std::uint8_t>('m');
    f[1] = static_cast<std::uint8_t>('e');
    f[2] = static_cast<std::uint8_t>('s');
    f[3] = static_cast<std::uint8_t>(' ');
    const std::size_t n = std::min<std::size_t>(text.size(), 60u);
    if (n > 0u) {
        std::memcpy(&f[4], text.data(), n);
    }
    return f;
}

// ---------------------------------------------------------------------------
// Test 1: 42-Class Inventory & All Protocol Catalogs
// ---------------------------------------------------------------------------
void testInventoryAndCatalogs() {
    const std::vector<R84S10ClassInventoryEntry> &inv = r84S10ClassInventory();
    assert(inv.size() == 42u);
    unsigned nonQt = 0u;
    unsigned qt = 0u;
    for (std::size_t i = 0u; i < inv.size(); ++i) {
        assert(inv[i].className != nullptr && inv[i].className[0] != '\0');
        assert(inv[i].primaryVa != nullptr && inv[i].primaryVa[0] != '\0');
        if (inv[i].isQtClass) ++qt;
        else ++nonQt;
    }
    assert(nonQt == 4u);
    assert(qt == 38u);
    assert(std::string(inv[0].className) == "MY_UART");
    assert(std::string(inv[1].className) == "I3C_MASTER");
    assert(std::string(inv[2].className) == "I3C_SLAVE");
    assert(std::string(inv[3].className) == "SpreadSheetItem");

    assert(r84S10MasterModeNames().size() == 20u);
    assert(r84S10MasterModeNames()[0] == "I3C_CCC_NONE");
    assert(r84S10MasterModeNames()[8] == "I3C_CCC_HDR_DDR");
    assert(r84S10MasterModeNames()[19] == "Role Handover");

    const std::vector<R8I3cCccDescriptor> &cccs = r84S10CccCatalog();
    assert(cccs.size() == 57u); // 28 Broadcast + 29 Direct (ELF 0..56)
    unsigned bcast = 0u, direct = 0u;
    for (std::size_t i = 0u; i < cccs.size(); ++i) {
        if (cccs[i].isDirect) ++direct;
        else ++bcast;
    }
    assert(bcast == 28u && direct == 29u);
    assert(cccs[0].code == 0x00u && cccs[0].autoWrLen == 1u && cccs[0].autoRdLen == 0u);
    assert(cccs[9].code == 0x09u && cccs[9].autoWrLen == 2u && cccs[9].autoRdLen == 0u);
    assert(cccs[39].code == 0x8Bu && cccs[39].autoWrLen == 0u && cccs[39].autoRdLen == 2u);
    assert(cccs[40].code == 0x8Cu && cccs[40].autoWrLen == 0u && cccs[40].autoRdLen == 3u);
    assert(cccs[41].code == 0x8Du && cccs[41].autoWrLen == 0u && cccs[41].autoRdLen == 6u);
    assert(cccs[42].code == 0x8Eu && cccs[42].autoWrLen == 0u && cccs[42].autoRdLen == 1u);
    assert(cccs[44].code == 0x90u && cccs[44].autoWrLen == 0u && cccs[44].autoRdLen == 2u);
    assert(cccs[49].code == 0x95u && cccs[49].autoWrLen == 0u && cccs[49].autoRdLen == 4u);
    assert(cccs[52].code == 0x99u && cccs[52].autoWrLen == 0u && cccs[52].autoRdLen == 4u);
    assert(cccs[56].code == 0x9Du && cccs[56].autoWrLen == 1u && cccs[56].autoRdLen == 0u);

    assert(r84S10DefBytes().size() == 33u);
    assert(r84S10DefBytes()[0].value == 0x7Fu);
    assert(r84S10DefBytes()[13].value == 0x5Au);
    assert(r84S10DefBytes()[32].value == 0x84u);

    assert(r84S10BusInitStepNames().size() == 34u);
    assert(r84S10BusInitStepNames()[0] == "reset_num_static_slavenum");
    assert(r84S10BusInitStepNames()[33] == "set_buscon");

    assert(r84S10DcrCatalog().size() == 22u);
    assert(r84S10DcrCatalog()[0x13u] == "DCR_System_Controller");
    assert(r84S10OdrCatalog().size() == 13u);
    assert(r84S10SyncTimeUnits().size() == 4u);
    assert(r84S10HotJoinPolicies().size() == 3u);
    assert(r84S10ReqMasterPolicies().size() == 3u);
    assert(r84S10IbiPolicies().size() == 6u);
    assert(r84S10ErrorTable().size() == 24u);

    recordPass("testInventoryAndCatalogs");
}

// ---------------------------------------------------------------------------
// Test 2: MY_UART STM32 0483:5740 Discovery, Disconnect & S10-B10 Fix
// ---------------------------------------------------------------------------
void testUartDiscoveryDisconnectAndS10B10() {
    // S10-B10: No matching device -> fd remains -1, destructor NEVER calls closePort()!
    {
        MockI3cUartTransport mock;
        mock.devices.push_back(R8UsbSerialDevice("/dev/ttyUSB0", "10c4", "ea60"));
        {
            R8I3cUartSession sess(mock, R84S10Mode::SafeHardwareWrite);
            assert(sess.fd() == R8I3cUartSession::kInvalidFd);
            const R8I3cUartOpenResult r = sess.openMatchingStm32();
            assert(r.error == -ENODEV);
            assert(r.logLine == "No matching devices found\n");
            assert(!r.legacyUninitFdCloseRiskWitnessed);
            assert(sess.fd() == -1);
            assert(!sess.isConnected());
            sess.close();
            assert(sess.closeCallsSuppressed() >= 1u);
        }
        assert(mock.openCalls == 0u);
        assert(mock.closeCalls == 0u); // S10-B10 verified!
    }

    // S10-B10 mutation witness in FaithfulElfReplay: flags risk while still not closing invalid fd.
    {
        MockI3cUartTransport mock;
        R8I3cUartSession sess(mock, R84S10Mode::FaithfulElfReplay);
        const R8I3cUartOpenResult r = sess.openMatchingStm32();
        assert(r.error == -ENODEV);
        assert(r.legacyUninitFdCloseRiskWitnessed);
        assert(mock.closeCalls == 0u);
    }

    // Positive match on STM32 VCP 0483:5740 @ B1152000, 200 ms -> VTIME = 2, VMIN = 0.
    {
        MockI3cUartTransport mock;
        mock.devices.push_back(R8UsbSerialDevice("/dev/ttyUSB0", "0403", "6001"));
        mock.devices.push_back(R8UsbSerialDevice("/dev/ttyACM2", "0483", "5740"));
        R8I3cUartSession sess(mock);
        const R8I3cUartOpenResult r = sess.openMatchingStm32();
        assert(r.error == 0);
        assert(r.matchedDevPath == "/dev/ttyACM2");
        assert(r.configuredBaud == 1152000u);
        assert(r.configuredTimeoutMs == 200u);
        assert(r.vtimeDeciseconds == 2u);
        assert(r.vminBytes == 0u);
        assert(mock.lastDevPath == "/dev/ttyACM2");
        assert(mock.lastBaud == 1152000u);
        assert(mock.lastTimeoutMs == 200u);
        assert(sess.isConnected());
        assert(sess.fd() == 7);

        // EIO on receive triggers clean disconnect & single closePort().
        mock.pushRxError(-EIO);
        std::uint8_t buf[64];
        const int rrc = sess.receiveChunk(buf, 64u);
        assert(rrc == -EIO);
        assert(!sess.isConnected());
        assert(sess.disconnectFaultObserved());
        assert(sess.fd() == -1);
        assert(mock.closeCalls == 1u);

        // Subsequent send returns -ENODEV without closing again.
        R8I3cFrame64 f;
        f.fill(0u);
        assert(sess.sendFrame(f) == -ENODEV);
        assert(mock.closeCalls == 1u);
    }

    // ENODEV on send triggers clean disconnect.
    {
        MockI3cUartTransport mock;
        mock.devices.push_back(R8UsbSerialDevice("/dev/ttyACM0", "0483", "5740"));
        R8I3cUartSession sess(mock);
        assert(sess.openMatchingStm32().error == 0);
        mock.sendError = -ENODEV;
        R8I3cFrame64 f;
        f.fill(0u);
        assert(sess.sendFrame(f) == -ENODEV);
        assert(!sess.isConnected());
        assert(sess.disconnectFaultObserved());
        assert(mock.closeCalls == 1u);
    }

    recordPass("testUartDiscoveryDisconnectAndS10B10");
}

// ---------------------------------------------------------------------------
// Test 3: Framing Codec, Partial Reassembly, Queue & Poller (S10-B1/B2/B6/B9)
// ---------------------------------------------------------------------------
void testCodecFramingReassemblyQueueAndS10B1B2B6B9() {
    // 1. "arbi" encoding + "arb" decoding.
    {
        R8I3cHostFrameFields hf;
        hf.opcode = 0x01u;
        hf.wrLen = 2u;
        hf.rdLen = 4u;
        hf.addrOrOffset = 0x20u;
        hf.ccc = 0x95u;
        hf.hasDefByte = 1u;
        hf.defByte = 0x91u;
        hf.payload = {0xAAu, 0xBBu};
        const R8I3cFrame64 tx = encodeArbiFrame(hf);
        assert(tx[0] == 'a' && tx[1] == 'r' && tx[2] == 'b' && tx[3] == 'i');
        assert(tx[4] == 0x01u && tx[5] == 2u && tx[6] == 4u && tx[7] == 0x20u);
        assert(tx[8] == 0x95u && tx[9] == 1u && tx[10] == 0x91u);
        assert(tx[11] == 0xAAu && tx[12] == 0xBBu && tx[13] == 0u && tx[63] == 0u);

        const R8I3cFrame64 rx = makeArbRx(0x11u, 1u, 3u, 0x10u, {0x11u, 0x22u, 0x33u, 0x44u});
        const R8I3cDecodedRxFrame dec = decodeRxFrame(rx);
        assert(dec.kind == R8I3cRxFrameKind::ArbBinary);
        assert(dec.opcode == 0x11u && dec.wrLen == 1u && dec.rdLen == 3u && dec.addrOrCmd == 0x10u);
        assert(dec.payload.size() == 4u);
        assert(dec.payload[0] == 0x11u && dec.payload[3] == 0x44u);
    }

    // 2. S10-B6: "mes" 60-byte clamp with 64 non-NUL bytes (zero p[64]=0 heap overflow).
    {
        const R8I3cFrame64 shortMes = makeMesRx("STM32 ready\n", false);
        const R8I3cDecodedRxFrame d1 = decodeRxFrame(shortMes);
        assert(d1.kind == R8I3cRxFrameKind::MesAscii);
        assert(d1.asciiMessage == "STM32 ready\n");
        assert(d1.legacyMesgOverflowRiskWitnessed);

        const R8I3cFrame64 fullNoNul = makeMesRx(std::string(60u, 'A'), true);
        const R8I3cDecodedRxFrame d2 = decodeRxFrame(fullNoNul);
        assert(d2.kind == R8I3cRxFrameKind::MesAscii);
        assert(d2.asciiMessage.size() == 60u);
        assert(d2.asciiMessage == std::string(60u, 'A'));
    }

    // 3. S10-B2: Partial-read reassembly (SafeHardwareWrite vs FaithfulElfReplay mutation).
    {
        R8I3cFrame64 expected = makeArbRx(0x2Fu, 0u, 8u, 0x42u, {1, 2, 3, 4, 5, 6, 7, 8});
        expected[63] = 0xEEu;

        // Safe: 4 split chunks (11 + 19 + 17 + 17 = 64) reassemble identically!
        R8I3cFrameReassembler safeReasm(R84S10Mode::SafeHardwareWrite);
        R8I3cFrame64 out;
        assert(!safeReasm.feedChunk(&expected[0], 11u, out));
        assert(safeReasm.bufferedBytes() == 11u);
        assert(!safeReasm.feedChunk(&expected[11], 19u, out));
        assert(safeReasm.bufferedBytes() == 30u);
        assert(!safeReasm.feedChunk(&expected[30], 17u, out));
        assert(safeReasm.bufferedBytes() == 47u);
        assert(safeReasm.feedChunk(&expected[47], 17u, out));
        assert(out == expected);
        assert(!safeReasm.legacyBuf0OverwriteWitnessed());

        // Safe: back-to-back 2 frames (128 B) split across 3 chunks (40 + 40 + 48 B).
        R8I3cFrame64 expected2 = makeArbRx(0x30u, 12u, 0u, 0x11u, {9, 8, 7, 6});
        std::vector<std::uint8_t> stream128;
        stream128.insert(stream128.end(), expected.begin(), expected.end());
        stream128.insert(stream128.end(), expected2.begin(), expected2.end());
        R8I3cFrameReassembler multiReasm(R84S10Mode::SafeHardwareWrite);
        R8I3cFrame64 f1, f2;
        assert(!multiReasm.feedChunk(&stream128[0], 40u, f1));
        assert(multiReasm.feedChunk(&stream128[40], 40u, f1));
        assert(f1 == expected);
        assert(multiReasm.bufferedBytes() == 16u);
        assert(multiReasm.feedChunk(&stream128[80], 48u, f2));
        assert(f2 == expected2);
        assert(multiReasm.bufferedBytes() == 0u);

        // FaithfulElfReplay mutation witness: overwriting &buf[0] corrupts frame!
        R8I3cFrameReassembler buggyReasm(R84S10Mode::FaithfulElfReplay);
        R8I3cFrame64 corrupted;
        assert(!buggyReasm.feedChunk(&expected[0], 20u, corrupted));
        assert(buggyReasm.feedChunk(&expected[20], 44u, corrupted));
        assert(buggyReasm.legacyBuf0OverwriteWitnessed());
        assert(corrupted != expected); // Proof S10-B2 corrupts header bytes!
    }

    // 4. S10-B1: Receive poller inverted-connect fix + mutation witness.
    {
        MockI3cUartTransport mock;
        mock.devices.push_back(R8UsbSerialDevice("/dev/ttyACM0", "0483", "5740"));
        R8I3cUartSession sess(mock);
        assert(sess.openMatchingStm32().error == 0);
        const R8I3cFrame64 incoming = makeArbRx(0x13u);
        mock.pushRxFrame(incoming);

        // Safe: connected -> reads UART and enqueues frame!
        R8I3cReceivePoller safePoller(R84S10Mode::SafeHardwareWrite, 2500u);
        R8I3cFrameQueue q;
        const R8I3cPollStepResult r1 = safePoller.pollStep(sess, q);
        assert(r1.error == 0 && r1.readAttempted && r1.frameProduced && !r1.backedOff);
        assert(!r1.legacyInvertedConnectSpinWitnessed);
        assert(q.size() == 1u);

        // FaithfulElfReplay witness: connected -> skips UART read and spins!
        mock.pushRxFrame(incoming);
        R8I3cReceivePoller buggyPoller(R84S10Mode::FaithfulElfReplay, 2500u);
        const R8I3cPollStepResult rBug = buggyPoller.pollStep(sess, q);
        assert(rBug.legacyInvertedConnectSpinWitnessed);
        assert(!rBug.readAttempted && !rBug.frameProduced && !rBug.backedOff);

        // Safe when disconnected: does NOT read UART, backs off via virtual R8Clock!
        sess.close();
        const unsigned recvBefore = mock.receiveCalls;
        const std::uint64_t tBefore = mock.testClock.nowUs();
        const R8I3cPollStepResult rDisc = safePoller.pollStep(sess, q);
        assert(rDisc.error == 0 && !rDisc.readAttempted && rDisc.backedOff);
        assert(mock.receiveCalls == recvBefore);
        assert(mock.testClock.nowUs() == tBefore + 2500u);
    }

    // 5. S10-B9: Bounded instance-owned 512-slot queue (no global state, no pointer leaks).
    {
        R8I3cFrameQueue q1(512u);
        R8I3cFrameQueue q2(512u);
        for (std::uint32_t i = 0u; i < 650u; ++i) {
            R8I3cFrame64 f = makeArbRx(0x11u);
            f[11] = static_cast<std::uint8_t>(i & 0xFFu);
            f[12] = static_cast<std::uint8_t>((i >> 8u) & 0xFFu);
            q1.push(f);
        }
        assert(q1.size() == 512u);
        assert(q1.totalPushed() == 650u);
        assert(q1.droppedOldestCount() == 138u);
        assert(q2.size() == 0u); // Instance-owned, zero shared global ring!

        R8I3cFrame64 first;
        assert(q1.pop(first));
        const std::uint32_t firstSeq =
            static_cast<std::uint32_t>(first[11]) | (static_cast<std::uint32_t>(first[12]) << 8u);
        assert(firstSeq == 138u);
    }

    recordPass("testCodecFramingReassemblyQueueAndS10B1B2B6B9");
}

// ---------------------------------------------------------------------------
// Test 4: Error Decoder & ENTDAA Descriptor (S10-B7)
// ---------------------------------------------------------------------------
void testErrorDecoderEntdaaAndS10B7() {
    // S10-B7a: Bit 4 (0x10) fires ONLY 1 clean error in SafeHardwareWrite, vs 11 in Faithful!
    const R8I3cErrorDecodeResult safe10 = decodeI3cErrorMask(0x000010u, R84S10Mode::SafeHardwareWrite);
    assert(safe10.messages.size() == 1u);
    assert(safe10.messages[0] == "Ill Format CCC");
    assert(!safe10.legacyMultiBitFanoutWitnessed);
    assert(!safe10.legacyNonNulBleedWitnessed);

    const R8I3cErrorDecodeResult legacy10 = decodeI3cErrorMask(0x000010u, R84S10Mode::FaithfulElfReplay);
    assert(legacy10.messages.size() == 11u);
    assert(legacy10.legacyMultiBitFanoutWitnessed);

    // S10-B7b: 0x200000 ("I3C Not Allowed") has zero "Target Address Hex" bleed in Safe mode.
    const R8I3cErrorDecodeResult safeNotAllowed =
        decodeI3cErrorMask(0x200000u, R84S10Mode::SafeHardwareWrite);
    assert(safeNotAllowed.messages.size() == 1u);
    assert(safeNotAllowed.messages[0] == "I3C Not Allowed");
    assert(safeNotAllowed.combinedLog.find("Target Address Hex") == std::string::npos);

    const R8I3cErrorDecodeResult legacyNotAllowed =
        decodeI3cErrorMask(0x200000u, R84S10Mode::FaithfulElfReplay);
    assert(legacyNotAllowed.legacyNonNulBleedWitnessed);
    assert(legacyNotAllowed.combinedLog.find("Target Address Hex") != std::string::npos);

    // S10-B7c: Combined low-5-bit protocol code (0x1A) + high bit flags (0x100 | 0x20000).
    const R8I3cErrorDecodeResult combo =
        decodeI3cErrorMask(0x00001Au | 0x000100u | 0x020000u, R84S10Mode::SafeHardwareWrite);
    assert(combo.messages.size() == 3u);
    assert(combo.messages[0] == "TIMEOUT");
    assert(combo.messages[1] == "Par Error when Write");
    assert(combo.messages[2] == "Addr Nack");

    // S10-B7d: ENTDAA descriptor 0x1e clean header vs "ENTDAA Slave BCRv_clamp2" witness.
    R8I3cFrame64 entdaa = makeArbRx(0x1Eu);
    entdaa[11] = 1u; // maxDataSpeedLimit
    entdaa[12] = 1u; // ibiReqCapable
    entdaa[13] = 1u; // ibiPayload
    entdaa[14] = 0u; // offlineCapable
    entdaa[15] = 0u; // virtualTargetSupport
    entdaa[16] = 1u; // advancedCapabilities
    entdaa[17] = 2u; // deviceRole
    entdaa[19] = 0x13u; // DCR LE u32
    entdaa[23] = 0x04u; entdaa[24] = 0x01u; // MIPIMID 0x0104
    entdaa[25] = 0x00u; // IDTSEL
    entdaa[26] = 0x34u; entdaa[27] = 0x12u; // PartID 0x1234
    entdaa[28] = 0x05u; // MIPIID

    const R8I3cEntdaaDescriptor cleanDesc = decodeEntdaaDescriptor(entdaa, R84S10Mode::SafeHardwareWrite);
    assert(cleanDesc.maxDataSpeedLimit == 1u && cleanDesc.deviceRole == 2u);
    assert(cleanDesc.dcr == 0x13u && cleanDesc.mipiMid == 0x0104u && cleanDesc.partId == 0x1234u);
    assert(cleanDesc.mipiId == 0x05u);
    assert(!cleanDesc.legacyVClamp2BleedWitnessed);
    assert(cleanDesc.formattedLog.find("v_clamp2") == std::string::npos);
    assert(cleanDesc.formattedLog.find("ENTDAA Slave BCR MaxDataSpeedLimit 1,") == 0u);

    const R8I3cEntdaaDescriptor bleedDesc = decodeEntdaaDescriptor(entdaa, R84S10Mode::FaithfulElfReplay);
    assert(bleedDesc.legacyVClamp2BleedWitnessed);
    assert(bleedDesc.formattedLog.find("ENTDAA Slave BCRv_clamp2 ") == 0u);

    recordPass("testErrorDecoderEntdaaAndS10B7");
}

// ---------------------------------------------------------------------------
// Test 5: 9-Class Wizard FSM, 0x98-Byte Selection Kit & S10-B8 Fix
// ---------------------------------------------------------------------------
void testWizardFsmSelectionKitAndS10B8() {
    // 1. Exact MainWindow defaults & 0x98-byte serialization round-trip.
    R8I3cSelectionKit def = R8I3cSelectionKit::makeMainWindowDefaults();
    const std::array<std::uint8_t, R8I3cSelectionKit::kRawStructBytes> rawDef = def.serializeTo0x98();
    assert(rawDef[0x00u] == 0x00u);
    assert(rawDef[0x01u] == 0x01u);
    assert(rawDef[0x02u] == 0x01u);
    assert(rawDef[0x34u] == 0x13u);
    assert(rawDef[0x38u] == 0xFCu);
    assert(rawDef[0x3Au] == 0x40u && rawDef[0x3Bu] == 0x00u);
    assert(rawDef[0x3Cu] == 0x40u && rawDef[0x3Du] == 0x00u);
    assert(rawDef[0x3Eu] == 0x40u);
    assert(rawDef[0x40u] == 0x02u);
    assert(rawDef[0x44u] == 0x01u);
    assert(rawDef[0x46u] == 0x01u);
    assert(rawDef[0x48u] == 0x0Du);
    assert(rawDef[0x4Du] == 1u && rawDef[0x4Eu] == 1u && rawDef[0x4Fu] == 1u);
    assert(rawDef[0x74u] == 0x76u);
    // D13-BUG-1 regression: slaveTimingDword (0x0a) sits at +0x80 (4-byte aligned), +0x7f is 0x00 padding!
    assert(rawDef[0x7Bu] == 0x38u && rawDef[0x7Cu] == 0x02u);
    assert(rawDef[0x7Fu] == 0x00u);
    assert(rawDef[0x80u] == 0x0Au && rawDef[0x81u] == 0x00u &&
           rawDef[0x82u] == 0x00u && rawDef[0x83u] == 0x00u);
    assert(rawDef[0x94u] == 0x00u && rawDef[0x95u] == 0x10u);

    // Mutate rich fields and verify full 0x98 round-trip.
    R8I3cSelectionKit custom = def;
    custom.spikeFilter = 1u;
    custom.staticAddrStartShl1 = 1u; // bit 0 preserved!
    custom.staticAddrEndShl1 = 1u;
    custom.setStaticAddrRange(0x10u, 0x6Fu);
    assert(custom.staticAddrStartShl1 == 0x21u);
    assert(custom.staticAddrEndShl1 == 0xDFu);
    custom.setHotJoinPolicy(2u);
    custom.setReqMasterPolicy(1u);
    custom.setIbiPolicy(4u);
    custom.masterBcr = 0x67u;
    custom.setVersion(true, 1u);
    custom.setSlaveStaticAddr(0x52u);
    custom.setSlaveIntOscMhz(24.0);
    custom.setSlaveInaccuracyPct(0.4);
    custom.setSlaveMaxWrLen(128u);
    custom.setSlaveMaxRdLen(256u);
    custom.setSlaveMaxTurnaroundUs(1000u);
    custom.pidMfgId = 0x0104u;
    custom.pidRandom = true;
    custom.pidPartId = 0x1234u;
    custom.pidInstanceId = 0x0Bu;
    custom.pidDescriptor = 0x0ABCu;
    custom.slaveTimingDword = 0x12345678u;
    custom.impersonateEn = 1u;
    custom.impersonateDynAddr = 0x24u;

    const std::array<std::uint8_t, 0x98u> rawCustom = custom.serializeTo0x98();
    assert(rawCustom[0x0Bu] == 0x67u && rawCustom[0x30u] == 0x67u); // Mirrored BCR!
    // D13-BUG-1 regression: +0x7f padding, +0x80..+0x83 slaveTimingDword,
    // validatePage mirrors [+0x90..+0x93] -> [+0x88..+0x8b] and kit[0x00] -> kit[0x8e], kit[0x6b].
    assert(rawCustom[0x7Fu] == 0x00u);
    assert(rawCustom[0x80u] == 0x78u && rawCustom[0x81u] == 0x56u &&
           rawCustom[0x82u] == 0x34u && rawCustom[0x83u] == 0x12u);
    assert(std::memcmp(&rawCustom[0x88u], &rawCustom[0x90u], 4u) == 0);
    assert(rawCustom[0x8Eu] == 0x01u && rawCustom[0x6Bu] == 0x01u);
    const R8I3cSelectionKit rt = R8I3cSelectionKit::deserializeFrom0x98(rawCustom);
    assert(rt.spikeFilter == 1u);
    assert(rt.slaveTimingDword == 0x12345678u);
    assert(rt.slaveConfigBlock[0x1Bu] == 0x01u);
    assert(rt.serializeTo0x98() == rawCustom);
    assert(rt.staticAddrStart7() == 0x10u && rt.staticAddrEnd7() == 0x6Fu);
    assert(rt.hotJoinPolicy() == 2u && rt.reqMasterPolicy() == 1u && rt.ibiPolicy() == 4u);
    assert(rt.masterBcr == 0x67u);
    assert(rt.editorialRevGe11() && rt.minorVersion() == 1u);
    assert(rt.slaveConfigBlock[0x10u] == 48u && rt.slaveConfigBlock[0x11u] == 4u);
    assert(rt.pidMfgId == 0x0104u && rt.pidRandom && rt.pidPartId == 0x1234u);
    assert(rt.pidInstanceId == 0x0Bu && rt.pidDescriptor == 0x0ABCu);
    assert(rt.impersonateEn == 1u && rt.impersonateDynAddr == 0x24u);

    // 2. Full Wizard -> Master (0 -> 1 -> 2 -> 5 -> Finished).
    {
        R8I3cWizardSession w(R8I3cWizardKind::Full);
        assert(w.currentPage() == R8I3cWizardPageId::SlaveOrMaster);
        w.chooseRole(true);
        assert(w.advance() == R8I3cWizardPageId::MasterConfig);
        assert(w.advance() == R8I3cWizardPageId::MasterInit);
        assert(w.advance() == R8I3cWizardPageId::ConclusionEnd);
        assert(w.advance() == R8I3cWizardPageId::Finished);
        assert(w.isFinished() && w.finishCode() == 1);
        assert(w.launchTarget() == R8I3cLaunchTarget::LaunchMaster);
        assert(w.visitedPages().size() == 4u);
    }

    // 3. Full Wizard -> Slave (0 -> 3 -> 4 -> 5 -> Finished).
    {
        R8I3cWizardSession w(R8I3cWizardKind::Full);
        w.chooseRole(false);
        assert(w.advance() == R8I3cWizardPageId::SlaveConfig);
        assert(w.advance() == R8I3cWizardPageId::SlaveImitate);
        assert(w.advance() == R8I3cWizardPageId::ConclusionEnd);
        assert(w.advance() == R8I3cWizardPageId::Finished);
        assert(w.launchTarget() == R8I3cLaunchTarget::LaunchSlave);
    }

    // 4. MasterOnly (1 -> 2 -> 5) & SlaveOnly (3 -> 4 -> 5) & Cancel (res=0 -> None).
    {
        R8I3cSelectionKit slaveInit;
        slaveInit.isMaster = 0u;
        R8I3cWizardSession wm(R8I3cWizardKind::MasterOnly, slaveInit);
        assert(wm.kit().isMaster == 1u); // Forced!
        assert(wm.currentPage() == R8I3cWizardPageId::MasterConfig);
        assert(wm.advance() == R8I3cWizardPageId::MasterInit);
        assert(wm.advance() == R8I3cWizardPageId::ConclusionEnd);
        assert(wm.advance() == R8I3cWizardPageId::Finished);
        assert(wm.launchTarget() == R8I3cLaunchTarget::LaunchMaster);

        R8I3cWizardSession ws(R8I3cWizardKind::SlaveOnly);
        assert(ws.kit().isMaster == 0u); // Forced!
        assert(ws.currentPage() == R8I3cWizardPageId::SlaveConfig);
        ws.cancel();
        assert(ws.isFinished() && ws.finishCode() == 0);
        assert(ws.launchTarget() == R8I3cLaunchTarget::None);
    }

    // 5. S10-B8: master_relinquish RAII SlaveOnly wizard shown, connected & routed!
    {
        MockI3cUartTransport mock;
        mock.devices.push_back(R8UsbSerialDevice("/dev/ttyACM0", "0483", "5740"));
        R8I3cUartSession sess(mock);
        assert(sess.openMatchingStm32().error == 0);
        R8I3cMasterController master(sess);

        bool switchedToSlave = false;
        std::uint8_t receivedIsMaster = 99u;
        R8I3cWizardSession *wiz = master.requestRoleRelinquish(
            [&](const R8I3cSelectionKit &k) {
                switchedToSlave = true;
                receivedIsMaster = k.isMaster;
            });
        assert(wiz != nullptr);
        assert(wiz->isShown());
        assert(wiz->kind() == R8I3cWizardKind::SlaveOnly);
        assert(wiz->currentPage() == R8I3cWizardPageId::SlaveConfig);
        assert(wiz->advance() == R8I3cWizardPageId::SlaveImitate);
        assert(wiz->advance() == R8I3cWizardPageId::ConclusionEnd);
        assert(wiz->advance() == R8I3cWizardPageId::Finished);
        assert(switchedToSlave && receivedIsMaster == 0u);
        master.dismissRelinquishWizard();
        assert(master.activeRelinquishWizard() == nullptr);
    }

    recordPass("testWizardFsmSelectionKitAndS10B8");
}

// ---------------------------------------------------------------------------
// Test 6: Master Engine, All Opcodes, 34-Step Bus Init, Timer & S10-B3/B4
// ---------------------------------------------------------------------------
void testMasterProtocolBusInitTimerAndS10B3B4() {
    MockI3cUartTransport mock;
    mock.devices.push_back(R8UsbSerialDevice("/dev/ttyACM0", "0483", "5740"));
    R8I3cUartSession sess(mock);
    assert(sess.openMatchingStm32().error == 0);

    R8I3cMasterController master(sess);
    master.setAckWaitBudget(10000u, 1000u);

    // 1. Simple opcodes: 0x24, 0x1f, 0x31/0x32, 0x17, 0x08 (SETAASA).
    assert(master.configureComport() == 0);
    assert(mock.sentFrames.back()[4] == 0x24u);
    // D13-BUG-2 regression: updateBus() MUST write 0x00 to payload[9] (frame[20]) even when spikeFilter == 1!
    {
        R8I3cSelectionKit sfKit = R8I3cSelectionKit::makeMainWindowDefaults();
        sfKit.spikeFilter = 1u;
        R8I3cMasterController sfMaster(sess, sfKit);
        assert(sfMaster.kit().spikeFilter == 1u);
        assert(sfMaster.updateBus() == 0);
        assert(mock.sentFrames.back()[4] == 0x1Fu && mock.sentFrames.back()[5] == 12u);
        assert(mock.sentFrames.back()[20] == 0x00u);
    }
    assert(master.initialize() == 0);
    assert(mock.sentFrames.back()[4] == 0x1Fu && mock.sentFrames.back()[5] == 12u);
    assert(mock.sentFrames.back()[20] == 0x00u);
    assert(master.forceMode(true) == 0);
    assert(mock.sentFrames.back()[4] == 0x31u);
    assert(master.forceMode(false) == 0);
    assert(mock.sentFrames.back()[4] == 0x32u);
    assert(master.setAasa() == 0);
    assert(mock.sentFrames.back()[4] == 0x08u && mock.sentFrames.back()[8] == 0x29u);

    // 2. getBusChar (0x20) & updateStatus (0x21) unpack.
    {
        std::vector<std::uint8_t> busPayload = {
            0x00u, 0x00u, 0x10u, 0xEFu, // [11..14]: staticStart=0x10, staticEnd=0xEF
            0x00u, 0x00u, 0x5Au, 0x66u, // [15..18]: policy=0x5A (hj=2, mr=2, ibi=5), bcr=0x66
            0x13u                       // [19]: dcr=0x13
        };
        mock.pushRxFrame(makeArbRx(0x20u, 0u, 9u, 0u, busPayload));
        R8I3cMasterBusCharacteristics bc;
        assert(master.getBusChar(&bc) == 0);
        assert(bc.staticAddrStart == 0x10u && bc.staticAddrEnd == 0xEFu);
        assert(bc.hjPolicy == 2u && bc.reqMasterPolicy == 2u && bc.ibiPolicy == 5u);
        assert(bc.bcr == 0x66u && bc.dcr == 0x13u);

        // Status with dynCount = 20 (>16 clamped to 16) and staticCount = 2.
        std::vector<std::uint8_t> stPayload = {
            0x07u, 0x34u, 0x12u, 0x00u, 0x05u, 0x02u, 0x14u, 0x00u
        };
        mock.pushRxFrame(makeArbRx(0x21u, 0u, 8u, 0u, stPayload));
        R8I3cMasterStatus st;
        assert(master.updateStatus(&st) == 0);
        assert(st.txComplete && st.ack && st.rxReady && !st.errorFlag);
        assert(st.statusWord == 0x1234u && st.busState == 0x05u);
        assert(st.staticSlaveCount == 2u && st.dynamicSlaveCount == 16u);
        assert(st.dynamicAddresses.size() == 16u);
        assert(st.dynamicAddresses[0] == 0x10u && st.dynamicAddresses[1] == 0x12u);
        assert(st.dynamicAddresses[15] == 0x2Eu);
    }

    // 3. startTransaction opcodes 0x01..0x04, 0x08..0x10, 0x19, 0x22 + wrLen > 32 clamp.
    {
        R8I3cTransactionRequest r;
        r.startTxMode = 9u; r.addr7 = 0x10u; r.wrLen = 3u; r.rdLen = 2u; r.wrPayload = {0x95u, 0x91u, 0x5Au};
        assert(master.startTransaction(r).sentOpcode == 0x01u);
        r.rdLen = 0u;
        assert(master.startTransaction(r).sentOpcode == 0x02u);

        r.startTxMode = 3u; r.addr7 = 0x10u; r.wrLen = 1u; r.rdLen = 2u; r.wrPayload = {0x90u};
        assert(master.startTransaction(r).sentOpcode == 0x03u);
        r.rdLen = 0u;
        assert(master.startTransaction(r).sentOpcode == 0x04u);
        r.addr7 = 0x7Eu;
        assert(master.startTransaction(r).sentOpcode == 0x08u);

        r.startTxMode = 11u; r.isI2c = false; r.addr7 = 0x10u; r.wrLen = 40u; r.rdLen = 1u;
        r.wrPayload.assign(40u, 0x77u);
        const R8I3cTransactionResult clamped = master.startTransaction(r);
        assert(clamped.sentOpcode == 0x09u && clamped.txFrame[5] == 32u); // Clamped to 32!
        r.rdLen = 0u;
        assert(master.startTransaction(r).sentOpcode == 0x0Au);

        r.startTxMode = 0u; r.isI2c = false; r.rdLen = 1u;
        assert(master.startTransaction(r).sentOpcode == 0x0Bu);
        r.rdLen = 0u;
        assert(master.startTransaction(r).sentOpcode == 0x0Cu);

        r.startTxMode = 11u; r.isI2c = true; r.rdLen = 1u;
        assert(master.startTransaction(r).sentOpcode == 0x0Du);
        r.rdLen = 0u;
        assert(master.startTransaction(r).sentOpcode == 0x0Eu);

        r.startTxMode = 0u; r.isI2c = true; r.rdLen = 1u;
        assert(master.startTransaction(r).sentOpcode == 0x0Fu);
        r.rdLen = 0u;
        assert(master.startTransaction(r).sentOpcode == 0x10u);

        r.startTxMode = 7u; r.addr7 = 0x10u; r.wrLen = 1u; r.rdLen = 1u; r.wrPayload = {0x8Eu};
        assert(master.startTransaction(r).sentOpcode == 0x03u);
        r.rdLen = 0u;
        assert(master.startTransaction(r).sentOpcode == 0x04u);

        r.startTxMode = 2u;
        assert(master.startTransaction(r).sentOpcode == 0x19u);
        r.startTxMode = 10u;
        assert(master.startTransaction(r).sentOpcode == 0x22u);
        r.startTxMode = 99u;
        assert(master.startTransaction(r).error == -EINVAL);
    }

    // 4. SMBus I2C/I3C Byte/Word/Block Read/Write + i3cScan (0x1b) + range checks.
    {
        assert(master.i2cSmbWriteByte(0xA0u, 0x05u, 0x3Cu) == 0);
        assert(mock.sentFrames.back()[4] == 0x10u && mock.sentFrames.back()[11] == 0x05u && mock.sentFrames.back()[12] == 0x3Cu);
        mock.pushRxFrame(makeArbRx(0x0Fu, 0u, 1u, 0xA0u, {0x42u}));
        std::uint8_t byteOut = 0u;
        assert(master.i2cSmbReadByte(0xA0u, 0x05u, byteOut) == 0 && byteOut == 0x42u);

        assert(master.i2cSmbWriteWord(0xA0u, 0x06u, 0xBEEFu) == 0);
        assert(mock.sentFrames.back()[4] == 0x10u && mock.sentFrames.back()[12] == 0xEFu && mock.sentFrames.back()[13] == 0xBEu);
        mock.pushRxFrame(makeArbRx(0x0Fu, 0u, 2u, 0xA0u, {0x78u, 0x56u}));
        std::uint16_t wordOut = 0u;
        assert(master.i2cSmbReadWord(0xA0u, 0x05u, wordOut) == 0 && wordOut == 0x5678u);

        assert(master.i2cSmbWriteBlock(0xA0u, 0x08u, {0x10u, 0x20u}) == 0);
        assert(mock.sentFrames.back()[4] == 0x10u && mock.sentFrames.back()[5] == 3u);
        mock.pushRxFrame(makeArbRx(0x0Fu, 0u, 2u, 0xA0u, {0x99u, 0x88u}));
        std::vector<std::uint8_t> i2cBlk;
        assert(master.i2cSmbReadBlock(0xA0u, 0x08u, 2u, i2cBlk) == 0 && i2cBlk.size() == 2u && i2cBlk[1] == 0x88u);

        assert(master.i3cSmbWriteByte(0x20u, 0x01u, 0x7Fu) == 0 && mock.sentFrames.back()[4] == 0x0Au);
        mock.pushRxFrame(makeArbRx(0x09u, 0u, 1u, 0x20u, {0x55u}));
        assert(master.i3cSmbReadByte(0x20u, 0x01u, byteOut) == 0 && byteOut == 0x55u);

        assert(master.i3cSmbWriteWord(0x20u, 0x02u, 0x1234u) == 0 && mock.sentFrames.back()[4] == 0x0Au);
        mock.pushRxFrame(makeArbRx(0x09u, 0u, 2u, 0x20u, {0xCDu, 0xABu}));
        assert(master.i3cSmbReadWord(0x20u, 0x02u, wordOut) == 0 && wordOut == 0xABCDu);

        assert(master.i3cSmbWriteBlock(0x20u, 0x10u, {0xAAu, 0xBBu, 0xCCu}) == 0);
        assert(mock.sentFrames.back()[4] == 0x0Au && mock.sentFrames.back()[5] == 4u);
        mock.pushRxFrame(makeArbRx(0x09u, 0u, 3u, 0x20u, {0x11u, 0x22u, 0x33u}));
        std::vector<std::uint8_t> blk;
        assert(master.i3cSmbReadBlock(0x20u, 0x10u, 3u, blk) == 0);
        assert(blk.size() == 3u && blk[0] == 0x11u && blk[2] == 0x33u);

        // Bounds rejection (-ERANGE).
        assert(master.i2cSmbWriteBlock(0xA0u, 0u, std::vector<std::uint8_t>(32u, 0u)) == -ERANGE);
        assert(master.i3cSmbReadBlock(0x20u, 0u, 33u, blk) == -ERANGE);

        // i3cScan (0x1b).
        mock.pushRxFrame(makeArbRx(0x1Bu, 2u, 0u, 0u, {0x10u, 0x12u}));
        std::vector<std::uint8_t> scanned;
        assert(master.i3cScan(scanned) == 0 && scanned.size() == 2u && scanned[0] == 0x10u && scanned[1] == 0x12u);
    }

    // 5. S10-B4: HDR-DDR fix (SafeHardwareWrite) vs no-op + off-by-1 witness (FaithfulElfReplay).
    {
        const std::vector<std::uint16_t> wrWords = {0x1234u, 0xABCDu};
        const R8I3cTransactionResult wrRes = master.hdrDdrWrite(0x20u, 0x07u, wrWords);
        assert(wrRes.error == 0 && wrRes.frameSent && wrRes.sentOpcode == 0x06u);
        assert(wrRes.txFrame[5] == 5u && wrRes.txFrame[11] == 0x07u);
        assert(wrRes.txFrame[12] == 0x12u && wrRes.txFrame[13] == 0x34u);
        assert(wrRes.txFrame[14] == 0xABu && wrRes.txFrame[15] == 0xCDu);

        mock.pushRxFrame(makeArbRx(0x05u, 0u, 4u, 0x20u, {0x12u, 0x34u, 0xABu, 0xCDu}));
        std::vector<std::uint16_t> rdWords;
        const R8I3cTransactionResult rdRes = master.hdrDdrRead(0x20u, 0x07u, 2u, rdWords);
        assert(rdRes.error == 0 && rdRes.frameSent && rdRes.sentOpcode == 0x05u);
        assert(rdRes.txFrame[11] == 0x87u); // cmd | 0x80
        assert(rdWords.size() == 2u && rdWords[0] == 0x1234u && rdWords[1] == 0xABCDu);

        // FaithfulElfReplay witness: mode 8 sends NO frame AND shifts read by +1 byte!
        R8I3cMasterController buggyMaster(sess, R8I3cSelectionKit::makeMainWindowDefaults(),
                                          R84S10Mode::FaithfulElfReplay);
        const unsigned sentBefore = mock.sendCalls;
        buggyMaster.rxQueue().push(makeArbRx(0x05u, 0u, 5u, 0x20u, {0x12u, 0x34u, 0xABu, 0xCDu, 0xEFu}));
        std::vector<std::uint16_t> shiftedWords;
        const R8I3cTransactionResult bugRes = buggyMaster.hdrDdrRead(0x20u, 0x07u, 2u, shiftedWords);
        assert(bugRes.legacyHdrDdrNoOpWitnessed && bugRes.legacyHdrDdrOffByOneWitnessed);
        assert(!bugRes.frameSent && mock.sendCalls == sentBefore);
        assert(shiftedWords.size() == 2u && shiftedWords[0] == 0x34ABu && shiftedWords[1] == 0xCDEFu);
    }

    // 6. S10-B3: Bounded ACK timeout (-ETIMEDOUT) and clock cancel (-ECANCELED).
    {
        const std::uint64_t t0 = mock.testClock.nowUs();
        assert(master.updateStatus() == -ETIMEDOUT);
        assert(mock.testClock.nowUs() >= t0 + 10000u);

        mock.testClock.delayCalls = 0u;
        mock.testClock.cancelAfterCalls = 3u;
        assert(master.getBusChar() == -ECANCELED);
        mock.testClock.cancelAfterCalls = 0u;
    }

    // 7. Full 34-Step Bus Init (performBusInit34) with scripted auto-responder!
    {
        mock.autoResponder = [](const R8I3cFrame64 &tx, R8I3cFrame64 &rx) -> bool {
            const std::uint8_t op = tx[4];
            if (op == 0x21u) { // update_status -> 2 dynamic slaves (0x10, 0x12)
                rx = makeArbRx(0x21u, 0u, 8u, 0u, {0x07u, 0, 0, 0, 1u, 1u, 2u, 0});
                return true;
            }
            if (op == 0x1Cu) { // static scan -> 1 static slave 0x50
                rx = makeArbRx(0x1Cu, 1u, 0u, 0u, {0x50u});
                return true;
            }
            if (op == 0x18u) { // ENTDAA -> 2 dynamic slaves
                rx = makeArbRx(0x18u, 0u, 2u, 0u);
                return true;
            }
            return false;
        };
        const R8I3cBusInitResult bi = master.performBusInit34();
        mock.autoResponder = nullptr;
        assert(bi.error == 0);
        assert(bi.stepsCompleted == 34u);
        assert(bi.executedSteps.size() == 34u);
        assert(bi.executedSteps[0] == "reset_num_static_slavenum");
        assert(bi.executedSteps[5] == "businit2");
        assert(bi.executedSteps[25] == "GETXTIME_pre_sync");
        assert(bi.executedSteps[32] == "GETXTIME_post_sync");
        assert(bi.executedSteps[33] == "set_buscon");
    }

    // 8. 500 ms Monitor Timer & 7th-Tick update_hj_role_ibi + Async Event Handling.
    {
        master.setEventFlags(true, true, true);
        master.setDynamicSlaveAddresses({0x10u, 0x12u});
        mock.pushRxFrame(makeArbRx(0x11u, 0u, 2u, 0x10u, {0xAAu, 0xBBu}));
        const R8I3cMasterEventSummary s1 = master.monitorTick(); // tick 1
        assert(s1.lastIbiAddr == 0x10u && s1.lastIbiPayload.size() == 2u);
        assert(master.hjRoleIbiUpdateCount() == 0u);

        for (unsigned t = 2u; t <= 6u; ++t) {
            (void)master.monitorTick();
            assert(master.hjRoleIbiUpdateCount() == 0u);
        }
        const unsigned sendsBefore7 = mock.sendCalls;
        (void)master.monitorTick(); // tick 7 -> fires update_hj_role_ibi!
        assert(master.hjRoleIbiUpdateCount() == 1u);
        // 1 HJ (0x13) + 2 IBI (0x11) + 2 MR (0x15) = 5 frames!
        assert(mock.sendCalls - sendsBefore7 == 5u);
        assert(mock.sentFrames[sendsBefore7][4] == 0x13u);
        assert(mock.sentFrames[sendsBefore7 + 1u][4] == 0x11u);
        assert(mock.sentFrames[sendsBefore7 + 3u][4] == 0x15u);

        // Async 0x23 role handover + 0x13 HotJoin + 0x18 ENTDAA + 0x1d error + "mes".
        master.rxQueue().push(makeArbRx(0x13u));
        master.rxQueue().push(makeArbRx(0x18u, 0u, 3u));
        master.rxQueue().push(makeArbRx(0x23u, 0u, 0u, 0x12u));
        master.rxQueue().push(makeArbRx(0x1Du, 0u, 4u, 0u, {0x10u, 0x00u, 0x00u, 0x00u}));
        master.rxQueue().push(makeMesRx("dbg ok"));
        const R8I3cMasterEventSummary ev = master.clearPending();
        assert(ev.rebuildSlaveTabsRequested);
        assert(ev.roleSwitchToSlaveRequested && ev.handoverTargetAddr == 0x12u);
        assert(ev.errors.size() == 1u && ev.errors[0].messages.size() == 1u);
        assert(ev.errors[0].messages[0] == "Ill Format CCC");
    }

    recordPass("testMasterProtocolBusInitTimerAndS10B3B4");
}

// ---------------------------------------------------------------------------
// Test 7: Slave Engine, 21 Status Fields, 256-B TX/RX, Events & S10-B5
// ---------------------------------------------------------------------------
void testSlaveProtocolEventsAndS10B5() {
    MockI3cUartTransport mock;
    mock.devices.push_back(R8UsbSerialDevice("/dev/ttyACM0", "0483", "5740"));
    R8I3cUartSession sess(mock);
    assert(sess.openMatchingStm32().error == 0);

    R8I3cSlaveController slave(sess);
    slave.setAckWaitBudget(10000u, 1000u);

    // 1. configureComport (0x23) & initialize/updateConfig (0x26).
    assert(slave.configureComport() == 0);
    assert(mock.sentFrames.back()[4] == 0x23u);
    std::array<std::uint8_t, 32> cfg;
    cfg.fill(0xA5u);
    assert(slave.updateConfig(cfg) == 0);
    assert(mock.sentFrames.back()[4] == 0x26u && mock.sentFrames.back()[11] == 0xA5u);

    // 2. updateSlaveStatus (0x28): verify ALL 21 unpacked fields!
    {
        // b0 = 0b11011111 = 0xDF (inWr=1,inRd=1,rdDone=1,wrRdy=1,roleChg=1,i3c=1,addrAsg=1)
        // b1 = 0b00011111 = 0x1F (tbit=1,par=1,ddrPar=1,ddrFatal=1,ddrCrc=1)
        // b2 = 0x2A (currentOffset), b3 = 0x14 (newAssignedAddress)
        // w1: bytesSent=0x0123, bytesWrittenTo=0x0456
        // w2: totalSlaves=5, currentOdr=9, maxWrLenOut=0x0080
        // w3: maxRdLenOut=0x0100, ibiLenOut=0x20
        const std::vector<std::uint8_t> st16 = {
            0xDFu, 0x1Fu, 0x2Au, 0x14u,
            0x23u, 0x01u, 0x56u, 0x04u,
            0x05u, 0x09u, 0x80u, 0x00u,
            0x00u, 0x01u, 0x20u, 0x00u
        };
        mock.pushRxFrame(makeArbRx(0x28u, 0u, 16u, 0u, st16));
        R8I3cSlaveStatus st;
        assert(slave.updateSlaveStatus(&st) == 0);
        assert(st.slaveInWrite && st.slaveInRead && st.slaveReadDone && st.slaveWriteReady);
        assert(st.roleChanged && st.i3cMode && st.addressAssigned);
        assert(st.slaveTBitError && st.parError && st.ddrParError && st.ddrFatalError && st.ddrCrcError);
        assert(st.currentOffset == 0x2Au && st.newAssignedAddress == 0x14u);
        assert(st.bytesSent == 0x0123u && st.bytesWrittenTo == 0x0456u);
        assert(st.totalSlaves == 5u && st.currentOutputDataRate == 9u && st.maxWrLenOut == 0x0080u);
        assert(st.maxRdLenOut == 0x0100u && st.ibiLenOut == 0x20u);
    }

    // 3. S10-B5: setTxBuffer (0x29) payload copied to frame[11..] (Safe vs Faithful witness).
    {
        const std::uint8_t pat[4] = {0xDEu, 0xADu, 0xBEu, 0xEFu};
        const R8I3cSlaveTxResult txOk = slave.setTxBuffer(0x20u, pat, 4u);
        assert(txOk.error == 0 && !txOk.legacyTxPayloadMisdirectedWitnessed);
        assert(txOk.txFrame[4] == 0x29u && txOk.txFrame[5] == 4u && txOk.txFrame[7] == 0x20u);
        assert(txOk.txFrame[11] == 0xDEu && txOk.txFrame[12] == 0xADu &&
               txOk.txFrame[13] == 0xBEu && txOk.txFrame[14] == 0xEFu);

        // FaithfulElfReplay mutation witness: payload omitted from frame[11..]!
        R8I3cSlaveController buggySlave(sess, R8I3cSelectionKit::makeMainWindowDefaults(),
                                        R84S10Mode::FaithfulElfReplay);
        const R8I3cSlaveTxResult txBug = buggySlave.setTxBuffer(0x20u, pat, 4u);
        assert(txBug.error == 0 && txBug.legacyTxPayloadMisdirectedWitnessed);
        assert(txBug.txFrame[11] == 0u && txBug.txFrame[14] == 0u);

        // Full 256-byte TX write (8 x 32-byte chunks).
        std::array<std::uint8_t, 256> fullTx;
        for (std::size_t i = 0u; i < 256u; ++i) fullTx[i] = static_cast<std::uint8_t>(i);
        const std::size_t before = mock.sentFrames.size();
        assert(slave.writeFullTxBuffer256(fullTx) == 0);
        assert(mock.sentFrames.size() - before == 8u);
        assert(mock.sentFrames[before + 7u][7] == 224u);
        assert(mock.sentFrames[before + 7u][11] == 224u && mock.sentFrames[before + 7u][42] == 255u);
    }

    // 4. Full 256-byte RX read (0x2a, 8 x 32-byte chunks) + bounded timeout (S10-B3).
    {
        for (std::size_t off = 0u; off < 256u; off += 32u) {
            std::vector<std::uint8_t> chunk(32u);
            for (std::size_t j = 0u; j < 32u; ++j) {
                chunk[j] = static_cast<std::uint8_t>((off + j) ^ 0x5Au);
            }
            mock.pushRxFrame(makeArbRx(0x2Au, 0u, 32u, static_cast<std::uint8_t>(off), chunk));
        }
        std::array<std::uint8_t, 256> fullRx;
        assert(slave.readFullRxBuffer256(fullRx) == 0);
        assert(fullRx[0] == 0x5Au && fullRx[255] == static_cast<std::uint8_t>(255u ^ 0x5Au));

        // Missing ACK -> -ETIMEDOUT (S10-B3).
        std::uint8_t tmp[4];
        assert(slave.getRxBuffer(0u, 4u, tmp) == -ETIMEDOUT);
    }

    // 5. Slave HotJoin (0x2b), Request Mastership (0x2d) & split-chunk async events 0x2b..0x30.
    {
        assert(slave.doHotJoin(true) == 0 && mock.sentFrames.back()[4] == 0x2Bu);
        assert(slave.requestMastership() == 0 && mock.sentFrames.back()[4] == 0x2Du);

        // Push 0x2b split across 3 partial reads (exercises S10-B2 inside Slave!).
        mock.pushRxFrameSplit(makeArbRx(0x2Bu, 0u, 0u, 0x18u), {15u, 25u, 24u});
        assert(!slave.pollReceiveStep().frameProduced);
        assert(!slave.pollReceiveStep().frameProduced);
        assert(slave.pollReceiveStep().frameProduced);

        slave.rxQueue().push(makeArbRx(0x2Du));
        slave.rxQueue().push(makeArbRx(0x2Eu, 0u, 0u, 0x8Bu));
        slave.rxQueue().push(makeArbRx(0x2Fu, 0u, 12u, 0u));
        slave.rxQueue().push(makeArbRx(0x30u, 9u, 0u, 0u));
        const R8I3cSlaveEventSummary ev = slave.processPendingEvents();
        assert(ev.hotJoinAcked && ev.dynamicAddress == 0x18u);
        assert(ev.switchToMasterRequested);
        assert(ev.lastCommand == 0x8Bu);
        assert(ev.lastReceivedBytes == 12u && ev.refreshRxRequested);
        assert(ev.lastTransmittedBytes == 9u);

        // Switch-to-Master RAII MasterOnly wizard (1 -> 2 -> 5).
        bool switchedMaster = false;
        R8I3cWizardSession *mw = slave.beginSwitchToMasterWizard(
            [&](const R8I3cSelectionKit &k) { switchedMaster = (k.isMaster == 1u); });
        assert(mw != nullptr && mw->isShown());
        assert(mw->advance() == R8I3cWizardPageId::MasterInit);
        assert(mw->advance() == R8I3cWizardPageId::ConclusionEnd);
        assert(mw->advance() == R8I3cWizardPageId::Finished);
        assert(switchedMaster);
    }

    recordPass("testSlaveProtocolEventsAndS10B5");
}

// ---------------------------------------------------------------------------
// Test 8: SpreadSheet / SpreadSheetItem / SpreadSheetDelegate LE Hex Grid
// ---------------------------------------------------------------------------
void testSpreadSheetRegisterGrid() {
    // 1. 64-byte Master grid (4x16 / 4x8 / 4x4) + LE Byte/Word/Dword round-trip.
    R8I3cRegisterGrid g64(64u, R8I3cGridViewMode::Byte, "Wr Payload");
    assert(g64.rows() == 4u && g64.cols() == 16u && g64.colWidthChars() == 2u);
    assert(g64.columnPixelWidth(12) == 29);
    assert(g64.rowHeaders().size() == 4u && g64.colHeaders()[15] == "F");

    std::vector<std::uint8_t> init64(64u, 0u);
    init64[0] = 0x78u; init64[1] = 0x56u; init64[2] = 0x34u; init64[3] = 0x12u;
    init64[16] = 0xABu; // row 1 col 0
    init64[32] = 0xCDu; // row 2 col 0
    assert(g64.loadBytes(init64.data(), init64.size()) == 0);
    assert(g64.cellText(0u, 0u) == "78" && g64.cellText(0u, 3u) == "12");

    // Delegate completer skips row 0!
    const std::vector<std::string> comp = g64.delegateColumnCompletions(0u);
    assert(std::find(comp.begin(), comp.end(), "78") == comp.end());
    assert(std::find(comp.begin(), comp.end(), "AB") != comp.end());
    assert(std::find(comp.begin(), comp.end(), "CD") != comp.end());

    // Switch to Word (LE u16): 4x8, colW=4.
    assert(g64.setViewMode(R8I3cGridViewMode::Word) == 0);
    assert(g64.rows() == 4u && g64.cols() == 8u && g64.colWidthChars() == 4u);
    assert(g64.cellText(0u, 0u) == "5678" && g64.cellText(0u, 1u) == "1234");

    // Switch to Dword (LE u32): 4x4, colW=8.
    assert(g64.setViewMode(R8I3cGridViewMode::Dword) == 0);
    assert(g64.rows() == 4u && g64.cols() == 4u && g64.colWidthChars() == 8u);
    assert(g64.cellText(0u, 0u) == "12345678");

    // Edit Dword cell and verify LE byte layout!
    assert(g64.setCellText(0u, 0u, "0xdeadbeef") == 0);
    assert(g64.cellText(0u, 0u) == "DEADBEEF");
    assert(g64.setViewMode(R8I3cGridViewMode::Byte) == 0);
    assert(g64.cellText(0u, 0u) == "EF" && g64.cellText(0u, 1u) == "BE" &&
           g64.cellText(0u, 2u) == "AD" && g64.cellText(0u, 3u) == "DE");

    // Invalid hex / range rejection.
    assert(g64.setCellText(0u, 0u, "") == -EINVAL);
    assert(g64.setCellText(0u, 0u, "ZZ") == -EINVAL);
    assert(g64.setCellText(0u, 0u, "100") == -ERANGE);

    // SpreadSheetItem::data(role) exact metadata.
    assert(g64.itemData(0u, 0u, 0).valid && g64.itemData(0u, 0u, 0).text == "EF");
    assert(g64.itemData(0u, 0u, 2).valid && g64.itemData(0u, 0u, 2).text == "EF");
    assert(g64.itemData(0u, 0u, 4).valid && g64.itemData(0u, 0u, 4).text == "EF");
    assert(g64.itemData(0u, 0u, 7).valid && g64.itemData(0u, 0u, 7).alignmentFlags == 0x82);
    assert(g64.itemData(0u, 0u, 9).valid && g64.itemData(0u, 0u, 9).foregroundColorId == 9);
    assert(!g64.itemData(0u, 0u, 1).valid && !g64.itemData(0u, 0u, 8).valid);

    // 2. 256-byte Slave grid (16x16 / 16x8 / 16x4).
    R8I3cRegisterGrid g256(256u, R8I3cGridViewMode::Byte, "TX Buffer");
    assert(g256.rows() == 16u && g256.cols() == 16u);
    assert(g256.setViewMode(R8I3cGridViewMode::Word) == 0 && g256.rows() == 16u && g256.cols() == 8u);
    assert(g256.setViewMode(R8I3cGridViewMode::Dword) == 0 && g256.rows() == 16u && g256.cols() == 4u);

    recordPass("testSpreadSheetRegisterGrid");
}

// ---------------------------------------------------------------------------
// Test 9: PanelActionTable r84S10Actions() (4 Global Actions)
// ---------------------------------------------------------------------------
std::string findFieldVal(const BoardPanelResult &r, const std::string &control) {
    for (std::size_t i = 0u; i < r.fields.size(); ++i) {
        if (r.fields[i].control == control) return r.fields[i].display;
    }
    return std::string();
}

void testPanelActionTableRegistry() {
    // Exact signature check matching board_panel.cpp::findR8PanelAction::RegistryFn.
    using RegistryFn = PanelActionTable (*)();
    const RegistryFn regFn = &r84S10Actions;
    const PanelActionTable tbl = regFn();
    assert(tbl.entries != nullptr);
    assert(tbl.count == 4u);

    const PanelAction *aWiz = findPanelActionInTable(tbl, "global", "r84-i3c-wizard");
    const PanelAction *aMst = findPanelActionInTable(tbl, "global", "r84-i3c-master-ops");
    const PanelAction *aSlv = findPanelActionInTable(tbl, "global", "r84-i3c-slave-ops");
    const PanelAction *aSsh = findPanelActionInTable(tbl, "global", "r84-i3c-spreadsheet");
    assert(aWiz != nullptr && aWiz->editable);
    assert(aMst != nullptr && aMst->editable);
    assert(aSlv != nullptr && aSlv->editable);
    assert(aSsh != nullptr && aSsh->editable);
    assert(findPanelActionInTable(tbl, "w790", "r84-i3c-wizard") == nullptr);

    // 1. r84-i3c-wizard (with edit override switching Master -> Slave).
    {
        const capture_json::Json j = capture_json::Parser(
            "{\"wizard_kind\":\"full\",\"is_master\":true,\"hj_policy\":2,"
            "\"dcr_index\":19,\"impersonate_dyn_addr\":24}").parse();
        BoardPanelResult r;
        aWiz->decode(j, r, nullptr);
        assert(findFieldVal(r, "page_path") == "0->1->2->5");
        assert(findFieldVal(r, "launch_target") == "true_i3c_master");

        std::map<std::string, std::string> edits;
        edits["is_master"] = "0";
        BoardPanelResult rEdit;
        aWiz->decode(j, rEdit, &edits);
        assert(findFieldVal(rEdit, "page_path") == "0->3->4->5");
        assert(findFieldVal(rEdit, "launch_target") == "i3c_i2c_slave");
    }

    // 2. r84-i3c-master-ops (safe vs faithful HDR-DDR mode 8 & error_mask 0x10).
    {
        const capture_json::Json jSafe = capture_json::Parser(
            "{\"policy\":\"safe\",\"start_tx_mode\":8,\"addr7\":16,\"wr_payload\":[7,18,52],"
            "\"ccc_index\":41,\"def_byte_index\":13,\"error_mask\":16}").parse();
        BoardPanelResult rSafe;
        aMst->decode(jSafe, rSafe, nullptr);
        assert(findFieldVal(rSafe, "frame_sent") == "true");
        assert(findFieldVal(rSafe, "sent_opcode") == "0x06");
        assert(findFieldVal(rSafe, "ccc_auto_rd") == "6");
        assert(findFieldVal(rSafe, "def_byte_value") == "0x5A");
        assert(findFieldVal(rSafe, "error_count") == "1");

        const capture_json::Json jFaith = capture_json::Parser(
            "{\"policy\":\"faithful\",\"start_tx_mode\":8,\"addr7\":16,\"error_mask\":16}").parse();
        BoardPanelResult rFaith;
        aMst->decode(jFaith, rFaith, nullptr);
        assert(findFieldVal(rFaith, "frame_sent") == "false");
        assert(findFieldVal(rFaith, "hdr_ddr_noop_witness") == "true");
        assert(findFieldVal(rFaith, "error_count") == "11");
    }

    // 3. r84-i3c-slave-ops (status unpack + S10-B5 safe vs faithful).
    {
        const capture_json::Json jSlv = capture_json::Parser(
            "{\"policy\":\"safe\",\"status_payload\":[192,0,16,24,10,0,20,0,3,5,64,0,128,0,32,0],"
            "\"tx_offset\":32,\"tx_payload\":[170,187],\"event_opcode\":43,\"event_arg\":24}").parse();
        BoardPanelResult rSlv;
        aSlv->decode(jSlv, rSlv, nullptr);
        assert(findFieldVal(rSlv, "new_assigned_addr") == "0x18");
        assert(findFieldVal(rSlv, "tx_first_payload_byte") == "0xAA");
        assert(findFieldVal(rSlv, "tx_misdirected_witness") == "false");
        assert(findFieldVal(rSlv, "event_hotjoin_acked") == "true");
    }

    // 4. r84-i3c-spreadsheet (Dword view + cell edit).
    {
        const capture_json::Json jSsh = capture_json::Parser(
            "{\"buffer_bytes\":64,\"view_mode\":\"dword\",\"bytes\":[120,86,52,18]}").parse();
        BoardPanelResult rSsh;
        aSsh->decode(jSsh, rSsh, nullptr);
        assert(findFieldVal(rSsh, "dimensions") == "4x4");
        assert(findFieldVal(rSsh, "cell_0_0") == "12345678");
        assert(findFieldVal(rSsh, "alignment_role") == "0x82");

        // Negative rejection: invalid buffer_bytes throws std::invalid_argument.
        bool threw = false;
        try {
            const capture_json::Json bad = capture_json::Parser("{\"buffer_bytes\":128}").parse();
            BoardPanelResult rBad;
            aSsh->decode(bad, rBad, nullptr);
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        assert(threw);
    }

    recordPass("testPanelActionTableRegistry");
}

} // namespace

int main() {
    testInventoryAndCatalogs();
    testUartDiscoveryDisconnectAndS10B10();
    testCodecFramingReassemblyQueueAndS10B1B2B6B9();
    testErrorDecoderEntdaaAndS10B7();
    testWizardFsmSelectionKitAndS10B8();
    testMasterProtocolBusInitTimerAndS10B3B4();
    testSlaveProtocolEventsAndS10B5();
    testSpreadSheetRegisterGrid();
    testPanelActionTableRegistry();

    std::cout << "ALL " << gTestsPassed << " R8.4-S10 CORE TEST SUITES PASSED!\n";
    return 0;
}
