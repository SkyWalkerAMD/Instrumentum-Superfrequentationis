// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "board_panel_registry.h"
#include "bounded_json.h"
#include "r84_s01_rw_debug.h"
#include "r8_route_actions.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace octool::core;

namespace {

int gTestsPassed = 0;

class MockClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        ++delayCalls_;
        if (cancelAtCall_ > 0u && delayCalls_ >= cancelAtCall_) return -ECANCELED;
        now_ += us;
        return 0;
    }
    unsigned delayCalls() const { return delayCalls_; }
    void setCancelAtCall(unsigned n) { cancelAtCall_ = n; }
    void reset() { now_ = 0u; delayCalls_ = 0u; cancelAtCall_ = 0u; }

private:
    std::uint64_t now_ = 0u;
    unsigned delayCalls_ = 0u;
    unsigned cancelAtCall_ = 0u;
};

struct MsrLogEntry {
    bool write;
    unsigned cpu;
    std::uint32_t reg;
    std::uint64_t value;
};

struct IoLogEntry {
    bool write;
    std::uint16_t port;
    int width;
    std::uint32_t value;
};

struct PciLogEntry {
    bool write;
    unsigned bus, dev, fn;
    std::uint16_t off;
    int width;
    std::uint32_t value;
};

struct MemLogEntry {
    bool write;
    std::uint64_t phys;
    int width;
    std::uint64_t value;
};

class MockLowLevelBus final : public R8LowLevelBus {
public:
    MockClock clk;
    int forceIoReadErr = 0;
    int forceIoWriteErr = 0;
    int forcePciReadErr = 0;
    int forcePciWriteErr = 0;
    int forceMemReadErr = 0;
    int forceMemWriteErr = 0;
    int forceMsrReadErr = 0;
    int forceMsrWriteErr = 0;

    std::map<std::uint64_t, int> msrReadErrByKey;
    std::map<std::uint64_t, int> msrWriteErrByKey;
    std::map<std::uint64_t, std::uint64_t> msrRegs;
    std::map<std::uint64_t, std::vector<std::uint64_t>> msrReadSeq;
    std::map<std::uint64_t, std::size_t> msrReadSeqIdx;

    std::map<std::uint16_t, std::uint32_t> ioRegs;
    std::map<std::uint16_t, std::vector<std::uint32_t>> ioReadSeq;
    std::map<std::uint16_t, std::size_t> ioReadSeqIdx;

    std::map<std::uint64_t, std::uint32_t> pciRegs;
    std::map<std::uint64_t, std::vector<std::uint32_t>> pciReadSeq;
    std::map<std::uint64_t, std::size_t> pciReadSeqIdx;

    std::map<std::uint64_t, std::uint64_t> memRegs;

    // Optional ACPI EC 0x66/0x62 hardware emulator for R84BoundedEcPortAdapter tests.
    bool emulateEc66 = false;
    bool ecStuckIbf = false;
    bool ecStuckNoObf = false;
    std::uint8_t ecCurrentBank = 0u;
    std::uint8_t ecState = 0u; // 0=idle, 1=read-wait-off, 2=write-wait-off, 3=write-wait-val
    std::uint8_t ecPendingOff = 0u;
    std::uint8_t ecPendingReadVal = 0u;
    bool ecObfReady = false;
    std::map<std::uint16_t, std::uint8_t> ecRam;

    std::vector<MsrLogEntry> msrLog;
    std::vector<IoLogEntry> ioLog;
    std::vector<PciLogEntry> pciLog;
    std::vector<MemLogEntry> memLog;

    static std::uint64_t msrKey(unsigned cpu, std::uint32_t reg) {
        return (static_cast<std::uint64_t>(cpu) << 32u) | reg;
    }

    static std::uint64_t pciKey(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off) {
        return (static_cast<std::uint64_t>(bus & 0xFFu) << 32u) |
               (static_cast<std::uint64_t>(dev & 0x1Fu) << 24u) |
               (static_cast<std::uint64_t>(fn & 0x07u) << 16u) |
               static_cast<std::uint64_t>(off);
    }

    int checkpoint() const override { return 0; }

    int ioRead(std::uint16_t port, int width, std::uint32_t &out) override {
        out = 0u;
        if (forceIoReadErr != 0) {
            ioLog.push_back(IoLogEntry{false, port, width, 0u});
            return forceIoReadErr;
        }
        if (emulateEc66 && (port == 0x66u || port == 0x62u)) {
            if (port == 0x66u) {
                if (ecStuckIbf) out = 0x02u;
                else if (ecStuckNoObf) out = 0x00u;
                else out = ecObfReady ? 0x01u : 0x00u;
            } else {
                out = ecPendingReadVal;
                ecObfReady = false;
            }
            ioLog.push_back(IoLogEntry{false, port, width, out});
            return 0;
        }
        const auto sit = ioReadSeq.find(port);
        if (sit != ioReadSeq.end() && !sit->second.empty()) {
            std::size_t &idx = ioReadSeqIdx[port];
            out = sit->second[idx < sit->second.size() ? idx : (sit->second.size() - 1u)];
            if (idx + 1u < sit->second.size()) ++idx;
        } else {
            const auto it = ioRegs.find(port);
            if (it != ioRegs.end()) out = it->second;
        }
        if (width == 1) out &= 0xFFu;
        else if (width == 2) out &= 0xFFFFu;
        ioLog.push_back(IoLogEntry{false, port, width, out});
        return 0;
    }

    int ioWrite(std::uint16_t port, int width, std::uint32_t value) override {
        if (width == 1) value &= 0xFFu;
        else if (width == 2) value &= 0xFFFFu;
        ioLog.push_back(IoLogEntry{true, port, width, value});
        if (forceIoWriteErr != 0) return forceIoWriteErr;
        if (emulateEc66 && (port == 0x66u || port == 0x62u)) {
            const std::uint8_t b = static_cast<std::uint8_t>(value & 0xFFu);
            if (port == 0x66u) {
                if (b == 0x80u) ecState = 1u;
                else if (b == 0x81u) ecState = 2u;
                else ecState = 0u;
            } else {
                if (ecState == 1u) {
                    const std::uint16_t key = static_cast<std::uint16_t>(
                        (static_cast<unsigned>(ecCurrentBank) << 8u) | b);
                    const auto it = ecRam.find(key);
                    ecPendingReadVal = (it != ecRam.end()) ? it->second : 0u;
                    ecObfReady = !ecStuckNoObf;
                    ecState = 0u;
                } else if (ecState == 2u) {
                    ecPendingOff = b;
                    ecState = 3u;
                } else if (ecState == 3u) {
                    if (ecPendingOff == 0xFFu) {
                        ecCurrentBank = b;
                    } else {
                        const std::uint16_t key = static_cast<std::uint16_t>(
                            (static_cast<unsigned>(ecCurrentBank) << 8u) | ecPendingOff);
                        ecRam[key] = b;
                    }
                    ecState = 0u;
                }
            }
            return 0;
        }
        ioRegs[port] = value;
        return 0;
    }

    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0u; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }

    int memRead(std::uint64_t phys, int width, std::uint64_t &out) override {
        out = 0u;
        if (forceMemReadErr != 0) {
            memLog.push_back(MemLogEntry{false, phys, width, 0u});
            return forceMemReadErr;
        }
        const auto it = memRegs.find(phys);
        if (it != memRegs.end()) out = it->second;
        if (width == 4) out &= 0xFFFFFFFFu;
        memLog.push_back(MemLogEntry{false, phys, width, out});
        return 0;
    }

    int memWrite(std::uint64_t phys, int width, std::uint64_t value) override {
        if (width == 4) value &= 0xFFFFFFFFu;
        memLog.push_back(MemLogEntry{true, phys, width, value});
        if (forceMemWriteErr != 0) return forceMemWriteErr;
        memRegs[phys] = value;
        return 0;
    }

    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int width, std::uint32_t &out) override {
        out = 0u;
        const std::uint64_t key = pciKey(bus, dev, fn, off);
        if (forcePciReadErr != 0) {
            pciLog.push_back(PciLogEntry{false, bus, dev, fn, off, width, 0u});
            return forcePciReadErr;
        }
        const auto sit = pciReadSeq.find(key);
        if (sit != pciReadSeq.end() && !sit->second.empty()) {
            std::size_t &idx = pciReadSeqIdx[key];
            out = sit->second[idx < sit->second.size() ? idx : (sit->second.size() - 1u)];
            if (idx + 1u < sit->second.size()) ++idx;
        } else {
            const auto it = pciRegs.find(key);
            if (it != pciRegs.end()) out = it->second;
        }
        pciLog.push_back(PciLogEntry{false, bus, dev, fn, off, width, out});
        return 0;
    }

    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int width, std::uint32_t value) override {
        pciLog.push_back(PciLogEntry{true, bus, dev, fn, off, width, value});
        if (forcePciWriteErr != 0) return forcePciWriteErr;
        pciRegs[pciKey(bus, dev, fn, off)] = value;
        return 0;
    }

    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        out = 0xDEADBEEFCAFEBABEULL; // Poisoned initial value to catch uninitialized-leak bugs
        const std::uint64_t key = msrKey(cpu, reg);
        if (forceMsrReadErr != 0) {
            msrLog.push_back(MsrLogEntry{false, cpu, reg, 0u});
            return forceMsrReadErr;
        }
        const auto eit = msrReadErrByKey.find(key);
        if (eit != msrReadErrByKey.end() && eit->second != 0) {
            msrLog.push_back(MsrLogEntry{false, cpu, reg, 0u});
            return eit->second;
        }
        const auto sit = msrReadSeq.find(key);
        if (sit != msrReadSeq.end() && !sit->second.empty()) {
            std::size_t &idx = msrReadSeqIdx[key];
            out = sit->second[idx < sit->second.size() ? idx : (sit->second.size() - 1u)];
            if (idx + 1u < sit->second.size()) ++idx;
        } else {
            const auto it = msrRegs.find(key);
            out = (it != msrRegs.end()) ? it->second : 0u;
        }
        msrLog.push_back(MsrLogEntry{false, cpu, reg, out});
        return 0;
    }

    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        msrLog.push_back(MsrLogEntry{true, cpu, reg, value});
        if (forceMsrWriteErr != 0) return forceMsrWriteErr;
        const std::uint64_t key = msrKey(cpu, reg);
        const auto eit = msrWriteErrByKey.find(key);
        if (eit != msrWriteErrByKey.end() && eit->second != 0) return eit->second;
        msrRegs[key] = value;
        return 0;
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
    R8Clock &clock() override { return clk; }
};

class MockPciSysfsTransport final : public R8SysfsTransport {
public:
    std::vector<MockPciSysfsDevice> devices;
    int listErr = 0;
    unsigned listCalls = 0u;

    int listPciDevices(std::vector<MockPciSysfsDevice> &out) override {
        ++listCalls;
        out.clear();
        if (listErr != 0) return listErr;
        out = devices;
        return 0;
    }

    int writeSysfs(const std::string &, const std::string &) override {
        return -EPERM;
    }
};

class MockEcTransport final : public R8EcTransport {
public:
    std::map<std::uint16_t, std::uint8_t> ram;
    std::vector<std::pair<std::uint8_t, std::uint8_t>> readLog;
    std::vector<std::pair<std::uint8_t, std::uint8_t>> writeLog;
    int failStopErr = 0;
    int failStartErr = 0;
    int failReadAtOffset = -1;
    int failReadErr = -ETIMEDOUT;
    int failWriteErr = 0;
    unsigned stopCalls = 0u;
    unsigned startCalls = 0u;
    int activeStopDepth = 0;

    static std::uint16_t key(std::uint8_t bank, std::uint8_t off) {
        return static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | off);
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        readLog.emplace_back(bank, offset);
        if (failReadAtOffset >= 0 && static_cast<int>(offset) == failReadAtOffset) {
            out = 0u;
            return failReadErr;
        }
        const auto it = ram.find(key(bank, offset));
        out = (it != ram.end()) ? it->second : 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        writeLog.emplace_back(bank, offset);
        if (failWriteErr != 0) return failWriteErr;
        ram[key(bank, offset)] = value;
        return 0;
    }
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        std::uint8_t lo = 0, hi = 0;
        int rc = readEcRamByte(bank, offset, lo);
        if (rc != 0) return rc;
        rc = readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), hi);
        if (rc != 0) return rc;
        out = static_cast<std::uint16_t>(lo | (static_cast<std::uint16_t>(hi) << 8u));
        return 0;
    }
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        int rc = writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xFFu));
        if (rc != 0) return rc;
        return writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u),
                              static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
    }
    int stopEc() override {
        ++stopCalls;
        if (failStopErr != 0) return failStopErr;
        ++activeStopDepth;
        return 0;
    }
    int startEc() override {
        ++startCalls;
        if (activeStopDepth > 0) --activeStopDepth;
        return failStartErr;
    }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOSYS; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOSYS; }
};

// ---------------------------------------------------------------------------
// Test 1: Strict Hex Parsing vs Legacy Qt Witness Parser
// ---------------------------------------------------------------------------
void testHexParsers() {
    std::uint64_t val = 0;
    assert(r84ParseHexStrict("1A0", val, 0xFFFFFFFFu) == 0 && val == 0x1A0u);
    assert(r84ParseHexStrict("  0x00ff  ", val, 0xFFu) == 0 && val == 0xFFu);
    assert(r84ParseHexStrict("0X8000000000000000", val, 0xFFFFFFFFFFFFFFFFULL) == 0);
    assert(val == 0x8000000000000000ULL);
    assert(r84ParseHexStrict("FFFFFFFFFFFFFFFF", val, 0xFFFFFFFFFFFFFFFFULL) == 0);
    assert(val == 0xFFFFFFFFFFFFFFFFULL);

    // Reject empty, garbage, signs, bare prefix, overflow.
    assert(r84ParseHexStrict("", val, 0xFFu) == -EINVAL);
    assert(r84ParseHexStrict("   ", val, 0xFFu) == -EINVAL);
    assert(r84ParseHexStrict("0x", val, 0xFFu) == -EINVAL);
    assert(r84ParseHexStrict("-1", val, 0xFFu) == -EINVAL);
    assert(r84ParseHexStrict("+1", val, 0xFFu) == -EINVAL);
    assert(r84ParseHexStrict("10G", val, 0xFFFFu) == -EINVAL);
    assert(r84ParseHexStrict("100", val, 0xFFu) == -ERANGE);
    assert(r84ParseHexStrict("10000000000000000", val, 0xFFFFFFFFFFFFFFFFULL) == -ERANGE);

    // Legacy Qt signed64 witness fails for >= 0x8000000000000000 -> 0.
    bool ok = true;
    assert(r84ParseHexLegacyQt("8000000000000000", true, ok) == 0u && !ok);
    assert(r84ParseHexLegacyQt("8000000000000000", false, ok) == 0x8000000000000000ULL && ok);
    assert(r84ParseHexLegacyQt("not_hex", false, ok) == 0u && !ok);

    assert(r84FormatHexUpper(0x1Au, 4u) == "001A");
    assert(r84FormatHexLowerUnpadded(0x0u) == "0");
    assert(r84FormatHexLowerUnpadded(0x1Fu) == "1f");
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 2: rw_msr (Off-by-+2 fix, duplicate timer fix, filtering, errors)
// ---------------------------------------------------------------------------
void testRwMsr() {
    MockLowLevelBus bus;
    const std::vector<unsigned> logicalIds = {0u, 2u, 4u, 6u}; // 4 HT physical cores
    bus.msrRegs[MockLowLevelBus::msrKey(0u, 0x1A0u)] = 0x0000000011111111ULL;
    bus.msrRegs[MockLowLevelBus::msrKey(2u, 0x1A0u)] = 0x0000000122222222ULL;
    bus.msrRegs[MockLowLevelBus::msrKey(4u, 0x1A0u)] = 0x0000000233333333ULL;
    bus.msrRegs[MockLowLevelBus::msrKey(6u, 0x1A0u)] = 0x0000000344444444ULL;

    // SafeHardwareWrite:
    R84RwMsrController safe(bus, logicalIds, R84S01Mode::SafeHardwareWrite);
    assert(std::string(safe.windowTitle()) == "RW MSR");
    assert(R84RwMsrController::kPollIntervalMs == 500u);
    const std::vector<std::string> items = safe.comboItems();
    assert(items.size() == 5u && items[0] == "All" && items[1] == "0" && items[4] == "3");

    // Empty read/write dialogs
    const R84S01Status emptyRd = safe.startRead("");
    assert(emptyRd.error == -EINVAL && emptyRd.showsDialog && emptyRd.dialogText == "Nothing to Read!");
    const R84RwMsrWriteResult emptyWr = safe.write("1A0", "", "1");
    assert(emptyWr.status.error == -EINVAL && emptyWr.status.dialogText == "Nothing to Write!");

    // Invalid hex rejected strictly
    assert(safe.startRead("ZZZZ").error == -EINVAL);
    assert(safe.startRead("100000000").error == -ERANGE);

    // Duplicate timer connect guard: multiple startRead calls keep activeTimerConnections == 1!
    assert(safe.startRead("1A0", 2).error == 0);
    assert(safe.startRead("1A0", 2).error == 0);
    assert(safe.startRead("1A0", 2).error == 0);
    assert(safe.activeTimerConnections() == 1u);
    assert(!safe.duplicateTimerConnectWitnessed());

    // Single-core read (Core 1 -> comboIndex 2 -> logical CPU 2):
    // MUST read ONLY 1 core AND auto-fill Core 1's exact EDX/EAX (NOT Core 3!).
    bus.msrLog.clear();
    const R84RwMsrRefreshResult rCore1 = safe.refresh(2);
    assert(rCore1.status.error == 0);
    assert(rCore1.coresReadCount == 1u);
    assert(bus.msrLog.size() == 1u && bus.msrLog[0].cpu == 2u);
    assert(rCore1.autoFilled);
    assert(rCore1.autoFillSourceCore == 1);
    assert(rCore1.autoFillEdxHex == "00000001");
    assert(rCore1.autoFillEaxHex == "22222222");
    assert(!safe.firstFillPending());

    // Core 2 (comboIndex 3, one of the last 2 cores where legacy ELF stuck first_fill forever!)
    assert(safe.startRead("1A0", 3).error == 0);
    const R84RwMsrRefreshResult rCore2 = safe.refresh(3);
    assert(rCore2.status.error == 0 && rCore2.coresReadCount == 1u);
    assert(rCore2.autoFilled && rCore2.autoFillSourceCore == 2);
    assert(rCore2.autoFillEdxHex == "00000002" && rCore2.autoFillEaxHex == "33333333");
    assert(!safe.firstFillPending());

    // Per-core kernel error handling: fail logical CPU 4 with -EIO (must zero output, not auto-fill)
    bus.msrReadErrByKey[MockLowLevelBus::msrKey(4u, 0x1A0u)] = -EIO;
    assert(safe.startRead("1A0", 0).error == 0);
    const R84RwMsrRefreshResult rAllErr = safe.refresh(0);
    assert(rAllErr.status.error == -EIO);
    assert(rAllErr.coresReadCount == 4u && rAllErr.readings.size() == 4u);
    assert(rAllErr.readings[2].error == -EIO);
    assert(rAllErr.readings[2].eax == 0u && rAllErr.readings[2].edx == 0u); // zeroed, no poison leak!
    assert(rAllErr.autoFilled && rAllErr.autoFillSourceCore == 0); // Core 0 succeeded
    assert(safe.startRead("1A0", 3).error == 0);
    const R84RwMsrRefreshResult rFailSingle = safe.refresh(3);
    assert(rFailSingle.status.error == -EIO && !rFailSingle.autoFilled);
    bus.msrReadErrByKey.clear();

    // Write single core vs all cores + error propagation
    bus.msrLog.clear();
    const R84RwMsrWriteResult wrOne = safe.write("1A0", "0000000A", "BEEF0001", 2);
    assert(wrOne.status.error == 0 && wrOne.coresWritten == 1u);
    assert(wrOne.status.dialogTitle == "Write" && wrOne.status.dialogText == "Applied!");
    assert(bus.msrRegs[MockLowLevelBus::msrKey(2u, 0x1A0u)] == 0x0000000ABEEF0001ULL);

    const R84RwMsrWriteResult wrAll = safe.write("1A0", "0000000B", "CAFE0002", 0);
    assert(wrAll.status.error == 0 && wrAll.coresWritten == 4u);
    assert(bus.msrRegs[MockLowLevelBus::msrKey(6u, 0x1A0u)] == 0x0000000BCAFE0002ULL);

    bus.msrWriteErrByKey[MockLowLevelBus::msrKey(4u, 0x1A0u)] = -EACCES;
    const R84RwMsrWriteResult wrErr = safe.write("1A0", "0", "1", 0);
    assert(wrErr.status.error == -EACCES && wrErr.firstBusError == -EACCES);
    assert(wrErr.status.dialogTitle == "Error");
    bus.msrWriteErrByKey.clear();

    safe.close();
    assert(!safe.pollingActive() && safe.activeTimerConnections() == 0u);

    // Mutation/Replay contrast: FaithfulElfReplay witnesses BOTH off-by-+2 auto-fill,
    // stuck first_fill on last 2 cores, unfiltered all-core read, and duplicate timer connect!
    bus.msrRegs[MockLowLevelBus::msrKey(0u, 0x1A0u)] = 0x0000000011111111ULL;
    bus.msrRegs[MockLowLevelBus::msrKey(2u, 0x1A0u)] = 0x0000000122222222ULL;
    bus.msrRegs[MockLowLevelBus::msrKey(4u, 0x1A0u)] = 0x0000000233333333ULL;
    bus.msrRegs[MockLowLevelBus::msrKey(6u, 0x1A0u)] = 0x0000000344444444ULL;
    R84RwMsrController replay(bus, logicalIds, R84S01Mode::FaithfulElfReplay);
    assert(replay.startRead("1A0", 2).error == 0);
    assert(replay.startRead("1A0", 2).error == 0);
    assert(replay.activeTimerConnections() == 2u && replay.duplicateTimerConnectWitnessed());
    const R84RwMsrRefreshResult repCore1 = replay.refresh(2);
    assert(repCore1.coresReadCount == 4u && repCore1.legacyUnfilteredReadWitnessed);
    assert(repCore1.autoFilled && repCore1.autoFillSourceCore == 3); // Core 1 got Core 3 (+2 bug)!
    assert(repCore1.autoFillEaxHex == "44444444" && repCore1.legacyAutoFillShiftWitnessed);

    assert(replay.startRead("1A0", 3).error == 0);
    const R84RwMsrRefreshResult repCore2 = replay.refresh(3);
    assert(!repCore2.autoFilled && repCore2.legacyFirstFillStuckWitnessed && replay.firstFillPending());

    // Empty topology fails cleanly
    R84RwMsrController emptyCpu(bus, std::vector<unsigned>(), R84S01Mode::SafeHardwareWrite);
    assert(emptyCpu.startRead("1A0").error == -ENODEV);
    assert(emptyCpu.refresh(0).status.error == -ENODEV);
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 3: rw_ioport (Speculative 256-port hazard, 16-bit wrap, dup connect)
// ---------------------------------------------------------------------------
void testRwIoPort() {
    MockLowLevelBus bus;
    bus.ioRegs[0x0080u] = 0x1234u;
    bus.ioRegs[0x0081u] = 0xAAu;
    bus.ioRegs[0x0066u] = 0x00u;

    // Safe default: single-port read ONLY (zero speculative 256-port scan!).
    R84RwIoPortController safe(bus);
    assert(std::string(safe.windowTitle()) == "RW IOPort");
    assert(safe.startRead("").error == -EINVAL);
    assert(safe.startRead("80", R84IoWidth::Word).error == 0);
    assert(safe.startRead("80", R84IoWidth::Word).error == 0);
    assert(safe.activeTimerConnections() == 1u && !safe.duplicateTimerConnectWitnessed());

    bus.ioLog.clear();
    const R84RwIoPortRefreshResult rSingle = safe.refresh(R84IoWidth::Word);
    assert(rSingle.status.error == 0);
    assert(rSingle.portsReadCount == 1u);
    assert(bus.ioLog.size() == 1u && bus.ioLog[0].port == 0x0080u && bus.ioLog[0].width == 2);
    assert(rSingle.autoFilled && rSingle.autoFillValueHex == "1234");
    assert(!rSingle.legacySpeculativeScanWitnessed);

    // Word mode rejects 0xFFFF (crosses 16-bit boundary)
    assert(safe.startRead("FFFF", R84IoWidth::Word).error == -ERANGE);
    assert(safe.write("FFFF", "1234", R84IoWidth::Word).status.error == -ERANGE);
    // Byte mode allows 0xFFFF single port
    assert(safe.startRead("FFFF", R84IoWidth::Byte).error == 0);

    // Explicit opt-in 256-port scan: rejects > 0xFF00 with ZERO bus reads!
    safe.setAllowRangeScan256(true);
    bus.ioLog.clear();
    assert(safe.startRead("FF01", R84IoWidth::Byte).error == -ERANGE);
    assert(safe.startRead("FF80", R84IoWidth::Word).error == -ERANGE);
    assert(bus.ioLog.empty());

    // Valid opt-in 256-port scan at 0xFF00 (covers 0xFF00..0xFFFF without wrap)
    bus.ioRegs[0xFF00u] = 0x5Au;
    assert(safe.startRead("FF00", R84IoWidth::Byte).error == 0);
    const R84RwIoPortRefreshResult rScanB = safe.refresh(R84IoWidth::Byte);
    assert(rScanB.status.error == 0 && rScanB.portsReadCount == 256u);
    assert(rScanB.autoFillValueHex == "5A");

    assert(safe.startRead("FF00", R84IoWidth::Word).error == 0);
    const R84RwIoPortRefreshResult rScanW = safe.refresh(R84IoWidth::Word);
    assert(rScanW.status.error == 0 && rScanW.portsReadCount == 128u);
    assert(rScanW.formattedDump.find("0100 0302 0504 0706 0908 0B0A 0D0C 0F0E") != std::string::npos);

    // Write width validation & error propagation
    assert(safe.write("80", "100", R84IoWidth::Byte).status.error == -ERANGE);
    assert(safe.write("80", "10000", R84IoWidth::Word).status.error == -ERANGE);
    const R84RwIoPortWriteResult wOk = safe.write("80", "AB", R84IoWidth::Byte);
    assert(wOk.status.error == 0 && wOk.port == 0x80u && wOk.value == 0xABu);
    assert(wOk.status.dialogText == "Applied!");
    bus.forceIoWriteErr = -EPERM;
    const R84RwIoPortWriteResult wFail = safe.write("80", "CD", R84IoWidth::Byte);
    assert(wFail.status.error == -EPERM && wFail.status.dialogTitle == "Error");
    bus.forceIoWriteErr = 0;
    safe.close();
    assert(!safe.pollingActive() && safe.activeTimerConnections() == 0u);

    // Mutation/Replay contrast: speculative 256-port scan + 16-bit wrap + duplicate connect!
    R84RwIoPortConfig repCfg;
    repCfg.mode = R84S01Mode::FaithfulElfReplay;
    R84RwIoPortController replay(bus, repCfg);
    assert(replay.startRead("FF80", R84IoWidth::Byte).error == 0);
    assert(replay.startRead("FF80", R84IoWidth::Byte).error == 0);
    assert(replay.duplicateTimerConnectWitnessed() && replay.activeTimerConnections() == 2u);
    bus.ioLog.clear();
    const R84RwIoPortRefreshResult repScan = replay.refresh(R84IoWidth::Byte);
    assert(repScan.portsReadCount == 256u);
    assert(repScan.legacySpeculativeScanWitnessed && repScan.legacyWraparoundWitnessed);
    // Confirm port wrapped past 0xFFFF to 0x0000 (offset 0x80)
    assert(bus.ioLog[0x80u].port == 0x0000u);
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 4: rw_pci (Empty pciList.at(-1) crash, trailing \n, extended bounds)
// ---------------------------------------------------------------------------
void testRwPci() {
    MockLowLevelBus bus;

    // Empty PCI device list: SafeHardwareWrite MUST NOT throw std::out_of_range!
    R84RwPciController emptySafe(bus, std::vector<R84PciDeviceEntry>());
    assert(!emptySafe.pollingActive());
    const R84RwPciRefreshResult eRef = emptySafe.refresh(-1);
    assert(eRef.status.error == -ENODEV && !eRef.legacyEmptyIndexFaultWitnessed);
    const R84RwPciWriteResult eWr = emptySafe.write(-1, "04", "00000007");
    assert(eWr.status.error == -ENODEV);

    // Replay mode witnesses empty-index fault cleanly (no crash)
    R84RwPciConfig repCfg;
    repCfg.mode = R84S01Mode::FaithfulElfReplay;
    R84RwPciController emptyReplay(bus, std::vector<R84PciDeviceEntry>(), repCfg);
    const R84RwPciRefreshResult eRep = emptyReplay.refresh(-1);
    assert(eRep.status.error == -ERANGE && eRep.legacyEmptyIndexFaultWitnessed);

    // Populated PCI list: trailing '\n' fix & legacy 256B vs extended 4KB bounds
    R84PciDeviceEntry dev0;
    dev0.bus = 0u;
    dev0.device = 30u;
    dev0.function = 1u;
    dev0.vendorId = 0x8086u;
    dev0.deviceId = 0x3258u;
    assert(dev0.packedBdf() == ((0u << 8u) | (30u << 3u) | 1u));
    std::vector<R84PciDeviceEntry> devs(1u, dev0);

    bus.pciRegs[MockLowLevelBus::pciKey(0u, 30u, 1u, 0x00u)] = 0x32588086u;
    bus.pciRegs[MockLowLevelBus::pciKey(0u, 30u, 1u, 0x194u)] = 0x00000042u;

    R84RwPciController safeLegacy(bus, devs);
    const std::vector<std::string> safeItems = safeLegacy.comboItems();
    assert(safeItems.size() == 1u);
    assert(safeItems[0] == "Bus 0x00,Dev 0x1E,func 0x1,VID 0x8086,DID 0x3258");
    assert(safeItems[0].back() != '\n'); // Trailing '\n' removed!

    const R84RwPciRefreshResult r256 = safeLegacy.refresh(0);
    assert(r256.status.error == 0 && r256.dwordsRead == 64u && r256.dwords[0] == 0x32588086u);
    assert(r256.formattedDump.find("03020100 07060504 0B0A0908 0F0E0D0C") != std::string::npos);

    // Legacy 256B rejects >= 0x100 and unaligned offsets
    assert(safeLegacy.write(0, "100", "12345678").status.error == -ERANGE);
    assert(safeLegacy.write(0, "02", "12345678").status.error == -EINVAL);
    assert(safeLegacy.refresh(0, 0x100u).status.error == -ERANGE);
    assert(safeLegacy.write(0, "FC", "A5A5A5A5").status.error == 0);
    assert(bus.pciRegs[MockLowLevelBus::pciKey(0u, 30u, 1u, 0xFCu)] == 0xA5A5A5A5u);

    // Extended 4KB ECAM mode allows 0x100..0xFFC aligned and rejects >= 0x1000 / unaligned
    R84RwPciConfig extCfg;
    extCfg.allowExtendedConfig4k = true;
    R84RwPciController safeExt(bus, devs, extCfg);
    const R84RwPciRefreshResult rExt = safeExt.refresh(0, 0x100u);
    assert(rExt.status.error == 0 && rExt.dwordsRead == 64u);
    assert(rExt.dwords[(0x194u - 0x100u) / 4u] == 0x00000042u);
    assert(safeExt.write(0, "FFC", "CAFEBABE").status.error == 0);
    assert(bus.pciRegs[MockLowLevelBus::pciKey(0u, 30u, 1u, 0xFFCu)] == 0xCAFEBABEu);
    assert(safeExt.write(0, "1000", "1").status.error == -ERANGE);
    assert(safeExt.write(0, "192", "1").status.error == -EINVAL);
    safeExt.close();
    assert(!safeExt.pollingActive());

    // Replay mode witnesses trailing '\n' and uint8_t offset truncation
    R84RwPciController repPci(bus, devs, repCfg);
    assert(repPci.comboItems()[0].back() == '\n');
    const R84RwPciWriteResult repTrunc = repPci.write(0, "194", "11223344");
    assert(repTrunc.legacyOffsetTruncatedWitnessed && repTrunc.offset == 0x94u);
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 5: rw_memory (CRITICAL phys-0x0 hazard & 64-bit upper-32 truncation)
// ---------------------------------------------------------------------------
void testRwMemory() {
    MockLowLevelBus bus;
    const std::uint64_t mchbar = 0x00000000FED10000ULL;
    bus.memRegs[mchbar] = 0x13572468u;

    R84RwMemoryController safe(bus);
    assert(std::string(safe.windowTitle()) == "RW Memory");

    // Physical 0x0 read/write blocked by default
    assert(safe.startRead("0").error == -EACCES);
    assert(safe.write("0", "1234").status.error == -EACCES);
    assert(bus.memLog.empty());

    // Read & auto-fill at valid base
    assert(safe.startRead("FED10000").error == 0);
    const R84RwMemoryRefreshResult rRef = safe.refresh();
    assert(rRef.status.error == 0 && rRef.dwordsRead == 64u && rRef.dwords[0] == 0x13572468u);
    assert(rRef.autoFilled && rRef.autoFillValueHex == "13572468");

    // CRITICAL FIX 1: 32-bit write composes base + offset and NEVER writes phys 0x0!
    bus.memLog.clear();
    const R84RwMemoryWriteResult w32 = safe.write("FED10000", "DEADBEEF", "40", 0);
    assert(w32.status.error == 0);
    assert(w32.writtenPhysAddress == 0xFED10040ULL);
    assert(w32.writtenWidth == 4 && w32.writtenValue == 0xDEADBEEFULL);
    assert(!w32.legacyPhysZeroHazardWitnessed && !w32.legacyUpper32TruncatedWitnessed);
    assert(bus.memLog.size() == 1u);
    assert(bus.memLog[0].phys == 0xFED10040ULL && bus.memLog[0].width == 4);
    assert(bus.memRegs.count(0u) == 0u); // Physical 0x0 untouched!

    // CRITICAL FIX 2: 64-bit write preserves ALL 64 bits (NO upper-32 truncation!)
    bus.memLog.clear();
    const R84RwMemoryWriteResult w64 = safe.write("FED10000", "1122334455667788", "8", 0);
    assert(w64.status.error == 0);
    assert(w64.writtenPhysAddress == 0xFED10008ULL);
    assert(w64.writtenWidth == 8 && w64.writtenValue == 0x1122334455667788ULL);
    assert(bus.memRegs[0xFED10008ULL] == 0x1122334455667788ULL);
    assert(bus.memRegs.count(0u) == 0u);

    // High-bit 64-bit physical address (>= 0x8000000000000000) succeeds in Safe Mode!
    const R84RwMemoryWriteResult wHigh = safe.write("80000000FED10000", "AABBCCDD", "0", 4);
    assert(wHigh.status.error == 0 && wHigh.writtenPhysAddress == 0x80000000FED10000ULL);
    assert(bus.memRegs[0x80000000FED10000ULL] == 0xAABBCCDDU);

    // Bounds & alignment checks
    assert(safe.write("FFFFFFFFFFFFFFF0", "1", "20", 4).status.error == -ERANGE); // base+off overflow
    assert(safe.write("FED10002", "1234", "0", 4).status.error == -EINVAL);      // unaligned 32-bit
    assert(safe.write("FED10004", "1122334455667788", "0", 8).status.error == -EINVAL); // unaligned 64-bit
    assert(safe.write("FED10000", "1122334455667788", "0", 4).status.error == -ERANGE); // >32b in 4B mode
    safe.close();
    assert(!safe.pollingActive());

    // Mutation/Replay contrast: FaithfulElfReplay witnesses BOTH phys-0x0 hazard AND
    // 64-bit upper-32 truncation AND signed-long >= 0x8000000000000000 overflow!
    R84RwMemoryConfig repCfg;
    repCfg.mode = R84S01Mode::FaithfulElfReplay;
    R84RwMemoryController replay(bus, repCfg);
    bus.memLog.clear();
    const R84RwMemoryWriteResult rep64 = replay.write("FED10000", "1122334455667788", "0", 0);
    assert(rep64.legacyPhysZeroHazardWitnessed);
    assert(rep64.legacyUpper32TruncatedWitnessed);
    assert(rep64.writtenPhysAddress == 0x0ULL);
    assert(rep64.writtenValue == 0x55667788ULL);
    assert(bus.memLog.size() == 1u && bus.memLog[0].phys == 0x0ULL && bus.memLog[0].value == 0x55667788ULL);

    const R84RwMemoryWriteResult repHigh = replay.write("80000000FED10000", "1", "0", 0);
    assert(repHigh.legacySignedLongOverflowWitnessed && repHigh.baseAddress == 0u);
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 6: rw_ecram (Title fix, stale bank race, arbitration, bounded timeout)
// ---------------------------------------------------------------------------
void testRwEcRam() {
    MockEcTransport ec;
    ec.ram[MockEcTransport::key(0u, 0x00u)] = 0x11u;
    ec.ram[MockEcTransport::key(3u, 0x38u)] = 0x7Au;

    R84RwEcRamController safe(ec, R84S01Mode::SafeHardwareWrite);
    assert(std::string(safe.windowTitle()) == "RW ECRAM"); // Fixed from "RW IOPort"!

    // Refresh bank 3: arbitrated (stopEc + startEc), explicit bank on every read
    const R84RwEcRamRefreshResult r3 = safe.refresh("3", "38");
    assert(r3.status.error == 0 && r3.status.resumeError == 0);
    assert(r3.arbitrated && ec.stopCalls == 1u && ec.startCalls == 1u && ec.activeStopDepth == 0);
    assert(r3.bytesRead == 256u && r3.bytes[0x38u] == 0x7Au);
    assert(r3.autoFilled && r3.autoFillValueHex == "7A");
    assert(!r3.legacyStaleBankSkipWitnessed && !r3.legacyUnarbitratedAccessWitnessed);

    // Mid-bank timeout MUST still execute startEc() via RAII R8EcArbitrationGuard!
    ec.failReadAtOffset = 0x10;
    ec.failReadErr = -ETIMEDOUT;
    const R84RwEcRamRefreshResult rTo = safe.refresh("3");
    assert(rTo.status.error == -ETIMEDOUT && rTo.bytesRead == 0x10u);
    assert(ec.stopCalls == 2u && ec.startCalls == 2u && ec.activeStopDepth == 0);
    ec.failReadAtOffset = -1;

    // Arbitrated write + resumeError propagation
    const R84RwEcRamWriteResult wOk = safe.write("3", "39", "BC");
    assert(wOk.status.error == 0 && wOk.arbitrated && ec.ram[MockEcTransport::key(3u, 0x39u)] == 0xBCu);
    assert(ec.stopCalls == 3u && ec.startCalls == 3u && ec.activeStopDepth == 0);

    ec.failStartErr = -EIO;
    const R84RwEcRamWriteResult wResumeFail = safe.write("3", "39", "BD");
    assert(wResumeFail.status.error == -EIO && wResumeFail.status.resumeError == -EIO);
    assert(wResumeFail.status.dialogTitle == "Error");
    ec.failStartErr = 0;

    // Out-of-range byte rejected
    assert(safe.write("100", "0", "1").status.error == -ERANGE);
    assert(safe.write("0", "100", "1").status.error == -ERANGE);
    assert(safe.write("0", "0", "100").status.error == -ERANGE);
    assert(safe.write("0", "", "1").status.dialogText == "Nothing to Write!");
    safe.close();
    assert(!safe.pollingActive());

    // Mutation/Replay contrast: title "RW IOPort", stale bank skip, unarbitrated access
    ec.stopCalls = 0u;
    ec.startCalls = 0u;
    R84RwEcRamController replay(ec, R84S01Mode::FaithfulElfReplay);
    assert(std::string(replay.windowTitle()) == "RW IOPort");
    const R84RwEcRamRefreshResult rep0 = replay.refresh("0");
    assert(!rep0.arbitrated && rep0.legacyUnarbitratedAccessWitnessed && rep0.legacyStaleBankSkipWitnessed);
    assert(ec.stopCalls == 0u && ec.startCalls == 0u);

    // End-to-end R84BoundedEcPortAdapter test over 0x66/0x62 emulator:
    // Verifies explicit bank re-select defeats stale-bank interference from another panel,
    // AND verifies bounded -ETIMEDOUT on stuck IBF / missing OBF with zero wall-clock sleep!
    MockLowLevelBus ecBus;
    ecBus.emulateEc66 = true;
    ecBus.ecRam[MockEcTransport::key(2u, 0x10u)] = 0x55u;
    ecBus.ecRam[MockEcTransport::key(3u, 0x10u)] = 0xAAu;
    R8EcLimits lim;
    lim.maxStatusPolls = 5u;
    lim.pollDelayUs = 10u;
    lim.maxObfRetries = 2u;
    R84BoundedEcPortAdapter adapter(ecBus, lim);
    R84RwEcRamController portCtl(adapter, R84S01Mode::SafeHardwareWrite);

    // Another panel switches EC bank behind our back to bank 2; portCtl reading bank 3
    // MUST still re-select bank 3 and read 0xAA (never stale bank 2's 0x55)!
    ecBus.ecCurrentBank = 2u;
    const R84RwEcRamRefreshResult portRef = portCtl.refresh("3", "10");
    assert(portRef.status.error == 0 && portRef.bytes[0x10u] == 0xAAu);
    assert(adapter.stopDepth() == 0u && adapter.bankSelectCount() >= 256u);

    // Stuck IBF -> bounded -ETIMEDOUT
    ecBus.ecStuckIbf = true;
    std::uint8_t dummy = 0u;
    assert(adapter.readEcRamByte(0u, 0u, dummy) == -ETIMEDOUT);
    assert(ecBus.clk.delayCalls() > 0u);

    // Stuck no-OBF -> bounded -ETIMEDOUT across maxObfRetries
    ecBus.ecStuckIbf = false;
    ecBus.ecStuckNoObf = true;
    assert(adapter.readEcRamByte(0u, 0u, dummy) == -ETIMEDOUT);
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 7: rw_ocmb & rw_ocmb_gnr (Presets, 22 codes, bounded spin, cmd mask)
// ---------------------------------------------------------------------------
void testRwOcmbAndGnr() {
    // Routing & presets
    assert(r84SelectOcmbVariant(true, false, false) == R84OcmbVariant::GnrSp);
    assert(r84SelectOcmbVariant(false, true, false) == R84OcmbVariant::Nvl);
    assert(r84SelectOcmbVariant(false, false, true) == R84OcmbVariant::Spr);
    assert(r84SelectOcmbVariant(false, false, false) == R84OcmbVariant::Client);

    assert(r84OcmbCommandPresets(R84OcmbVariant::Client).size() == 31u);
    assert(r84OcmbCommandPresets(R84OcmbVariant::Spr).size() == 31u);
    assert(r84OcmbCommandPresets(R84OcmbVariant::GnrSp).size() == 33u);
    assert(r84OcmbCommandPresets(R84OcmbVariant::Nvl).size() == 39u);

    assert(r84OcmbDomainPresets(R84OcmbVariant::Client).size() == 9u);
    assert(r84OcmbDomainPresets(R84OcmbVariant::Spr).size() == 11u);
    const std::vector<R84S01PresetEntry> &gnrDomains = r84OcmbDomainPresets(R84OcmbVariant::GnrSp);
    assert(gnrDomains.size() == 11u);
    assert(gnrDomains[0].value == 0x00u && std::string(gnrDomains[0].hexText) == "0");
    assert(gnrDomains[1].value == 0x01u && std::string(gnrDomains[1].hexText) == "1" &&
           std::string(gnrDomains[1].label).find("ID_GT") != std::string::npos);
    assert(gnrDomains[2].value == 0x02u && std::string(gnrDomains[2].hexText) == "2");
    assert(gnrDomains[10].value == 0x0Au && std::string(gnrDomains[10].hexText) == "A");
    assert(r84OcmbDomainPresets(R84OcmbVariant::Nvl).size() == 8u);

    assert(r84OcmbParam2Presets(R84OcmbVariant::Client).size() == 9u);
    assert(r84OcmbParam2Presets(R84OcmbVariant::Spr).size() == 5u);
    std::vector<R84OcmbInstanceEntry> insts;
    insts.push_back(R84OcmbInstanceEntry{1u, 3u, 0x1Au});
    const std::vector<std::string> gnrP2 = r84OcmbParam2Presets(R84OcmbVariant::GnrSp, insts);
    assert(gnrP2.size() == 1u && gnrP2[0] == "1 Die 3 Core 0x1a");

    // Exhaustive 22-code completion table + unknown gaps
    assert(r84FormatOcmbCompletion(0x00u) == "Completion Code 0x0: SUCCESS");
    assert(r84FormatOcmbCompletion(0x01u) == "Completion Code 0x1: OC_LOCKED");
    assert(r84FormatOcmbCompletion(0x02u) == "Completion Code 0x2: INVALID_DOMAIN");
    assert(r84FormatOcmbCompletion(0x03u) == "Completion Code 0x3: MAX_RATIO_EXCEEDED");
    assert(r84FormatOcmbCompletion(0x04u) == "Completion Code 0x4: MAX_VOLTAGE_EXCEEDED");
    assert(r84FormatOcmbCompletion(0x05u) == "Completion Code 0x5: OC_NOT_SUPPORTED");
    assert(r84FormatOcmbCompletion(0x06u) == "Completion Code 0x6: ILLEGAL_VR_ADDRESS");
    assert(r84FormatOcmbCompletion(0x07u) == "Completion Code 0x7: INVALID_ICCMAX");
    assert(r84FormatOcmbCompletion(0x08u) == "Completion Code 0x8: OCVOLT_OVRD_DIS");
    assert(r84FormatOcmbCompletion(0x09u) == "Completion Code 0x9: INVALID_AVX_LEVEL");
    assert(r84FormatOcmbCompletion(0x0Au) == "Completion Code 0xa: RUNTIME_DDR_OC_DIS");
    assert(r84FormatOcmbCompletion(0x0Bu) == "Completion Code 0xb: INVALID_MC_REG_ID");
    assert(r84FormatOcmbCompletion(0x0Cu) == "Completion Code 0xc: INVALID_CH_REG_ID");
    assert(r84FormatOcmbCompletion(0x0Du) == "Completion Code 0xd: INVALID_SAGV_PT");
    assert(r84FormatOcmbCompletion(0x0Eu) == "Completion Code 0xe: SAGV_NOT_EN");
    assert(r84FormatOcmbCompletion(0x0Fu) == "Completion Code 0xf: SAGV_BUSY");
    assert(r84FormatOcmbCompletion(0x10u) == "Completion Code 0x10: INVALID_PARAMETER/SAGV_PT_IN_USE");
    assert(r84FormatOcmbCompletion(0x11u) == "Completion Code 0x11: VF_PT_INDEX_NOT_SUPPORT");
    assert(r84FormatOcmbCompletion(0x12u) == "Completion Code 0x12: EXCEED_MAX_VOLTAGE");
    assert(r84FormatOcmbCompletion(0x13u) == "Completion Code 0x13: BELOW_UVP");
    assert(r84FormatOcmbCompletion(0x14u) == "Completion Code 0x14: BELOW_MIN_VOLTAGE");
    for (unsigned c = 0x15u; c <= 0x1Eu; ++c) {
        assert(r84DecodeOcmbCompletionName(static_cast<std::uint8_t>(c))[0] == '\0');
    }
    assert(r84FormatOcmbCompletion(0x15u) == "Completion Code 0x15");
    assert(r84FormatOcmbCompletion(0x1Fu) == "Completion Code 0x1f: UNRECOGNIZED_CMD");
    assert(r84FormatOcmbCompletion(0x20u) == "Completion Code 0x20");

    // Bitfield encoding & cmd masking fix (GNR/NVL DomainID bit-bleed guard!)
    assert(r84EncodeOcmbEdx(R84OcmbVariant::Client, 0x10u, 0x02u, 0x03u) == 0x80030210u);
    assert(r84EncodeOcmbEdx(R84OcmbVariant::GnrSp, 0x10u, 0x05u, 0x001Au) ==
           (0x80000000u | 0x10u | (0x05u << 8u) | (0x001Au << 13u)));
    // SafeHardwareWrite masks cmd & 0xFF so 0x0510 NEVER bleeds 0x05 into DomainID [12:8]!
    assert(r84EncodeOcmbEdx(R84OcmbVariant::GnrSp, 0x0510u, 0x00u, 0x00u,
                            R84S01Mode::SafeHardwareWrite) == 0x80000010u);
    // Mutation/Replay contrast: FaithfulElfReplay witnesses unmasked bleed into DomainID [12:8]!
    assert(r84EncodeOcmbEdx(R84OcmbVariant::GnrSp, 0x0510u, 0x00u, 0x00u,
                            R84S01Mode::FaithfulElfReplay) == 0x80000510u);

    // Controller tests: bounded RUN_BUSY poll (success after 3 busy polls, then -ETIMEDOUT)
    MockLowLevelBus bus;
    const std::vector<unsigned> cpus = {0u, 2u};
    R84RwOcmbConfig cfg;
    cfg.variant = R84OcmbVariant::GnrSp;
    cfg.maxBusyPolls = 6u;
    cfg.pollDelayUs = 10u;
    R84RwOcmbController gnrSafe(bus, cpus, cfg);
    assert(std::string(gnrSafe.className()) == "rw_ocmb_gnr");
    assert(gnrSafe.coreComboItems().size() == 3u && gnrSafe.coreComboItems()[0] == "All Cores");

    // Empty param dialog
    assert(gnrSafe.read("", "0", "0").status.dialogText == "Empty Param!");
    assert(gnrSafe.write("10", "0", "0", "").status.dialogText == "Empty Param!");

    // Safe mode rejects cmd > 0xFF, DomainID > 0x1F, InstanceID > 0x1FFF with ZERO MSR writes!
    bus.msrLog.clear();
    assert(gnrSafe.read("510", "0", "0").status.error == -ERANGE);
    assert(gnrSafe.read("10", "20", "0").status.error == -ERANGE);
    assert(gnrSafe.read("10", "0", "2000").status.error == -ERANGE);
    assert(bus.msrLog.empty());

    // Busy for 3 polls, completes on poll 4 with 0x00 SUCCESS and data 0x12345678
    bus.msrReadSeq[MockLowLevelBus::msrKey(0u, 0x150u)] = {
        0x8000000000000000ULL,
        0x8000000000000000ULL,
        0x8000000000000000ULL,
        0x0000000012345678ULL
    };
    const R84RwOcmbResult rdOk = gnrSafe.read("10", "5", "1A", 0);
    assert(rdOk.status.error == 0);
    assert(rdOk.busyPolls == 4u);
    assert(rdOk.completionCode == 0x00u && rdOk.completionLabel == "Completion Code 0x0: SUCCESS");
    assert(rdOk.responseEax == 0x12345678u && rdOk.dataHex == "12345678");
    assert(bus.clk.nowUs() == 30u);

    // Stuck RUN_BUSY -> bounded -ETIMEDOUT (NO infinite spin!)
    bus.msrReadSeq.clear();
    bus.msrReadSeqIdx.clear();
    bus.msrReadSeq[MockLowLevelBus::msrKey(0u, 0x150u)] = {0x8000000000000000ULL};
    const R84RwOcmbResult rdTimeout = gnrSafe.read("10", "0", "0", 0);
    assert(rdTimeout.status.error == -ETIMEDOUT);
    assert(rdTimeout.busyPolls == 6u);

    // Broadcast Write to All Cores (2 physical cores: logical 0 and 2)
    bus.msrReadSeq.clear();
    bus.msrReadSeqIdx.clear();
    bus.msrReadSeq[MockLowLevelBus::msrKey(0u, 0x150u)] = {0x0000000000000000ULL};
    bus.msrReadSeq[MockLowLevelBus::msrKey(2u, 0x150u)] = {0x0000000100000000ULL}; // OC_LOCKED on core 1
    const R84RwOcmbResult wrAll = gnrSafe.write("11", "0", "0", "00000032", 0);
    assert(wrAll.status.error == 0 && wrAll.coresTransacted == 2u);
    assert(wrAll.completionCode == 0x01u && wrAll.completionLabel == "Completion Code 0x1: OC_LOCKED");

    // Cancellation during busy poll returns -ECANCELED
    bus.clk.reset();
    bus.clk.setCancelAtCall(2u);
    bus.msrReadSeq.clear();
    bus.msrReadSeqIdx.clear();
    bus.msrReadSeq[MockLowLevelBus::msrKey(0u, 0x150u)] = {0x8000000000000000ULL};
    assert(gnrSafe.read("10", "0", "0", 0).status.error == -ECANCELED);
    bus.clk.reset();

    // Mutation/Replay contrast: unmasked cmd bleed + finite legacy-spin witness
    cfg.mode = R84S01Mode::FaithfulElfReplay;
    R84RwOcmbController gnrReplay(bus, cpus, cfg);
    const R84RwOcmbResult repSpin = gnrReplay.read("510", "0", "0", 0);
    assert(repSpin.status.error == -ETIMEDOUT);
    assert(repSpin.legacyCmdUnmaskedBleedWitnessed);
    assert(repSpin.encodedEdx == 0x80000510u);
    assert(repSpin.legacyInfiniteSpinWitnessed);
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 8: rw_biosmb (CRITICAL GNR-SP bool inversion & MSR RUN_BUSY poll fix)
// ---------------------------------------------------------------------------
void testRwBiosMb() {
    // Verified preset tables & 11-code completion table
    assert(r84BiosMbCommandPresets().size() == 34u);
    assert(r84BiosMbSubcommandPresets().size() == 101u);
    assert(r84BiosMbParam2Presets(false).size() == 9u);
    assert(r84BiosMbParam2Presets(true).size() == 8u);

    assert(r84FormatBiosMbCompletion(0x00u) == "Completion Code 0x0: SUCCESS");
    assert(r84FormatBiosMbCompletion(0x01u) == "Completion Code 0x1: ILLEGAL_CMD");
    assert(r84FormatBiosMbCompletion(0x02u) == "Completion Code 0x2: TIMEOUT");
    assert(r84FormatBiosMbCompletion(0x03u) == "Completion Code 0x3: ILLEGAL_DATA");
    assert(r84FormatBiosMbCompletion(0x04u) == "Completion Code 0x4: EDRAM_NOT_FUNCTIONAL");
    assert(r84FormatBiosMbCompletion(0x05u) == "Completion Code 0x5: ILLEGAL_VR_ID");
    assert(r84FormatBiosMbCompletion(0x06u) == "Completion Code 0x6: LOCKED");
    assert(r84FormatBiosMbCompletion(0x07u) == "Completion Code 0x7: VR_ERROR");
    assert(r84FormatBiosMbCompletion(0x08u) == "Completion Code 0x8: ILLEGAL_SUBCOMMAND");
    assert(r84FormatBiosMbCompletion(0x09u) == "Completion Code 0x9");
    assert(r84FormatBiosMbCompletion(0x0Au) == "Completion Code 0xa: EDRAM_CURRENTLY_UNAVAILABLE");
    assert(r84FormatBiosMbCompletion(0x15u) == "Completion Code 0x15: MULTI_CDIE_PARTIAL_SUCCESS");
    assert(r84FormatBiosMbCompletion(0x16u) == "Completion Code 0x16");

    assert(r84EncodeBiosMbInterface(0x37u, 0x04u, 0x02u) == 0x80020437u);

    // ---- Branch A: GNR-SP PCI 0x194 / 0x190 ----
    MockLowLevelBus bus;
    const std::uint64_t kIface = MockLowLevelBus::pciKey(0u, 30u, 1u, 0x194u);
    const std::uint64_t kData = MockLowLevelBus::pciKey(0u, 30u, 1u, 0x190u);

    R84RwBiosMbConfig gnrCfg;
    gnrCfg.transport = R84BiosMbTransport::GnrSpPunitPcie;
    gnrCfg.mode = R84S01Mode::SafeHardwareWrite;
    gnrCfg.maxGnrBusyPolls = 10u;
    gnrCfg.pollDelayUs = 10u;
    R84RwBiosMbController gnrSafe(bus, gnrCfg);

    // CRITICAL FIX 1a: GNR-SP Read SUCCESS (hw 0x00) -> MUST display "0x0: SUCCESS" (NOT 0x1: ILLEGAL_CMD!)
    bus.pciReadSeq[kIface] = {0x80000037u, 0x00000000u};
    bus.pciRegs[kData] = 0xABCD1234u;
    const R84RwBiosMbResult gnrRdOk = gnrSafe.read("37", "0", "0");
    assert(gnrRdOk.status.error == 0 && gnrRdOk.busyPolls == 2u);
    assert(gnrRdOk.rawCompletionCode == 0x00u && gnrRdOk.displayedCompletionCode == 0x00u);
    assert(gnrRdOk.completionLabel == "Completion Code 0x0: SUCCESS");
    assert(gnrRdOk.responseData == 0xABCD1234u && gnrRdOk.dataHex == "ABCD1234");
    assert(!gnrRdOk.legacyBoolInversionWitnessed);

    // CRITICAL FIX 1b: GNR-SP Write LOCKED (hw 0x06) -> MUST display "0x6: LOCKED" (NOT 0x0: SUCCESS!)
    bus.pciReadSeq.clear();
    bus.pciReadSeqIdx.clear();
    bus.pciReadSeq[kIface] = {0x00000006u};
    const R84RwBiosMbResult gnrWrLock = gnrSafe.write("37", "1", "0", "00000099");
    assert(gnrWrLock.status.error == 0 && gnrWrLock.displayedCompletionCode == 0x06u);
    assert(gnrWrLock.completionLabel == "Completion Code 0x6: LOCKED");

    // CRITICAL FIX 1c: GNR-SP stuck RUN_BUSY -> -ETIMEDOUT with TIMEOUT label (NOT 0x0: SUCCESS!)
    bus.pciReadSeq.clear();
    bus.pciReadSeqIdx.clear();
    bus.pciReadSeq[kIface] = {0x80000037u};
    const R84RwBiosMbResult gnrTo = gnrSafe.read("37", "0", "0");
    assert(gnrTo.status.error == -ETIMEDOUT && gnrTo.busyPolls == 10u);
    assert(gnrTo.completionLabel == "Completion Code 0x2: TIMEOUT");

    // Mutation/Replay contrast for GNR-SP bool-inversion bug!
    gnrCfg.mode = R84S01Mode::FaithfulElfReplay;
    R84RwBiosMbController gnrReplay(bus, gnrCfg);
    bus.pciReadSeq.clear();
    bus.pciReadSeqIdx.clear();
    bus.pciReadSeq[kIface] = {0x00000000u}; // Hardware SUCCESS
    const R84RwBiosMbResult repSucc = gnrReplay.read("37", "0", "0");
    assert(repSucc.legacyBoolInversionWitnessed);
    assert(repSucc.rawCompletionCode == 0x00u && repSucc.displayedCompletionCode == 0x01u);
    assert(repSucc.completionLabel == "Completion Code 0x1: ILLEGAL_CMD"); // Inverted!

    bus.pciReadSeq.clear();
    bus.pciReadSeqIdx.clear();
    bus.pciReadSeq[kIface] = {0x00000006u}; // Hardware LOCKED failure
    const R84RwBiosMbResult repFail = gnrReplay.write("37", "1", "0", "1");
    assert(repFail.legacyBoolInversionWitnessed);
    assert(repFail.rawCompletionCode == 0x06u && repFail.displayedCompletionCode == 0x00u);
    assert(repFail.completionLabel == "Completion Code 0x0: SUCCESS"); // Inverted!

    // ---- Branch B: Non-GNR-SP MSR 0x607 / 0x608 ----
    MockLowLevelBus msrBus;
    const std::uint64_t kMsrIf = MockLowLevelBus::msrKey(0u, 0x607u);
    const std::uint64_t kMsrDa = MockLowLevelBus::msrKey(0u, 0x608u);

    R84RwBiosMbConfig msrCfg;
    msrCfg.transport = R84BiosMbTransport::Msr607_608;
    msrCfg.mode = R84S01Mode::SafeHardwareWrite;
    msrCfg.maxMsrBusyPolls = 10u;
    msrCfg.pollDelayUs = 10u;
    R84RwBiosMbController msrSafe(msrBus, msrCfg);

    // CRITICAL FIX 2a: Polls RUN_BUSY bit 31 on MSR 0x607 until clear (no blind 1000us sleep!)
    msrBus.msrReadSeq[kMsrIf] = {
        0x80000037ULL, 0x80000037ULL, 0x80000037ULL, 0x80000037ULL, 0x80000037ULL,
        0x00000000ULL
    };
    msrBus.msrRegs[kMsrDa] = 0xCAFEBABEULL;
    const R84RwBiosMbResult msrRdOk = msrSafe.read("37", "0", "0");
    assert(msrRdOk.status.error == 0 && msrRdOk.busyPolls == 6u);
    assert(msrRdOk.elapsedDelayUs == 50u); // 5 delays * 10us (NOT blind 1000us!)
    assert(msrRdOk.completionLabel == "Completion Code 0x0: SUCCESS");
    assert(msrRdOk.responseData == 0xCAFEBABEu);

    // CRITICAL FIX 2b: Stuck RUN_BUSY on MSR 0x607 -> -ETIMEDOUT & ZERO stale 0x608 read!
    msrBus.msrReadSeq.clear();
    msrBus.msrReadSeqIdx.clear();
    msrBus.msrLog.clear();
    msrBus.msrReadSeq[kMsrIf] = {0x80000037ULL};
    const R84RwBiosMbResult msrTo = msrSafe.read("37", "0", "0");
    assert(msrTo.status.error == -ETIMEDOUT && msrTo.busyPolls == 10u);
    for (std::size_t i = 0; i < msrBus.msrLog.size(); ++i) {
        assert(msrBus.msrLog[i].reg != 0x608u); // Never read stale data register on timeout!
    }

    // Write on MSR 0x608 -> 0x607 -> bounded poll
    msrBus.msrReadSeq.clear();
    msrBus.msrReadSeqIdx.clear();
    msrBus.msrReadSeq[kMsrIf] = {0x80000037ULL, 0x00000015ULL}; // MULTI_CDIE_PARTIAL_SUCCESS
    const R84RwBiosMbResult msrWrOk = msrSafe.write("37", "1", "0", "DEADBEEF");
    assert(msrWrOk.status.error == 0 && msrWrOk.busyPolls == 2u);
    assert(msrWrOk.completionLabel == "Completion Code 0x15: MULTI_CDIE_PARTIAL_SUCCESS");

    // Mutation/Replay contrast: blind usleep(1000) with NO RUN_BUSY poll misreads echoed cmd 0x37!
    msrCfg.mode = R84S01Mode::FaithfulElfReplay;
    R84RwBiosMbController msrReplay(msrBus, msrCfg);
    msrBus.msrReadSeq.clear();
    msrBus.msrReadSeqIdx.clear();
    msrBus.msrReadSeq[kMsrIf] = {0x80000037ULL}; // Still busy after 1000us!
    msrBus.msrRegs[kMsrDa] = 0x57A1E000ULL;     // Stale data
    const R84RwBiosMbResult repBlind = msrReplay.read("37", "0", "0");
    assert(repBlind.busyPolls == 1u && repBlind.elapsedDelayUs == 1000u);
    assert(repBlind.legacyBlindSleepBusyWitnessed);
    assert(repBlind.displayedCompletionCode == 0x37u); // Echoed cmd byte!
    assert(repBlind.responseData == 0x57A1E000u);      // Stale data leaked!

    // ---- Branch C: SPR PCU CR1 PCI (8086:3259, 0x90 interface / 0x8C data) ----
    assert(R84RwBiosMbController::kSprPcuCr1Vendor == 0x8086u);
    assert(R84RwBiosMbController::kSprPcuCr1Device == 0x3259u);
    assert(R84RwBiosMbController::kSprBiosMbData == 0x8Cu);
    assert(R84RwBiosMbController::kSprBiosMbInterface == 0x90u);

    // C1. Discovery via pciSysfs on non-hardcoded bus 0x7F (zero PCI config scan!)
    {
        MockLowLevelBus sprBus;
        MockPciSysfsTransport sysfs;
        sysfs.devices.push_back(MockPciSysfsDevice("0000:00:00.0", "0x8086", "0x09a2"));
        sysfs.devices.push_back(MockPciSysfsDevice("0000:7e:1e.1", "0x8086", "0x3259", true, true, false)); // unreadable
        sysfs.devices.push_back(MockPciSysfsDevice("0000:7f:1e.1", "0x8086", "0x3259"));

        unsigned dBus = 0u, dDev = 0u, dFn = 0u;
        const int rc = R84RwBiosMbController::discoverSprPcuCr1(sprBus, &sysfs, dBus, dDev, dFn);
        assert(rc == 0);
        assert(dBus == 0x7Fu && dDev == 30u && dFn == 1u);
        assert(sysfs.listCalls == 1u);
        assert(sprBus.pciLog.empty());
    }

    // C2. Discovery fallback via PCI config scan (bus 0xFF priority hit + non-priority bus 0x1E + -ENODEV)
    {
        MockLowLevelBus sprBus;
        sprBus.pciRegs[MockLowLevelBus::pciKey(0xFFu, 30u, 1u, 0x00u)] = 0x32598086u;
        unsigned dBus = 0u, dDev = 0u, dFn = 0u;
        assert(R84RwBiosMbController::discoverSprPcuCr1(sprBus, nullptr, dBus, dDev, dFn) == 0);
        assert(dBus == 0xFFu && dDev == 30u && dFn == 1u);
        assert(sprBus.pciLog.size() == 1u); // Priority bus 0xFF matched on first probe!

        // Fallback when pciSysfs has no 8086:3259 and device sits on non-priority bus 0x1E
        MockLowLevelBus scanBus;
        MockPciSysfsTransport emptySysfs;
        emptySysfs.devices.push_back(MockPciSysfsDevice("0000:00:00.0", "0x8086", "0x09a2"));
        scanBus.pciRegs[MockLowLevelBus::pciKey(0x1Eu, 30u, 1u, 0x00u)] = 0x32598086u;
        assert(R84RwBiosMbController::discoverSprPcuCr1(scanBus, &emptySysfs, dBus, dDev, dFn) == 0);
        assert(dBus == 0x1Eu && dDev == 30u && dFn == 1u);
        assert(emptySysfs.listCalls == 1u);

        // Absent everywhere -> -ENODEV
        MockLowLevelBus absentBus;
        assert(R84RwBiosMbController::discoverSprPcuCr1(absentBus, &emptySysfs, dBus, dDev, dFn) == -ENODEV);
        assert(R84RwBiosMbController::discoverSprPcuCr1(absentBus, nullptr, dBus, dDev, dFn) == -ENODEV);
    }

    // C3. SPR PCU CR1 PCI read / write / RUN_BUSY polling / timeout / clean FaithfulElfReplay
    {
        MockLowLevelBus sprBus;
        const std::uint64_t kSprIface = MockLowLevelBus::pciKey(0x7Fu, 30u, 1u, 0x90u);
        const std::uint64_t kSprData  = MockLowLevelBus::pciKey(0x7Fu, 30u, 1u, 0x8Cu);

        R84RwBiosMbConfig sprCfg;
        sprCfg.transport = R84BiosMbTransport::SprPcuCr1Pci;
        sprCfg.mode = R84S01Mode::SafeHardwareWrite;
        sprCfg.punitBus = 0x7Fu;
        sprCfg.punitDevice = 30u;
        sprCfg.punitFunction = 1u;
        sprCfg.maxGnrBusyPolls = 8u;
        sprCfg.pollDelayUs = 10u;
        R84RwBiosMbController sprCtl(sprBus, sprCfg);

        sprBus.pciReadSeq[kSprIface] = {0x80000001u, 0x80000001u, 0x00000000u};
        sprBus.pciRegs[kSprData] = 0x11223344u;
        const R84RwBiosMbResult sprRd = sprCtl.read("01", "02", "03");
        assert(sprRd.status.error == 0);
        assert(sprRd.transport == R84BiosMbTransport::SprPcuCr1Pci);
        assert(sprRd.busyPolls == 3u && sprRd.elapsedDelayUs == 20u);
        assert(sprRd.encodedInterface == 0x80030201u);
        assert(sprRd.rawCompletionCode == 0x00u && sprRd.displayedCompletionCode == 0x00u);
        assert(sprRd.completionLabel == "Completion Code 0x0: SUCCESS");
        assert(sprRd.responseData == 0x11223344u && sprRd.dataHex == "11223344");
        assert(!sprRd.legacyBoolInversionWitnessed);

        // Verify exact 0x90 interface write and 0x8C data read on bus 0x7F
        bool sawIfaceWr = false, sawDataRd = false;
        for (std::size_t i = 0; i < sprBus.pciLog.size(); ++i) {
            const PciLogEntry &e = sprBus.pciLog[i];
            assert(e.bus == 0x7Fu && e.dev == 30u && e.fn == 1u);
            assert(e.off == 0x90u || e.off == 0x8Cu);
            if (e.write && e.off == 0x90u && e.value == 0x80030201u) sawIfaceWr = true;
            if (!e.write && e.off == 0x8Cu) sawDataRd = true;
        }
        assert(sawIfaceWr && sawDataRd);

        // SPR Write: writes 0x8C DATA first, then 0x90 INTERFACE, returns LOCKED (0x06) cleanly
        sprBus.pciLog.clear();
        sprBus.pciReadSeq.clear();
        sprBus.pciReadSeqIdx.clear();
        sprBus.pciReadSeq[kSprIface] = {0x00000006u};
        const R84RwBiosMbResult sprWr = sprCtl.write("37", "01", "00", "A5A55A5A");
        assert(sprWr.status.error == 0);
        assert(sprWr.displayedCompletionCode == 0x06u);
        assert(sprWr.completionLabel == "Completion Code 0x6: LOCKED");
        assert(!sprWr.legacyBoolInversionWitnessed);
        assert(sprBus.pciLog.size() >= 3u);
        assert(sprBus.pciLog[0].write && sprBus.pciLog[0].off == 0x8Cu && sprBus.pciLog[0].value == 0xA5A55A5Au);
        assert(sprBus.pciLog[1].write && sprBus.pciLog[1].off == 0x90u && sprBus.pciLog[1].value == 0x80000137u);

        // SPR stuck RUN_BUSY -> -ETIMEDOUT and ZERO stale 0x8C data reads!
        sprBus.pciLog.clear();
        sprBus.pciReadSeq.clear();
        sprBus.pciReadSeqIdx.clear();
        sprBus.pciReadSeq[kSprIface] = {0x80000001u};
        const R84RwBiosMbResult sprTo = sprCtl.read("01", "00", "00");
        assert(sprTo.status.error == -ETIMEDOUT && sprTo.busyPolls == 8u);
        assert(sprTo.completionLabel == "Completion Code 0x2: TIMEOUT");
        for (std::size_t i = 0; i < sprBus.pciLog.size(); ++i) {
            assert(sprBus.pciLog[i].off != 0x8Cu);
        }

        // SPR NEVER triggers GNR-SP bool-inversion even under FaithfulElfReplay!
        sprCfg.mode = R84S01Mode::FaithfulElfReplay;
        R84RwBiosMbController sprReplay(sprBus, sprCfg);
        sprBus.pciReadSeq.clear();
        sprBus.pciReadSeqIdx.clear();
        sprBus.pciReadSeq[kSprIface] = {0x00000000u};
        sprBus.pciRegs[kSprData] = 0xCAFE0011u;
        const R84RwBiosMbResult sprRepOk = sprReplay.read("01", "00", "00");
        assert(sprRepOk.status.error == 0);
        assert(!sprRepOk.legacyBoolInversionWitnessed);
        assert(sprRepOk.displayedCompletionCode == 0x00u);
        assert(sprRepOk.completionLabel == "Completion Code 0x0: SUCCESS");
        assert(sprRepOk.dataHex == "CAFE0011");
    }
    ++gTestsPassed;
}

// ---------------------------------------------------------------------------
// Test 9: r84S01Actions() Registry Contract (by-value signature & all 8 tools)
// ---------------------------------------------------------------------------
void testRegistryActions() {
    // Compile-time signature check matching board_panel.cpp::findR8PanelAction:
    using RegistryFn = PanelActionTable (*)();
    const RegistryFn fn = &r84S01Actions;
    const PanelActionTable tbl = fn();
    assert(tbl.entries != nullptr);
    assert(tbl.count == 8u);

    const char *kExpected[8] = {
        "r84-s01-rw-msr",
        "r84-s01-rw-ioport",
        "r84-s01-rw-pci",
        "r84-s01-rw-memory",
        "r84-s01-rw-ecram",
        "r84-s01-rw-ocmb",
        "r84-s01-rw-ocmb-gnr",
        "r84-s01-rw-biosmb"
    };
    std::set<std::string> uniqueNames;
    for (std::size_t i = 0; i < 8u; ++i) {
        const PanelAction *act = findPanelActionInTable(tbl, "global", kExpected[i]);
        assert(act != nullptr);
        assert(act->editable);
        assert(act->decode != nullptr);
        assert(uniqueNames.insert(act->name).second);
    }

    auto runDecode = [&](const char *actionName, const std::string &jsonText,
                         const std::map<std::string, std::string> *edits = nullptr) -> BoardPanelResult {
        const PanelAction *act = findPanelActionInTable(tbl, "global", actionName);
        assert(act != nullptr);
        const capture_json::Json parsed = capture_json::Parser(jsonText).parse();
        BoardPanelResult res;
        act->decode(parsed, res, edits);
        return res;
    };

    // 1. rw_msr capture decode (Core 1 selected on 4-core CPU -> reads 1 core, fills Core 1)
    {
        const BoardPanelResult r = runDecode(
            "r84-s01-rw-msr",
            "{\"logical_cpus\":[0,2,4,6],\"msr_hex\":\"1A0\",\"combo_index\":2,"
            "\"core_values_hex\":[\"11\",\"22222222\",\"33\",\"44\"]}");
        assert(r.error == 0 && r.panel == "rw_msr");
        assert(r.fields[1].raw == "1" && r.fields[2].raw == "1" && r.fields[4].raw == "22222222");
    }
    // 2. rw_ioport capture decode (single port default)
    {
        const BoardPanelResult r = runDecode(
            "r84-s01-rw-ioport",
            "{\"port_hex\":\"80\",\"width\":\"word\",\"port_value_hex\":\"BEEF\"}");
        assert(r.error == 0 && r.panel == "rw_ioport");
        assert(r.fields[0].raw == "1" && r.fields[1].raw == "BEEF");
    }
    // 3. rw_pci capture decode (empty devices -> clean -ENODEV, zero throw)
    {
        const BoardPanelResult r = runDecode("r84-s01-rw-pci", "{\"devices\":[]}");
        assert(r.error == -ENODEV && r.panel == "rw_pci");
    }
    // 4. rw_memory capture edit decode (64-bit write preserves base + full 64 bits)
    {
        std::map<std::string, std::string> edits;
        edits["lineEdit_2"] = "1122334455667788";
        const BoardPanelResult r = runDecode(
            "r84-s01-rw-memory",
            "{\"address_hex\":\"FED10000\",\"offset_hex\":\"8\"}",
            &edits);
        assert(r.error == 0 && r.panel == "rw_memory");
        assert(r.fields[0].raw == "0xFED10008");
        assert(r.fields[1].raw == "0x1122334455667788");
        assert(r.fields[2].raw == "false");
    }
    // 5. rw_ecram capture decode (fixed title "RW ECRAM", arbitrated)
    {
        const BoardPanelResult r = runDecode(
            "r84-s01-rw-ecram",
            "{\"bank_hex\":\"3\",\"byte0_hex\":\"AB\"}");
        assert(r.error == 0 && r.panel == "rw_ecram");
        assert(r.fields[0].raw == "RW ECRAM" && r.fields[1].raw == "true" && r.fields[2].raw == "AB");
    }
    // 6. rw_ocmb capture decode
    {
        const BoardPanelResult r = runDecode(
            "r84-s01-rw-ocmb",
            "{\"cmd_hex\":\"10\",\"param1_hex\":\"0\",\"param2_hex\":\"0\","
            "\"completion_code\":0,\"response_data_hex\":\"1234\"}");
        assert(r.error == 0 && r.panel == "rw_ocmb");
        assert(r.fields[1].raw == "Completion Code 0x0: SUCCESS");
    }
    // 7. rw_ocmb_gnr capture decode (rejects cmd > 0xFF)
    {
        const BoardPanelResult r = runDecode(
            "r84-s01-rw-ocmb-gnr",
            "{\"cmd_hex\":\"510\",\"param1_hex\":\"0\",\"param2_hex\":\"0\"}");
        assert(r.error == -ERANGE && r.panel == "rw_ocmb_gnr");
    }
    // 8. rw_biosmb capture decode (GNR-SP Safe vs Replay bool-inversion contrast)
    {
        const BoardPanelResult rSafe = runDecode(
            "r84-s01-rw-biosmb",
            "{\"is_gnr_sp\":true,\"cmd_hex\":\"37\",\"param1_hex\":\"0\",\"param2_hex\":\"0\","
            "\"completion_code\":0,\"response_data_hex\":\"55AA\"}");
        assert(rSafe.error == 0 && rSafe.panel == "rw_biosmb");
        assert(rSafe.fields[0].raw == "Completion Code 0x0: SUCCESS");
        assert(rSafe.fields[2].raw == "false");

        const BoardPanelResult rReplay = runDecode(
            "r84-s01-rw-biosmb",
            "{\"mode\":\"faithful_elf_replay\",\"is_gnr_sp\":true,\"cmd_hex\":\"37\","
            "\"param1_hex\":\"0\",\"param2_hex\":\"0\",\"completion_code\":0}");
        assert(rReplay.error == 0);
        assert(rReplay.fields[0].raw == "Completion Code 0x1: ILLEGAL_CMD");
        assert(rReplay.fields[2].raw == "true");

        // SPR PCU CR1 offline capture replay (is_spr: true -> PCI 0x8C/0x90, clean RUN_BUSY, no bool inversion)
        const BoardPanelResult rSprSafe = runDecode(
            "r84-s01-rw-biosmb",
            "{\"is_spr\":true,\"cmd_hex\":\"01\",\"param1_hex\":\"0\",\"param2_hex\":\"0\","
            "\"completion_code\":0,\"response_data_hex\":\"13572468\"}");
        assert(rSprSafe.error == 0 && rSprSafe.panel == "rw_biosmb");
        assert(rSprSafe.fields[0].raw == "Completion Code 0x0: SUCCESS");
        assert(rSprSafe.fields[1].raw == "13572468");
        assert(rSprSafe.fields[2].raw == "false");

        const BoardPanelResult rSprReplay = runDecode(
            "r84-s01-rw-biosmb",
            "{\"mode\":\"faithful_elf_replay\",\"is_spr\":true,\"cmd_hex\":\"01\","
            "\"param1_hex\":\"0\",\"param2_hex\":\"0\",\"completion_code\":0,"
            "\"response_data_hex\":\"AABBCCDD\"}");
        assert(rSprReplay.error == 0);
        assert(rSprReplay.fields[0].raw == "Completion Code 0x0: SUCCESS");
        assert(rSprReplay.fields[1].raw == "AABBCCDD");
        assert(rSprReplay.fields[2].raw == "false");

        const BoardPanelResult rSprBusy = runDecode(
            "r84-s01-rw-biosmb",
            "{\"is_spr\":true,\"cmd_hex\":\"01\",\"param1_hex\":\"0\",\"param2_hex\":\"0\","
            "\"keep_busy\":true,\"max_busy_polls\":3}");
        assert(rSprBusy.error == -ETIMEDOUT);

        const BoardPanelResult rConflict = decodeBoardPanelCapture(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-biosmb\",\"pci_vendor\":32902,"
            "\"inputs\":{\"is_gnr_sp\":true,\"is_spr\":true,\"cmd_hex\":\"01\"}}");
        assert(rConflict.error != 0);
    }

    // 9. F-05 regression: JSON Number-as-Hex type confusion MUST be rejected across all 5 S01 sites!
    {
        const char *const kTypeConfusionCases[5] = {
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-ioport\",\"pci_vendor\":32902,"
            "\"inputs\":{\"port_hex\":\"80\",\"port_value_hex\":80}}",
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-memory\",\"pci_vendor\":32902,"
            "\"inputs\":{\"address_hex\":\"FED10000\",\"dword0_hex\":1234}}",
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-ecram\",\"pci_vendor\":32902,"
            "\"inputs\":{\"bank_hex\":\"3\",\"byte0_hex\":55}}",
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-ocmb\",\"pci_vendor\":32902,"
            "\"inputs\":{\"cmd_hex\":\"10\",\"param1_hex\":\"0\",\"param2_hex\":\"0\",\"response_data_hex\":1234}}",
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-biosmb\",\"pci_vendor\":32902,"
            "\"inputs\":{\"cmd_hex\":\"37\",\"param1_hex\":\"0\",\"param2_hex\":\"0\",\"response_data_hex\":1234}}"
        };
        for (std::size_t i = 0; i < 5u; ++i) {
            const BoardPanelResult bad = decodeBoardPanelCapture(kTypeConfusionCases[i]);
            assert(bad.error != 0);
        }
    }
    ++gTestsPassed;
}

void testIntelOnlyAmdGuards() {
    // 1. AuthenticAMD CPU MUST refuse OCMB (all 4 variants, read & write, Safe & Replay)
    //    and BIOSMB (MSR 0x607/608 & GNR-SP PCIe, read & write) with -ENODEV and ZERO MSR/PCI/IO/MMIO ops!
    {
        MockLowLevelBus bus;
        bus.mockAmdCpu = true;
        const std::vector<unsigned> cpus = {0u, 2u};

        const R84OcmbVariant variants[4] = {
            R84OcmbVariant::Client,
            R84OcmbVariant::Spr,
            R84OcmbVariant::GnrSp,
            R84OcmbVariant::Nvl
        };
        for (std::size_t i = 0; i < 4u; ++i) {
            R84RwOcmbConfig cfg;
            cfg.variant = variants[i];
            cfg.mode = R84S01Mode::SafeHardwareWrite;
            R84RwOcmbController ctl(bus, cpus, cfg);
            assert(bus.cpuidCalls == 0u || i > 0u); // ZERO ctor I/O on first construction

            const R84RwOcmbResult rd = ctl.read("10", "0", "0", 1);
            assert(rd.status.error == -ENODEV);
            assert(!rd.status.writeAttempted);
            assert(rd.coresTransacted == 0u);
            assert(rd.busyPolls == 0u);
            assert(rd.status.detail.find("AuthenticAMD") != std::string::npos);

            const R84RwOcmbResult wr = ctl.write("11", "0", "0", "12345678", 0);
            assert(wr.status.error == -ENODEV);
            assert(!wr.status.writeAttempted);
            assert(wr.coresTransacted == 0u);
            assert(wr.busyPolls == 0u);
            assert(wr.status.detail.find("AuthenticAMD") != std::string::npos);
        }

        // Also guard FaithfulElfReplay mode on real AuthenticAMD CPU
        {
            R84RwOcmbConfig replayCfg;
            replayCfg.variant = R84OcmbVariant::Client;
            replayCfg.mode = R84S01Mode::FaithfulElfReplay;
            R84RwOcmbController replayCtl(bus, cpus, replayCfg);
            const R84RwOcmbResult rd = replayCtl.read("10", "0", "0", 1);
            assert(rd.status.error == -ENODEV);
            const R84RwOcmbResult wr = replayCtl.write("11", "0", "0", "1234", 1);
            assert(wr.status.error == -ENODEV);
        }

        // BIOSMB MSR 0x607/0x608 + GNR-SP Punit PCIe + SPR PCU CR1 PCI (all 3 transports, read & write)
        const R84BiosMbTransport transports[3] = {
            R84BiosMbTransport::Msr607_608,
            R84BiosMbTransport::GnrSpPunitPcie,
            R84BiosMbTransport::SprPcuCr1Pci
        };
        for (std::size_t i = 0; i < 3u; ++i) {
            R84RwBiosMbConfig bcfg;
            bcfg.transport = transports[i];
            bcfg.mode = R84S01Mode::SafeHardwareWrite;
            R84RwBiosMbController bctl(bus, bcfg);

            const R84RwBiosMbResult brd = bctl.read("37", "0", "0");
            assert(brd.status.error == -ENODEV);
            assert(!brd.status.writeAttempted);
            assert(brd.busyPolls == 0u);
            assert(brd.status.detail.find("AuthenticAMD") != std::string::npos);

            const R84RwBiosMbResult bwr = bctl.write("37", "1", "0", "CAFEBABE");
            assert(bwr.status.error == -ENODEV);
            assert(!bwr.status.writeAttempted);
            assert(bwr.busyPolls == 0u);
            assert(bwr.status.detail.find("AuthenticAMD") != std::string::npos);
        }

        assert(bus.msrLog.empty());
        assert(bus.pciLog.empty());
        assert(bus.ioLog.empty());
        assert(bus.memLog.empty());
        assert(bus.cpuidCalls > 0u);

        // 2. Raw debug primitives MUST stay 100% vendor-agnostic on AuthenticAMD!
        bus.msrRegs[MockLowLevelBus::msrKey(0u, 0xC0010293u)] = 0x0000000011223344ULL;
        R84RwMsrController msrCtl(bus, cpus, R84S01Mode::SafeHardwareWrite);
        assert(msrCtl.startRead("C0010293", 1).error == 0);
        const R84RwMsrRefreshResult mref = msrCtl.refresh(1);
        assert(mref.status.error == 0 && mref.autoFillEaxHex == "11223344");

        bus.ioRegs[0x80u] = 0x5Au;
        R84RwIoPortController ioCtl(bus);
        assert(ioCtl.startRead("80", R84IoWidth::Byte).error == 0);
        assert(ioCtl.refresh(R84IoWidth::Byte).status.error == 0);

        R84PciDeviceEntry amdRoot;
        amdRoot.bus = 0u; amdRoot.device = 0u; amdRoot.function = 0u;
        amdRoot.vendorId = 0x1022u; amdRoot.deviceId = 0x14d8u;
        bus.pciRegs[MockLowLevelBus::pciKey(0u, 0u, 0u, 0u)] = 0x14d81022u;
        R84RwPciController pciCtl(bus, std::vector<R84PciDeviceEntry>(1u, amdRoot));
        assert(pciCtl.refresh(0).status.error == 0);

        bus.memRegs[0xFED80000ULL] = 0xDEADBEEFu;
        R84RwMemoryController memCtl(bus);
        assert(memCtl.startRead("FED80000").error == 0);
        assert(memCtl.refresh().status.error == 0);
    }

    // 3. GenuineIntel CPU succeeds cleanly on both OCMB and BIOSMB!
    {
        MockLowLevelBus bus;
        bus.mockIntelCpu = true;
        bus.msrReadSeq[MockLowLevelBus::msrKey(0u, 0x150u)] = {0x0000000011223344ULL};
        bus.msrReadSeq[MockLowLevelBus::msrKey(0u, 0x607u)] = {0x00000000ULL};
        bus.msrRegs[MockLowLevelBus::msrKey(0u, 0x608u)] = 0xABCD0001ULL;

        R84RwOcmbController ocmb(bus, std::vector<unsigned>(1u, 0u));
        const R84RwOcmbResult ord = ocmb.read("10", "0", "0", 1);
        assert(ord.status.error == 0 && ord.dataHex == "11223344");

        R84RwBiosMbController bios(bus);
        const R84RwBiosMbResult brd = bios.read("37", "0", "0");
        assert(brd.status.error == 0 && brd.dataHex == "ABCD0001");

        // GenuineIntel succeeds on SPR PCU CR1 PCI transport too
        R84RwBiosMbConfig sprCfg;
        sprCfg.transport = R84BiosMbTransport::SprPcuCr1Pci;
        sprCfg.punitBus = 0x7Fu;
        sprCfg.punitDevice = 30u;
        sprCfg.punitFunction = 1u;
        bus.pciReadSeq[MockLowLevelBus::pciKey(0x7Fu, 30u, 1u, 0x90u)] = {0x00000000u};
        bus.pciRegs[MockLowLevelBus::pciKey(0x7Fu, 30u, 1u, 0x8Cu)] = 0x55667788u;
        R84RwBiosMbController sprBios(bus, sprCfg);
        const R84RwBiosMbResult sbrd = sprBios.read("01", "0", "0");
        assert(sbrd.status.error == 0 && sbrd.dataHex == "55667788");
    }

    ++gTestsPassed;
}

} // namespace

int main() {
    testHexParsers();
    testRwMsr();
    testRwIoPort();
    testRwPci();
    testRwMemory();
    testRwEcRam();
    testRwOcmbAndGnr();
    testRwBiosMb();
    testRegistryActions();
    testIntelOnlyAmdGuards();
    std::cout << "r84_s01_core_test: " << gTestsPassed << " test groups passed (all 8 S01 tools + registry verified)\n";
    return 0;
}
