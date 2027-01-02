// SPDX-License-Identifier: GPL-2.0-only
#include "r8_new_panels.h"

#include "board_panel.h"
#include "bounded_json.h"

#include <array>
#include <atomic>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <iostream>
#include <map>
#include <string>
#include <vector>

using namespace octool::core;

namespace {

class MockClock final : public R8Clock {
public:
    std::uint64_t now = 0;
    unsigned delayCalls = 0;
    int failDelayAfter = -1;

    std::uint64_t nowUs() const override { return now; }
    int delayUs(std::uint32_t us) override {
        ++delayCalls;
        if (failDelayAfter >= 0 && static_cast<int>(delayCalls) > failDelayAfter) {
            return -ETIMEDOUT;
        }
        now += us;
        return 0;
    }
};

class MockEcTransport final : public R8EcTransport {
public:
    std::map<std::uint16_t, std::uint8_t> ram;
    int stopCount = 0;
    int startCount = 0;
    bool stopped = false;
    int failReadErr = 0;
    int failWriteErr = 0;
    int failStartErr = 0;
    int failReadAtCall = -1;
    int readCalls = 0;
    std::vector<std::uint16_t> readLog;

    static std::uint16_t k(std::uint8_t bank, std::uint8_t off) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8) | off);
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        ++readCalls;
        readLog.push_back(k(bank, offset));
        out = 0;
        if (failReadErr != 0) return failReadErr;
        if (failReadAtCall > 0 && readCalls == failReadAtCall) return -ETIMEDOUT;
        const auto it = ram.find(k(bank, offset));
        out = (it != ram.end()) ? it->second : 0;
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        if (failWriteErr != 0) return failWriteErr;
        ram[k(bank, offset)] = value;
        return 0;
    }
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        std::uint8_t hi = 0;
        std::uint8_t lo = 0;
        int rc = readEcRamByte(bank, offset, hi);
        if (rc == 0) rc = readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), lo);
        out = static_cast<std::uint16_t>((static_cast<std::uint16_t>(hi) << 8) | lo);
        return rc;
    }
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        int rc = writeEcRamByte(bank, offset, static_cast<std::uint8_t>((value >> 8) & 0xffu));
        if (rc == 0) rc = writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), static_cast<std::uint8_t>(value & 0xffu));
        return rc;
    }
    int stopEc() override {
        ++stopCount;
        stopped = true;
        return 0;
    }
    int startEc() override {
        ++startCount;
        stopped = false;
        return failStartErr;
    }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }
};

struct SmbusOp {
    bool write;
    int width; // 1, 2, 4
    std::uint8_t addr;
    std::uint8_t page;
    std::uint8_t cmd;
    std::uint32_t value;
};

class MockSmbusTransport final : public R8SmbusI2cTransport {
public:
    std::map<std::uint8_t, std::uint8_t> pageMap;
    std::map<std::uint32_t, std::uint8_t> bytes;
    std::map<std::uint32_t, std::uint16_t> words;
    std::map<std::uint32_t, std::uint32_t> dwords;
    std::vector<SmbusOp> ops;
    int failReadByteAddr = -1;
    int failReadByteCmd = -1;
    int failWriteAddr = -1;
    int failError = -EIO;
    R8BusProbeStatus probeResult = R8BusProbeStatus::Hit;

    static std::uint32_t key(std::uint8_t addr, std::uint8_t page, std::uint8_t cmd) {
        return (static_cast<std::uint32_t>(addr) << 16) |
               (static_cast<std::uint32_t>(page) << 8) |
               static_cast<std::uint32_t>(cmd);
    }

    std::uint8_t curPage(std::uint8_t addr) const {
        const auto it = pageMap.find(addr);
        return (it != pageMap.end()) ? it->second : 0;
    }

    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *diag) override {
        if (diag) {
            diag->error = (probeResult == R8BusProbeStatus::BusError) ? -EIO : 0;
            diag->polls = 1;
            diag->rawStatus = 0;
        }
        return probeResult;
    }
    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        out = 0;
        if (failReadByteAddr == static_cast<int>(addr) &&
            (failReadByteCmd < 0 || failReadByteCmd == static_cast<int>(cmd))) {
            if (diag) diag->error = failError;
            return failError;
        }
        const std::uint8_t p = curPage(addr);
        const auto it = bytes.find(key(addr, p, cmd));
        if (it != bytes.end()) out = it->second;
        else {
            const auto it0 = bytes.find(key(addr, 0, cmd));
            out = (it0 != bytes.end()) ? it0->second : 0;
        }
        ops.push_back(SmbusOp{false, 1, addr, p, cmd, out});
        return 0;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (failWriteAddr == static_cast<int>(addr)) {
            if (diag) diag->error = failError;
            return failError;
        }
        if (cmd == 0x00 && (addr == 0x40 || addr == 0x42 || addr == 0x48)) {
            pageMap[addr] = val;
            ops.push_back(SmbusOp{true, 1, addr, val, cmd, val});
            return 0;
        }
        const std::uint8_t p = curPage(addr);
        bytes[key(addr, p, cmd)] = val;
        ops.push_back(SmbusOp{true, 1, addr, p, cmd, val});
        return 0;
    }
    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        out = 0;
        const std::uint8_t p = curPage(addr);
        const auto it = words.find(key(addr, p, cmd));
        out = (it != words.end()) ? it->second : 0;
        ops.push_back(SmbusOp{false, 2, addr, p, cmd, out});
        return 0;
    }
    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (failWriteAddr == static_cast<int>(addr)) {
            if (diag) diag->error = failError;
            return failError;
        }
        const std::uint8_t p = curPage(addr);
        words[key(addr, p, cmd)] = val;
        ops.push_back(SmbusOp{true, 2, addr, p, cmd, val});
        return 0;
    }
    int readBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (!cmd || cmdLen < 1 || !out || outLen != 4) return -EINVAL;
        const std::uint8_t p = curPage(addr);
        const auto it = dwords.find(key(addr, p, cmd[0]));
        const std::uint32_t v = (it != dwords.end()) ? it->second : 0;
        out[0] = static_cast<std::uint8_t>(v & 0xffu);
        out[1] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
        out[2] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
        out[3] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
        ops.push_back(SmbusOp{false, 4, addr, p, cmd[0], v});
        return 0;
    }
    int writeBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (failWriteAddr == static_cast<int>(addr)) {
            if (diag) diag->error = failError;
            return failError;
        }
        if (!cmd || cmdLen < 1 || !data || dataLen != 4) return -EINVAL;
        const std::uint8_t p = curPage(addr);
        const std::uint32_t v = static_cast<std::uint32_t>(data[0]) |
                                (static_cast<std::uint32_t>(data[1]) << 8) |
                                (static_cast<std::uint32_t>(data[2]) << 16) |
                                (static_cast<std::uint32_t>(data[3]) << 24);
        dwords[key(addr, p, cmd[0])] = v;
        ops.push_back(SmbusOp{true, 4, addr, p, cmd[0], v});
        return 0;
    }
    int resetController() override { return 0; }
};

void testGptMbCore() {
    // 1. Pure codec tests (EC-SMBus 0x28: DRAM VDD A/B normal sign, 1V8 inverted bit-7 sign)
    assert(r8GptDecodeDramOffsetByte(0x00) == 0);
    assert(r8GptDecodeDramOffsetByte(0x05) == 50);
    assert(r8GptDecodeDramOffsetByte(0x85) == -50);
    assert(r8GptDecodeDramOffsetByte(0x7f) == 1270);
    assert(r8GptDecodeDramOffsetByte(0xff) == -1270);
    assert(r8GptEncodeDramOffsetMv(50, R8PanelPolicy::SafeHardwareWrite) == 0x05);
    assert(r8GptEncodeDramOffsetMv(-50, R8PanelPolicy::SafeHardwareWrite) == 0x85);
    assert(r8GptEncodeDramOffsetMv(-2000, R8PanelPolicy::SafeHardwareWrite) == 0xff); // Clamped -1270
    assert(r8GptEncodeDramOffsetMv(2000, R8PanelPolicy::SafeHardwareWrite) == 0x7f);  // Clamped +1270

    // 1V8 inverted bit-7 sign around 1800 mV
    assert(r8GptDecode1v8Byte(0x80) == 1800);
    assert(r8GptDecode1v8Byte(0x00) == 1800);
    assert(r8GptDecode1v8Byte(0x8a) == 1900); // bit 7 = 1 => +100
    assert(r8GptDecode1v8Byte(0x0a) == 1700); // bit 7 = 0 => -100
    assert(r8GptEncode1v8Mv(1800, R8PanelPolicy::SafeHardwareWrite) == 0x80);
    assert(r8GptEncode1v8Mv(1950, R8PanelPolicy::SafeHardwareWrite) == 0x8f);
    assert(r8GptEncode1v8Mv(1650, R8PanelPolicy::SafeHardwareWrite) == 0x0f);
    assert(r8GptEncode1v8Mv(4000, R8PanelPolicy::SafeHardwareWrite) == 0xff); // Clamped 3070 mV (no wrap!)
    assert(r8GptEncode1v8Mv(100, R8PanelPolicy::SafeHardwareWrite) == 0x7f);  // Clamped 530 mV

    // 2. Full Strix Halo refresh (vrm2825@0x42 + vrm2901@0x48 + 0x28)
    MockEcTransport ec;
    ec.ram[MockEcTransport::k(0, 0x40)] = 0x55;
    MockSmbusTransport smbus;

    // vrm2825: p0 manual Vcore=1200 (0x21=240), p1 auto VCCD=0 (0x5f bit9=0), p2 manual VSOC=1150 (0x21=230)
    smbus.words[MockSmbusTransport::key(0x42, 0, 0x5f)] = 0x0200;
    smbus.words[MockSmbusTransport::key(0x42, 0, 0x21)] = 240;
    smbus.words[MockSmbusTransport::key(0x42, 1, 0x5f)] = 0x0000;
    smbus.words[MockSmbusTransport::key(0x42, 1, 0x21)] = 200;
    smbus.words[MockSmbusTransport::key(0x42, 2, 0x5f)] = 0x0200;
    smbus.words[MockSmbusTransport::key(0x42, 2, 0x21)] = 230;
    // OCP: p0 hi=100 -> 200A (2A/LSB), p1 hi=100 -> 100A (1A/LSB), p2 hi=100 -> 50A (0.5A/LSB)
    smbus.words[MockSmbusTransport::key(0x42, 0, 0x76)] = static_cast<std::uint16_t>((100u << 8) | 0x0032u);
    smbus.words[MockSmbusTransport::key(0x42, 1, 0x76)] = static_cast<std::uint16_t>((100u << 8) | 0x0031u);
    smbus.words[MockSmbusTransport::key(0x42, 2, 0x76)] = static_cast<std::uint16_t>((100u << 8) | 0x0030u);
    // VMin=500 (0x2b lo=100, hi=0xab preserved), VMax=1600 (0x24 lo=80, hi=0xcd preserved)
    smbus.words[MockSmbusTransport::key(0x42, 0, 0x2b)] = 0xab64;
    smbus.words[MockSmbusTransport::key(0x42, 0, 0x24)] = 0xcd50;
    // vrm2901 Strix Halo: p0 active (0x62=0x5007, 0x21=191 -> 245+955=1200), p1 INACTIVE (0x62=0x5000 -> 0!)
    // p2/p3 ignore 0x62: p2 0x21=201 -> 1250, p3 0x21=211 -> 1300
    smbus.words[MockSmbusTransport::key(0x48, 0, 0x62)] = 0x5007;
    smbus.words[MockSmbusTransport::key(0x48, 0, 0x21)] = 191;
    smbus.words[MockSmbusTransport::key(0x48, 1, 0x62)] = 0x5000;
    smbus.words[MockSmbusTransport::key(0x48, 1, 0x21)] = 200;
    smbus.words[MockSmbusTransport::key(0x48, 2, 0x21)] = 201;
    smbus.words[MockSmbusTransport::key(0x48, 3, 0x21)] = 211;
    // EC-SMB 0x28: DRAM A = -40 (0x84), DRAM B = +30 (0x03), 1V8 = 1860 (0x86)
    smbus.bytes[MockSmbusTransport::key(0x28, 0, 0x02)] = 0x84;
    smbus.bytes[MockSmbusTransport::key(0x28, 0, 0x03)] = 0x03;
    smbus.bytes[MockSmbusTransport::key(0x28, 0, 0x01)] = 0x86;

    R8GptMbController safeCtl(&ec, &smbus, true, R8PanelPolicy::SafeHardwareWrite);
    const auto snap = safeCtl.refresh();
    assert(snap.error == 0);
    assert(snap.resumeError == 0);
    assert(snap.vcoreMv == 1200);
    assert(snap.vccdMv == 0);
    assert(snap.vsocMv == 1150);
    assert(snap.vddioAMv == 1200);
    assert(snap.vddioBMv == 0);
    assert(snap.vrm2901VddioBInactive);
    assert(!snap.vrm2901EcStopLeakWitnessed);
    assert(snap.memVddqAMv == 1250);
    assert(snap.memVddqBMv == 1300);
    assert(snap.vminMv == 500);
    assert(snap.vmaxMv == 1600);
    assert(snap.vcoreOcpA == 200);
    assert(snap.vccdOcpA == 100);
    assert(snap.vsocOcpA == 50);
    assert(snap.dramVddAOffsetMv == -40);
    assert(snap.dramVddBOffsetMv == 30);
    assert(snap.rail1v8Mv == 1860);
    // RAII guard balanced stopEc == startEc even though p1 (0x62 & 0x1f) != 7!
    assert(ec.stopCount == ec.startCount);
    assert(!ec.stopped);
    // vrm2825 stopec cleared bit 6 of EC[0,0x40]: 0x55 & 0xbf == 0x15
    assert(ec.ram[MockEcTransport::k(0, 0x40)] == 0x15);

    // 3. Replay policy witnesses vrm2901 EC-stop leak condition on inactive 0x62
    R8GptMbController replayCtl(&ec, &smbus, true, R8PanelPolicy::FaithfulElfReplay);
    const auto replaySnap = replayCtl.refresh();
    assert(replaySnap.vrm2901VddioBInactive);
    assert(replaySnap.vrm2901EcStopLeakWitnessed);

    // 4. Non-Strix Halo vrm2901 formula: 490 + 10 * raw8 (ignores upper byte!)
    smbus.words[MockSmbusTransport::key(0x48, 0, 0x21)] = 0xff50; // raw8 = 0x50 = 80 -> 490 + 800 = 1290
    R8GptMbController nonShCtl(&ec, &smbus, false, R8PanelPolicy::SafeHardwareWrite);
    const auto nonShSnap = nonShCtl.refresh();
    assert(nonShSnap.error == 0);
    assert(nonShSnap.vddioAMv == 1290);

    // 5. Safe-Mode pushButton: rejects invalid input with ZERO hardware writes!
    R8GptMbVoltageEdits badEdits;
    badEdits.vcore = "1200";
    badEdits.dramVddAOffset = "not_a_number";
    const std::size_t opsBeforeBad = smbus.ops.size();
    const auto badRes = safeCtl.applyVoltages(badEdits);
    assert(badRes.error == -EINVAL);
    assert(badRes.writesAttempted == 0);
    assert(badRes.invalidControl == "lineEdit_8");
    assert(smbus.ops.size() == opsBeforeBad);

    // 6. Safe-Mode pushButton: clamps + v<=4 disables override + negative DRAM offset works!
    R8GptMbVoltageEdits goodEdits;
    goodEdits.vcore = "1800";          // clamped to 1550
    goodEdits.vccd = "3";              // <= 4 clears 0x5f bit 9
    goodEdits.vddioA = "2200";         // clamped to 1700 -> (1700-245)/5 = 291, 0x62=0x5007
    goodEdits.memVddqA = "2500";       // clamped to 2000 -> (2000-245)/5 = 351
    goodEdits.dramVddAOffset = "-50";  // FIXED! writes 0x85 (-50 mV)
    goodEdits.dramVddBOffset = "80";   // writes 0x08 (+80 mV)
    goodEdits.rail1v8 = "1720";        // inverted bit-7: (1800-1720)/10 = 8 -> 0x08
    const auto goodRes = safeCtl.applyVoltages(goodEdits);
    assert(goodRes.error == 0);
    assert(goodRes.showsDialog && goodRes.dialogTitle == "Write" && goodRes.dialogText == "Applied!");
    assert(goodRes.writesAttempted == 7);
    assert(goodRes.snapshot.vcoreMv == 1550);
    assert(goodRes.snapshot.vccdMv == 0);
    assert(goodRes.snapshot.vddioAMv == 1700);
    assert(smbus.words[MockSmbusTransport::key(0x48, 0, 0x62)] == 0x5007);
    assert(goodRes.snapshot.memVddqAMv == 2000);
    assert(goodRes.snapshot.dramVddAOffsetMv == -50);
    assert(goodRes.snapshot.rawDramVddA == 0x85);
    assert(goodRes.snapshot.dramVddBOffsetMv == 80);
    assert(goodRes.snapshot.rail1v8Mv == 1720);
    assert(goodRes.snapshot.raw1v8 == 0x08);

    // 7. Replay policy witnesses toUInt bug losing negative "-50" DRAM offset!
    R8GptMbVoltageEdits replayNegEdits;
    replayNegEdits.dramVddAOffset = "-50";
    const auto replayNegRes = replayCtl.applyVoltages(replayNegEdits);
    assert(replayNegRes.error == 0);
    assert(replayNegRes.legacyNegativeOffsetLost);
    assert(replayNegRes.snapshot.rawDramVddA == 0x00);
    assert(replayNegRes.snapshot.dramVddAOffsetMv == 0);

    // 8. OCP apply (pushButton_2): Safe rejects negative, accepts valid + writes 0x76, 0x75, 0x5f|8
    R8GptMbOcpEdits negOcp;
    negOcp.vcoreOcp = "-10";
    assert(safeCtl.applyOcp(negOcp).error == -EINVAL);

    R8GptMbOcpEdits validOcp;
    validOcp.vcoreOcp = "240"; // *0.5 = 120 -> readback 240A
    validOcp.vccdOcp = "130";  // *1.0 = 130 -> readback 130A
    validOcp.vsocOcp = "60";   // *2.0 = 120 -> readback 60A
    const auto ocpRes = safeCtl.applyOcp(validOcp);
    assert(ocpRes.error == 0 && ocpRes.showsDialog);
    assert(ocpRes.snapshot.vcoreOcpA == 240);
    assert(ocpRes.snapshot.vccdOcpA == 130);
    assert(ocpRes.snapshot.vsocOcpA == 60);
    assert((smbus.words[MockSmbusTransport::key(0x42, 0, 0x5f)] & 0x0008u) != 0u);
    assert((smbus.words[MockSmbusTransport::key(0x42, 0, 0x75)] & 0xff70u) == ((120u << 8) | 0x0070u));

    // Large VSOC OCP (> INT_MAX/2) clamps in double before int cast (zero float-cast-overflow UB!)
    R8GptMbOcpEdits hugeOcp;
    hugeOcp.vsocOcp = "2000000000";
    const auto hugeOcpRes = safeCtl.applyOcp(hugeOcp);
    assert(hugeOcpRes.error == 0 && hugeOcpRes.snapshot.vsocOcpA == 127); // code 255 / 2 == 127A

    // 9. VMax/VMin apply (pushButton_5): NO dialog, preserves high bytes, Safe prevents wrap
    R8GptMbVLimitEdits lim;
    lim.vmax = "6000"; // Safe clamps to 5100 (code 255) instead of wrapping!
    lim.vmin = "1500"; // Safe clamps to 1275 (code 255) instead of wrapping 300 -> 44!
    const auto limRes = safeCtl.applyVLimits(lim);
    assert(limRes.error == 0);
    assert(!limRes.showsDialog);
    assert(limRes.snapshot.vmaxMv == 5100);
    assert(limRes.snapshot.vminMv == 1275);
    assert((smbus.words[MockSmbusTransport::key(0x42, 0, 0x24)] & 0xff00u) == 0xcd00u);
    assert((smbus.words[MockSmbusTransport::key(0x42, 0, 0x2b)] & 0xff00u) == 0xab00u);

    // 10. Error propagation: EC resume failure & write failure
    smbus.failWriteAddr = 0x28;
    R8GptMbVoltageEdits errEdits;
    errEdits.rail1v8 = "1850";
    const auto errRes = safeCtl.applyVoltages(errEdits);
    assert(errRes.error == -EIO);
    smbus.failWriteAddr = -1;

    ec.failStartErr = -ETIMEDOUT;
    const auto resumeFailSnap = safeCtl.refresh();
    assert(resumeFailSnap.resumeError == -ETIMEDOUT);
    assert(resumeFailSnap.error == -ETIMEDOUT);
    ec.failStartErr = 0;

    // Missing transport cleanly rejected
    R8GptMbController nullCtl(nullptr, nullptr);
    assert(nullCtl.refresh().error == -ENODEV);
    assert(nullCtl.probeVrm1Presence() == R8BusProbeStatus::BusError);
}

void testNvlMb3Core() {
    // 1. Exact shared 13 hidden widgets identical in mode 3 & mode 0; line_2 stays visible!
    const auto &hidden = r8NvlMb3HiddenWidgetNames();
    assert(hidden.size() == 13);
    for (const char *name : hidden) {
        assert(r8NvlMb3IsWidgetHidden(name, 3));
        assert(r8NvlMb3IsWidgetHidden(name, 0));
    }
    assert(!r8NvlMb3IsWidgetHidden("line_2", 3));
    assert(!r8NvlMb3IsWidgetHidden("line_2", 0));
    assert(!r8NvlMb3IsWidgetHidden("pushButton", 3));
    assert(r8NvlMb3IsWidgetHidden("pushButton_5", 3));
    assert(r8NvlMb3IsWidgetHidden("pushButton_5", 0));

    // 2. Invalid modes & missing transports cleanly rejected (NEVER NULL deref!)
    MockEcTransport ec;
    MockSmbusTransport nvlI2c, mbSmb, ecSmb;
    for (int badMode : {-1, 1, 2, 4, 99}) {
        R8NvlMb3Controller bad(badMode, &ec, &nvlI2c, &mbSmb, &ecSmb);
        assert(!bad.isValid());
        assert(bad.initError() == -EINVAL);
        assert(bad.initializeVrm() == -EINVAL);
        assert(bad.refresh().error == -EINVAL);
        std::string csv;
        assert(bad.saveProfileCsv(csv) == -EINVAL);
        assert(bad.loadProfileCsv("1,\n").error == -EINVAL);
    }
    R8NvlMb3Controller missingBus3(3, &ec, nullptr, &mbSmb, &ecSmb);
    assert(!missingBus3.isValid() && missingBus3.initError() == -ENODEV);
    R8NvlMb3Controller missingBus0(0, &ec, &nvlI2c, &mbSmb, nullptr);
    assert(!missingBus0.isValid() && missingBus0.initError() == -ENODEV);

    // 3. Mode 3 transport isolation (vrm3701(3) -> nvlI2c, aux -> mbSmb; ZERO ecSmb/stopEc!)
    nvlI2c.words[MockSmbusTransport::key(0x40, 0, 0xcf)] = 0x0800; // Vcore manual
    nvlI2c.words[MockSmbusTransport::key(0x40, 0, 0x21)] = 211;    // 245 + 1055 = 1300 mV
    nvlI2c.words[MockSmbusTransport::key(0x40, 1, 0xcf)] = 0x0800; // GT manual
    nvlI2c.words[MockSmbusTransport::key(0x40, 1, 0x21)] = 151;    // 245 + 755 = 1000 mV
    nvlI2c.words[MockSmbusTransport::key(0x40, 2, 0xcf)] = 0x0800; // VCCSA manual
    nvlI2c.words[MockSmbusTransport::key(0x40, 2, 0x21)] = 191;    // 245 + 955 = 1200 mV
    nvlI2c.words[MockSmbusTransport::key(0x40, 0x51, 0x02)] = 0x0060; // VCore LL = 4
    nvlI2c.words[MockSmbusTransport::key(0x40, 0x55, 0x02)] = 0x007c; // VCCSA LL = 5
    nvlI2c.bytes[MockSmbusTransport::key(0x40, 0x52, 0x64)] = 50;     // VCore OCP = 200A
    nvlI2c.bytes[MockSmbusTransport::key(0x40, 0x56, 0x64)] = 25;     // VCCSA OCP = 100A

    // 9 Aux rails on mbSmb:
    // Inverted bit-7: (0x20,1) VNNAON 0x85 -> 770 + 50 = 820; (0x20,2) VCCIO 0x85 -> 1250 + 50 = 1300
    mbSmb.bytes[MockSmbusTransport::key(0x20, 0, 1)] = 0x85; // VNNAON = 820 (also triggers legacy mag<13 Save bug!)
    mbSmb.bytes[MockSmbusTransport::key(0x20, 0, 2)] = 0x85; // VCCIO = 1300
    mbSmb.bytes[MockSmbusTransport::key(0x20, 0, 3)] = 0x82; // MC Volt normal sign: 1100 - 20 = 1080
    mbSmb.bytes[MockSmbusTransport::key(0x22, 0, 1)] = 0x03; // 1.8V_CPU = 1830
    mbSmb.bytes[MockSmbusTransport::key(0x22, 0, 2)] = 0x81; // 1.8V_Quiet = 1790
    mbSmb.bytes[MockSmbusTransport::key(0x22, 0, 3)] = 0x05; // 1.8V_SOC = 1850
    mbSmb.bytes[MockSmbusTransport::key(0x2a, 0, 1)] = 0x02; // 0.85V = 870
    mbSmb.bytes[MockSmbusTransport::key(0x2a, 0, 2)] = 0x04; // 1.8V_A = 1840
    mbSmb.bytes[MockSmbusTransport::key(0x2a, 0, 3)] = 0x83; // 1.25V = 1220

    R8NvlMb3Controller ctl3(3, &ec, &nvlI2c, &mbSmb, &ecSmb, R8PanelPolicy::SafeHardwareWrite);
    assert(ctl3.isValid() && ctl3.mode() == R8NvlMb3Mode::NvlI2cAndMbSmb);
    assert(ctl3.initializeVrm() == 0);
    // Mode 3 init wrote ONLY page 0 (0x00=0x00), skipped 0xef/0x24/0x64, ZERO EC stops!
    assert(nvlI2c.ops.size() == 1 && nvlI2c.ops[0].cmd == 0x00);
    assert(ec.stopCount == 0 && ecSmb.ops.empty());

    const auto snap3 = ctl3.refresh();
    assert(snap3.error == 0);
    assert(ec.stopCount == 0 && ecSmb.ops.empty());
    assert(snap3.labels.size() == 19);
    assert(snap3.labels[0].objectName == std::string("label_8") && snap3.labels[0].text == "1300");
    assert(snap3.labels[1].objectName == std::string("label_9") && snap3.labels[1].text == "1200");
    assert(snap3.labels[2].objectName == std::string("label_10") && snap3.labels[2].text == "1300");
    assert(snap3.labels[6].objectName == std::string("label_14") && snap3.labels[6].text == "820");
    assert(snap3.labels[7].objectName == std::string("label_25") && snap3.labels[7].text == "770" && snap3.labels[7].hidden);
    assert(snap3.labels[8].objectName == std::string("label_28") && snap3.labels[8].text == "1080");
    assert(snap3.labels[12].objectName == std::string("label_38") && snap3.labels[12].text == "1250" && snap3.labels[12].hidden);
    assert(snap3.labels[13].objectName == std::string("label_20") && snap3.labels[13].text == "4");
    assert(snap3.labels[14].objectName == std::string("label_21") && snap3.labels[14].text == "5");
    assert(snap3.labels[15].objectName == std::string("label_22") && snap3.labels[15].text == "200");
    assert(snap3.labels[16].objectName == std::string("label_23") && snap3.labels[16].text == "100");
    assert(snap3.labels[17].objectName == std::string("label_34") && snap3.labels[17].text == "1000");
    assert(snap3.labels[18].objectName == std::string("label_43") && snap3.labels[18].text == "0");

    // 4. Mode 3 Safe-Mode GT write targets loop 1 (NOT loop 0!), and v==0 resets auto mode cleanly!
    R8NvlMb3VoltageEdits gtEdit;
    gtEdit.gt = "1100";
    gtEdit.vccsa = "0"; // Safe-Mode: clears bit 11 without re-setting it!
    const auto gtRes = ctl3.applyVoltages(gtEdit);
    assert(gtRes.error == 0);
    assert(!gtRes.legacyGtLoop0BugWitnessed);
    assert(gtRes.snapshot.vcoreMv == 1300); // Vcore loop 0 untouched!
    assert(gtRes.snapshot.gtMv == 1100);    // GT loop 1 updated!
    assert(gtRes.snapshot.vccsaMv == 0);    // VCCSA auto mode!
    assert((nvlI2c.words[MockSmbusTransport::key(0x40, 2, 0xcf)] & 0x0800u) == 0u);

    // 5. Replay mode witnesses GT loop-0 bug AND VCCSA v==0 re-enabling bit 11!
    R8NvlMb3Controller ctl3Replay(3, &ec, &nvlI2c, &mbSmb, &ecSmb, R8PanelPolicy::FaithfulElfReplay);
    R8NvlMb3VoltageEdits replayGt;
    replayGt.gt = "1050";
    replayGt.vccsa = "0";
    const auto replayGtRes = ctl3Replay.applyVoltages(replayGt);
    assert(replayGtRes.error == 0);
    assert(replayGtRes.legacyGtLoop0BugWitnessed);
    assert(replayGtRes.legacyZeroAutoOverrideBugWitnessed);
    assert(replayGtRes.snapshot.vcoreMv == 1050); // Loop 0 was overwritten by GT write!
    assert((nvlI2c.words[MockSmbusTransport::key(0x40, 2, 0xcf)] & 0x0800u) != 0u); // Bit 11 re-set!

    // Restore Vcore=1300, VCCSA=1200 for .vro Save/Load tests
    nvlI2c.words[MockSmbusTransport::key(0x40, 0, 0x21)] = 211;
    nvlI2c.words[MockSmbusTransport::key(0x40, 2, 0x21)] = 191;

    // 6. Save/Load .vro 14-row CSV: Safe fixes mag>=13 bug on VNNAON/VCCIO & VCCIO 2300 clamp consistency!
    std::string safeCsv;
    assert(ctl3.saveProfileCsv(safeCsv) == 0);
    const auto parsedSafe = r8NvlParseVroCsv(safeCsv);
    assert(parsedSafe.error == 0 && parsedSafe.parsedRows == 14);
    assert(parsedSafe.profile.rows[0] == 1300.0);
    assert(parsedSafe.profile.rows[1] == 1200.0);
    assert(parsedSafe.profile.rows[2] == 820.0);  // Fixed! (raw 0x85 -> +50 -> 820)
    assert(parsedSafe.profile.rows[3] == 770.0);
    assert(parsedSafe.profile.rows[4] == 4.0);
    assert(parsedSafe.profile.rows[5] == 1300.0); // Fixed! (raw 0x85 -> +50 -> 1300)
    assert(parsedSafe.profile.rows[8] == 1800.0);
    assert(parsedSafe.profile.rows[13] == 1250.0);

    // Witness legacy mag>=13 Save bug in Replay mode!
    std::string replayCsv;
    assert(ctl3Replay.saveProfileCsv(replayCsv) == 0);
    const auto parsedReplay = r8NvlParseVroCsv(replayCsv);
    assert(parsedReplay.error == 0);
    assert(parsedReplay.profile.rows[2] == 720.0);  // Buggy! raw 0x85 mag=5<13 -> 770 - 50 = 720!
    assert(parsedReplay.profile.rows[5] == 1200.0); // Buggy! raw 0x85 mag=5<13 -> 1250 - 50 = 1200!
    assert(r8NvlDecodeLegacyBuggyVroInvertedRail(0x8d, 770) == 900); // mag=13 -> +130

    // Load .vro VCCIO clamp: Safe clamps 2400 -> 2300 (0xe9), Replay clamps 2400 -> 2200 (0xdf)!
    R8NvlMb3VroProfile highVccio = parsedSafe.profile;
    highVccio.rows[5] = 2400.0;
    highVccio.rows[2] = 1900.0; // VNNAON clamped to 1800 -> 0xe7
    highVccio.rows[7] = 3200.0; // 1.8V_SOC clamped to 3000 -> 0x78
    const std::string highCsv = r8NvlFormatVroCsv(highVccio);
    const auto loadSafe = ctl3.loadProfileCsv(highCsv);
    assert(loadSafe.error == 0);
    assert(mbSmb.bytes[MockSmbusTransport::key(0x20, 0, 2)] == 0xe9); // 2300 mV
    assert(mbSmb.bytes[MockSmbusTransport::key(0x20, 0, 1)] == 0xe7); // 1800 mV
    assert(mbSmb.bytes[MockSmbusTransport::key(0x22, 0, 3)] == 0x78); // 3000 mV

    const auto loadReplay = ctl3Replay.loadProfileCsv(highCsv);
    assert(loadReplay.error == 0);
    assert(mbSmb.bytes[MockSmbusTransport::key(0x20, 0, 2)] == 0xdf); // Legacy Load 2200 mV clamp!

    // Short (<14 rows), blank-line, and out-of-int-range (1e30/-1e30) .vro cleanly rejected without UB/writes!
    const auto shortRes = ctl3.loadProfileCsv("1200,\n1100,\n");
    assert(shortRes.error == -EINVAL && shortRes.writesAttempted == 0 && shortRes.legacyOutOfRangePrevented);
    const auto blankRes = ctl3.loadProfileCsv("1200,\n\n1100,\n");
    assert(blankRes.error == -EINVAL && blankRes.writesAttempted == 0);
    std::string hugeCsv = "1e30,\n";
    for (int i = 1; i < 14; ++i) hugeCsv += "1200,\n";
    const auto hugeRes = ctl3.loadProfileCsv(hugeCsv);
    assert(hugeRes.error == -EINVAL && hugeRes.writesAttempted == 0);
    std::string negHugeCsv = "-1e30,\n";
    for (int i = 1; i < 14; ++i) negHugeCsv += "1200,\n";
    const auto negHugeRes = ctl3.loadProfileCsv(negHugeCsv);
    assert(negHugeRes.error == -EINVAL && negHugeRes.writesAttempted == 0);

    // 7. Tuning apply (pushButton_2): signed offset (past +-125 mV!), LL 1..7 bounds, OCP
    R8NvlMb3TuningEdits badLl;
    badLl.vcoreLl = "0"; // Would OOB in original ELF!
    assert(ctl3.applyTuning(badLl).error == -EINVAL);
    badLl.vcoreLl = "8";
    assert(ctl3.applyTuning(badLl).error == -EINVAL);

    R8NvlMb3TuningEdits goodTune;
    goodTune.vcoreOffset = "-200"; // -200 / 5 = -40 (0xd8); Safe reads back -200 (no int8*5 wrap!)
    goodTune.vcoreLl = "6";        // tbl[5] = 0x30, dword = 0x4e200
    goodTune.vccsaLl = "2";        // tbl3[1] = 0xf8, dword = 0x1933a
    goodTune.vcoreOcp = "260";     // *0.25 = 65 -> 260A
    goodTune.vccsaOcp = "120";     // *0.25 = 30 -> 120A
    const auto tuneRes = ctl3.applyTuning(goodTune);
    assert(tuneRes.error == 0 && tuneRes.writesAttempted == 5);
    assert(tuneRes.snapshot.vcoreOffsetMv == -200);
    assert(tuneRes.snapshot.vcoreLl == 6);
    assert(tuneRes.snapshot.vccsaLl == 2);
    assert(tuneRes.snapshot.vcoreOcpA == 260);
    assert(tuneRes.snapshot.vccsaOcpA == 120);
    assert(nvlI2c.dwords[MockSmbusTransport::key(0x40, 0x51, 0x01)] == 0x0004e200u);
    assert(nvlI2c.dwords[MockSmbusTransport::key(0x40, 0x55, 0x01)] == 0x0001933au);

    // Replay witnesses int8*5 wrap on -200 mV (0xd8 * 5 = 0x38 = +56 mV!)
    const auto replayOffsetSnap = ctl3Replay.refresh();
    assert(replayOffsetSnap.vcoreOffsetMv == 56);

    // pushButton_5 no-op
    assert(ctl3.onPushButton5NoOp() == 0);

    // 8. Mode 0 transport isolation (vrm3701(0) -> ecSmb + balanced stopEc/startEc, aux -> ecSmb!)
    nvlI2c.ops.clear();
    mbSmb.ops.clear();
    ecSmb.words[MockSmbusTransport::key(0x40, 0, 0xcf)] = 0x0800;
    ecSmb.words[MockSmbusTransport::key(0x40, 0, 0x21)] = 201; // 1250 mV
    ecSmb.bytes[MockSmbusTransport::key(0x20, 0, 1)] = 0x80;   // VNNAON = 770
    R8NvlMb3Controller ctl0(0, &ec, &nvlI2c, &mbSmb, &ecSmb, R8PanelPolicy::SafeHardwareWrite);
    assert(ctl0.isValid() && ctl0.mode() == R8NvlMb3Mode::EcSmbus);
    assert(ctl0.initializeVrm() == 0);
    // Mode 0 init runs 0xef, 0x24, 0x64, and page 0 under balanced EC arbitration!
    assert(ecSmb.ops.size() == 4 && ecSmb.ops[0].cmd == 0xef && ecSmb.ops[3].cmd == 0x00);
    assert(ec.stopCount == 1 && ec.startCount == 1 && !ec.stopped);

    const auto snap0 = ctl0.refresh();
    assert(snap0.error == 0);
    assert(snap0.vcoreMv == 1250);
    assert(nvlI2c.ops.empty() && mbSmb.ops.empty());
    assert(ec.stopCount == ec.startCount && ec.stopCount > 1 && !ec.stopped);

    // Aux read failure produces "ERR" label instead of uninitialized stack byte!
    ecSmb.failReadByteAddr = 0x20;
    ecSmb.failReadByteCmd = 2; // VCCIO
    const auto errSnap0 = ctl0.refresh();
    assert(errSnap0.error == -EIO);
    assert(errSnap0.labels[2].objectName == std::string("label_10") && errSnap0.labels[2].text == "ERR" && errSnap0.labels[2].readError);
    ecSmb.failReadByteAddr = -1;
}

void testPressureChartCore() {
    // 1. Metadata & verified raw-ELF ref lines (#57/#59)
    const auto &names = r8NvlPressureSensorNames();
    const auto &offs = r8NvlPressureEcOffsets();
    assert(names[0] == std::string("Inner_NW") && offs[0] == 0x0b);
    assert(names[7] == std::string("Outer_SE") && offs[7] == 0x12);
    const auto &nvlRefs = r8NvlPressureRefLines();
    assert(nvlRefs[0].percent == 100 && std::string(nvlRefs[0].label) == "Max Tight");
    assert(nvlRefs[1].percent == 75  && std::string(nvlRefs[1].label) == "High");
    assert(nvlRefs[2].percent == 50  && std::string(nvlRefs[2].label) == "Mid");
    assert(nvlRefs[3].percent == 25  && std::string(nvlRefs[3].label) == "Low");
    assert(nvlRefs[4].percent == 3   && std::string(nvlRefs[4].label) == "Loose");

    const auto &safeGrad = r8NvlPressureGradientStops(R8PanelPolicy::SafeHardwareWrite);
    const auto &legacyGrad = r8NvlPressureGradientStops(R8PanelPolicy::FaithfulElfReplay);
    assert(safeGrad[1].position == 0.25 && safeGrad[2].position == 0.50); // No duplicate 0.25!
    assert(legacyGrad[1].position == 0.25 && legacyGrad[2].position == 0.25);
    // SA-05 regression: default-constructed R8PressureGradientStop is deterministically zero-initialized.
    const R8PressureGradientStop defaultStop;
    assert(defaultStop.position == 0.0 && (defaultStop.color == R8RgbColor{0, 0, 0}));

    // 2. warmthColor boundary checks (0/25/75/100 vs old 0/24/64/100 + lighter(108))
    const R8RgbColor b0 = r8PressureWarmthBaseColor(0, true);
    const R8RgbColor b25 = r8PressureWarmthBaseColor(25, true);
    const R8RgbColor b75 = r8PressureWarmthBaseColor(75, true);
    const R8RgbColor b100 = r8PressureWarmthBaseColor(100, true);
    assert((b0 == R8RgbColor{0, 0, 255}));
    assert((b25 == R8RgbColor{0, 170, 255}));
    assert((b75 == R8RgbColor{240, 144, 153}));
    assert((b100 == R8RgbColor{255, 0, 0}));
    assert(r8PressureWarmthBaseColor(-10, true) == b0);
    assert(r8PressureWarmthBaseColor(150, true) == b100);
    // Midpoint 50: (0+240)/2=120, (170+144)/2=157, (255+153)/2=204
    assert((r8PressureWarmthBaseColor(50, true) == R8RgbColor{120, 157, 204}));
    // Old breakpoints: 24 -> C1, 64 -> C2
    assert((r8PressureWarmthBaseColor(24, false) == R8RgbColor{0, 170, 255}));
    assert((r8PressureWarmthBaseColor(64, false) == R8RgbColor{240, 144, 153}));
    // lighter(108) brightens saturated blue/red via HSV overflow desaturation: (20,20,255) & (255,20,20)
    const R8RgbColor l0 = r8PressureWarmthColor(0, true);
    const R8RgbColor l100 = r8PressureWarmthColor(100, true);
    assert(l0.b == 255 && l0.r == 20 && l0.g == 20);
    assert(l100.r == 255 && l100.g == 20 && l100.b == 20);

    // BUG-12 ELF parity: cvttsd2si(double(x) + double(y - x) * t) on decreasing channels
    // (val=37: (57,163,230) not (57,164,231); val=87: (247,74,79) not (247,75,80))
    assert((r8PressureWarmthBaseColor(37, true) == R8RgbColor{57, 163, 230}));
    assert((r8PressureWarmthBaseColor(87, true) == R8RgbColor{247, 74, 79}));
    assert((r8PressureWarmthColor(37, true) == R8RgbColor{62, 176, 248}));
    assert((r8PressureWarmthColor(87, true) == R8RgbColor{255, 88, 93}));
    // BUG-C4 Qt 5.15 centidegree hue quantization parity (242/242 exact across all breakpoints):
    assert((r8PressureWarmthColor(94, true) == R8RgbColor{255, 51, 52}));

    // 3. 8-sensor batching, zero OOB on idx >= 4, EC bank 2 0x0b..0x12 polling
    MockEcTransport ec;
    MockClock clk;
    clk.now = 100000;
    const std::array<std::uint8_t, 8> sampleBytes{{10, 25, 40, 55, 70, 85, 95, 120}};
    for (std::size_t i = 0; i < 8; ++i) {
        ec.ram[MockEcTransport::k(2, static_cast<std::uint8_t>(0x0b + i))] = sampleBytes[i];
    }

    R8NvlPressureEngine engine(500000); // 500 ms stale timeout
    // Out-of-range indices safely ignored
    assert(!engine.onSample(-1, 50));
    assert(!engine.onSample(8, 50));
    assert(!engine.onSample(99, 50));

    std::vector<std::pair<int, int>> emitted;
    const int rc = engine.pollOnce(ec, clk, nullptr, [&](int idx, int val) {
        emitted.push_back(std::make_pair(idx, val));
    });
    assert(rc == 0);
    assert(emitted.size() == 8);
    assert(engine.frame().flushCount == 1 && !engine.frame().stale);
    for (std::size_t i = 0; i < 8; ++i) {
        assert(emitted[i].first == static_cast<int>(i));
        assert(emitted[i].second == static_cast<int>(sampleBytes[i]));
        assert(engine.frame().barValues[i] == static_cast<int>(sampleBytes[i]));
        assert(engine.frame().displayValues[i] == static_cast<int>(sampleBytes[i]));
        assert(engine.frame().valid[i]);
    }

    // 4. Stale timeout clears values cleanly!
    assert(!engine.checkStale(599999));
    assert(!engine.frame().stale);
    assert(engine.checkStale(600000));
    assert(engine.frame().stale && engine.frame().lastError == -ETIMEDOUT);
    for (std::size_t i = 0; i < 8; ++i) {
        assert(engine.frame().barValues[i] == 0);
        assert(engine.frame().displayValues[i] == 0);
        assert(!engine.frame().valid[i]);
    }

    // Recovery on next successful poll
    clk.now = 700000;
    assert(engine.pollOnce(ec, clk) == 0);
    assert(!engine.frame().stale && engine.frame().displayValues[7] == 120);

    // 5. Unpopulated 0xFF sentinel in R8NvlPressureEngine::pollOnce & helper (NEVER rejects 120!)
    {
        const std::uint8_t allFf[8] = {0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
        const std::uint8_t sevenFfAnd120[8] = {0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 120u};
        const std::uint8_t allZero[8] = {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        assert(r8NvlPressureIsUnpopulatedSentinel(allFf));
        assert(!r8NvlPressureIsUnpopulatedSentinel(sevenFfAnd120));
        assert(!r8NvlPressureIsUnpopulatedSentinel(allZero));
        assert(!r8NvlPressureIsUnpopulatedSentinel(nullptr));

        for (std::size_t i = 0; i < 8; ++i) {
            ec.ram[MockEcTransport::k(2, static_cast<std::uint8_t>(0x0b + i))] = 0xFFu;
        }
        const std::uint64_t flushBefore = engine.frame().flushCount;
        std::vector<std::pair<int, int>> sentinelEmitted;
        const int sentRc = engine.pollOnce(ec, clk, nullptr, [&](int idx, int val) {
            sentinelEmitted.push_back(std::make_pair(idx, val));
        });
        assert(sentRc == -ENODEV);
        assert(sentinelEmitted.empty());
        assert(engine.frame().stale && engine.frame().lastError == -ENODEV);
        assert(engine.frame().flushCount == flushBefore);
        assert(engine.consecutiveErrors() == 1);
        for (std::size_t i = 0; i < 8; ++i) {
            assert(!engine.frame().valid[i]);
            assert(engine.frame().barValues[i] == 0);
            assert(engine.frame().displayValues[i] == 0);
        }

        // 7x 0xFF + 1x 120 MUST pass (never reject value 120!)
        ec.ram[MockEcTransport::k(2, static_cast<std::uint8_t>(0x0b + 7))] = 120u;
        assert(engine.pollOnce(ec, clk) == 0);
        assert(!engine.frame().stale && engine.frame().lastError == 0);
        assert(engine.frame().valid[7] && engine.frame().displayValues[7] == 120);
        assert(engine.consecutiveErrors() == 0);

        // Restore sampleBytes for subsequent checks
        for (std::size_t i = 0; i < 8; ++i) {
            ec.ram[MockEcTransport::k(2, static_cast<std::uint8_t>(0x0b + i))] = sampleBytes[i];
        }
    }

    // 6. EC fault during sweep immediately clears stale values & propagates error!
    ec.failReadAtCall = ec.readCalls + 5; // Fail on sensor 4
    const int errRc = engine.pollOnce(ec, clk);
    assert(errRc == -ETIMEDOUT);
    assert(engine.frame().stale && engine.frame().lastError == -ETIMEDOUT);
    assert(engine.frame().displayValues[0] == 0 && !engine.frame().valid[0]);
    assert(engine.consecutiveErrors() == 1);
    ec.failReadAtCall = -1;

    // 7. Cooperative cancellation returns -ECANCELED immediately!
    std::atomic<bool> cancel{true};
    assert(engine.pollOnce(ec, clk, &cancel) == -ECANCELED);
    assert(engine.waitPollInterval(clk, &cancel, 100000, 10000) == -ECANCELED);
    cancel.store(false);
    const unsigned beforeDelay = clk.delayCalls;
    assert(engine.waitPollInterval(clk, &cancel, 100000, 10000) == 0);
    assert(clk.delayCalls == beforeDelay + 10);

    // 8. Old 4-corner EC_FORCE_SENSOR bank 3 polynomial (5097855930341LL) + LED mode 0xa0
    const auto lowV = r8OldForceDecodeRaw16(0, 700, R8PanelPolicy::FaithfulElfReplay); // 700*3225=2257500 -> clamped 2400000
    assert(lowV.microvolts == 2400000 && lowV.millivolts == 2400 && lowV.barPercent == 100);
    assert(lowV.rawGfPerCm2 == 489630);
    const auto highV = r8OldForceDecodeRaw16(1, 1020, R8PanelPolicy::FaithfulElfReplay); // clamped 3200000
    assert(highV.microvolts == 3200000 && highV.millivolts == 3200 && highV.barPercent == 0);
    assert(highV.rawGfPerCm2 == 10584);
    // Vertex near 3.09 V (raw16=959 -> uV=3092775): negative (-1394) in FaithfulElfReplay, clamped 0 in Safe!
    const auto negReplay = r8OldForceDecodeRaw16(2, 959, R8PanelPolicy::FaithfulElfReplay);
    const auto negSafe = r8OldForceDecodeRaw16(2, 959, R8PanelPolicy::SafeHardwareWrite);
    assert(negReplay.rawGfPerCm2 == -1394 && negReplay.gfPerCm2 == -1394);
    assert(negSafe.rawGfPerCm2 == -1394 && negSafe.gfPerCm2 == 0);

    // Bank 3 big-endian read & bank 1 0xa0 LED mode
    ec.ram[MockEcTransport::k(3, 0x00)] = 0x02; ec.ram[MockEcTransport::k(3, 0x01)] = 0xbc; // 700
    ec.ram[MockEcTransport::k(3, 0x02)] = 0x03; ec.ram[MockEcTransport::k(3, 0x03)] = 0xfc; // 1020
    ec.ram[MockEcTransport::k(3, 0x0c)] = 0x03; ec.ram[MockEcTransport::k(3, 0x0d)] = 0xbf; // 959
    ec.ram[MockEcTransport::k(3, 0x26)] = 0x03; ec.ram[MockEcTransport::k(3, 0x27)] = 0x48; // 840 -> 2709000 uV
    assert(r8OldForceWriteLedMode(ec, R8OldForceLedMode::Disabled) == 0);
    assert(ec.ram[MockEcTransport::k(1, 0xa0)] == 3);
    const auto oldSafe = r8OldForceReadSnapshot(ec, R8PanelPolicy::SafeHardwareWrite);
    assert(oldSafe.error == 0 && oldSafe.ledMode == R8OldForceLedMode::Disabled);
    assert(oldSafe.corners[0].barPercent == 100 && oldSafe.corners[1].barPercent == 0 && oldSafe.corners[2].gfPerCm2 == 0);
    const auto oldReplay = r8OldForceReadSnapshot(ec, R8PanelPolicy::FaithfulElfReplay);
    assert(oldReplay.error == 0 && oldReplay.ledMode == R8OldForceLedMode::Brightness); // Replay clamps <= 2!
    assert(oldReplay.corners[2].gfPerCm2 < 0);

    // 9. Bank-3 all-0xFFFF floating sentinel in r8OldForceReadSnapshot:
    //    SafeHardwareWrite -> -ENODEV; FaithfulElfReplay -> verbatim replay; partial 0xFFFF -> passes!
    {
        MockEcTransport floatEc;
        static const std::uint8_t kHiOffs[4] = {0x00, 0x02, 0x0c, 0x26};
        for (int i = 0; i < 4; ++i) {
            floatEc.ram[MockEcTransport::k(3, kHiOffs[i])] = 0xFFu;
            floatEc.ram[MockEcTransport::k(3, static_cast<std::uint8_t>(kHiOffs[i] + 1u))] = 0xFFu;
        }
        floatEc.ram[MockEcTransport::k(1, 0xa0)] = 2u;

        const auto floatSafe = r8OldForceReadSnapshot(floatEc, R8PanelPolicy::SafeHardwareWrite);
        assert(floatSafe.error == -ENODEV);

        const auto floatReplay = r8OldForceReadSnapshot(floatEc, R8PanelPolicy::FaithfulElfReplay);
        assert(floatReplay.error == 0);
        assert(floatReplay.ledMode == R8OldForceLedMode::Brightness);
        for (int i = 0; i < 4; ++i) {
            assert(floatReplay.corners[static_cast<std::size_t>(i)].raw16 == 0xFFFFu);
            assert(floatReplay.corners[static_cast<std::size_t>(i)].millivolts == 3200);
            assert(floatReplay.corners[static_cast<std::size_t>(i)].gfPerCm2 == 10584);
        }

        // Changing even 1 corner away from 0xFFFF must succeed in SafeHardwareWrite!
        floatEc.ram[MockEcTransport::k(3, 0x26)] = 0x03u;
        floatEc.ram[MockEcTransport::k(3, 0x27)] = 0x48u; // 840
        const auto partialSafe = r8OldForceReadSnapshot(floatEc, R8PanelPolicy::SafeHardwareWrite);
        assert(partialSafe.error == 0);
        assert(partialSafe.corners[3].raw16 == 840u);
    }
}

void testOfflineCaptureRegistry() {
    using RegistryFn = PanelActionTable (*)();
    const RegistryFn fn = &r8NewPanelsActions;
    const PanelActionTable tbl = fn();
    assert(tbl.entries != nullptr && tbl.count == 8);

    // 1. GPT MB apply capture with overrides
    const PanelAction *gptAct = findPanelActionInTable(tbl, "gpt", "gpt-mb-apply");
    assert(gptAct != nullptr && gptAct->editable);
    {
        const std::string json =
            R"({"strix_halo":true,"policy":"safe","vrm2825":{"p0_5f":512,"p0_21":240},"ec_0x28":{"cmd_01":128,"cmd_02":0,"cmd_03":0},"button":"pushButton","edits":{"lineEdit_8":"-60","lineEdit_15":"1900"}})";
        const auto parsed = capture_json::Parser(json).parse();
        BoardPanelResult res;
        res.board = "gpt";
        res.action = "gpt-mb-apply";
        gptAct->decode(parsed, res, nullptr);
        assert(res.error == 0 && res.panel == "gpt_mb");
        bool sawDramA = false, saw1v8 = false;
        for (const auto &f : res.fields) {
            if (f.control == "label_50" && f.display == "-60" && f.raw == "0x86") sawDramA = true;
            if (f.control == "label_17" && f.display == "1900" && f.raw == "0x8a") saw1v8 = true;
        }
        assert(sawDramA && saw1v8);
    }

    // 2. NVL MB3 mode 3 & mode 0 captures + invalid mode rejection
    const PanelAction *nvlAct = findPanelActionInTable(tbl, "nvl", "nvl-mb3-mode3-apply");
    assert(nvlAct != nullptr && nvlAct->editable);
    {
        const std::string json =
            R"({"mode":3,"policy":"safe","vrm3701":{"p0_cf":2048,"p0_21":211,"p1_cf":2048,"p1_21":151},"aux":{"0x20_1":133,"0x20_2":133},"button":"pushButton","edits":{"lineEdit_16":"1150"}})";
        const auto parsed = capture_json::Parser(json).parse();
        BoardPanelResult res;
        res.board = "nvl";
        res.action = "nvl-mb3-mode3-apply";
        nvlAct->decode(parsed, res, nullptr);
        assert(res.panel == "nvl_mb3");
        bool sawVcore = false, sawGt = false, sawHidden25 = false;
        for (const auto &f : res.fields) {
            if (f.control == "label_8" && f.display == "1300") sawVcore = true;
            if (f.control == "label_34" && f.display == "1150") sawGt = true;
            if (f.control == "label_25" && f.display == "770" && !f.visible) sawHidden25 = true;
        }
        assert(sawVcore && sawGt && sawHidden25);
    }

    // 3. Mount Compass 8-sensor & Old 4-corner captures
    const PanelAction *nvlPressAct = findPanelActionInTable(tbl, "global", "nvl-pressure-chart");
    assert(nvlPressAct != nullptr && !nvlPressAct->editable);
    {
        const std::string json = R"({"ec_bank2_0x0b_0x12":[0,25,50,75,100,15,60,90]})";
        const auto parsed = capture_json::Parser(json).parse();
        BoardPanelResult res;
        res.board = "global";
        res.action = "nvl-pressure-chart";
        nvlPressAct->decode(parsed, res, nullptr);
        assert(res.panel == "NVLPressureChartWidget" && res.fields.size() == 8);
        assert(res.fields[0].control == "Inner_NW" && res.fields[0].display == "0%");
        assert(res.fields[7].control == "Outer_SE" && res.fields[7].display == "90%");
    }

    const PanelAction *oldPressAct = findPanelActionInTable(tbl, "global", "old-pressure-chart");
    assert(oldPressAct != nullptr && !oldPressAct->editable);
    {
        const std::string json = R"({"ec_bank3_raw16":[700,1020,959,840],"led_mode":3,"policy":"replay"})";
        const auto parsed = capture_json::Parser(json).parse();
        BoardPanelResult res;
        res.board = "global";
        res.action = "old-pressure-chart";
        oldPressAct->decode(parsed, res, nullptr);
        assert(res.panel == "PressureChartWidget" && res.fields.size() == 5);
        assert(res.fields[4].control == "led_mode" && res.fields[4].display == "2");
    }
}

} // namespace

int main() {
    testGptMbCore();
    testNvlMb3Core();
    testPressureChartCore();
    testOfflineCaptureRegistry();
    std::cout << "r8_new_panels core: 4 scenario groups passed\n";
    return 0;
}
