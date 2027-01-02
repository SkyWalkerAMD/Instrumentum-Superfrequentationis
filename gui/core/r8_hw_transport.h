// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "hardware.h"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <thread>

namespace octool { namespace core {

// Deterministic clock/delay seam so transport protocols retain real timing
// semantics on live hardware while unit tests advance a virtual clock with
// zero wall-clock sleep.
class R8Clock {
public:
    virtual ~R8Clock() = default;
    virtual std::uint64_t nowUs() const = 0;
    virtual int delayUs(std::uint32_t us) = 0; // returns 0 or -ECANCELED / -ETIMEDOUT
};

class R8SystemClock final : public R8Clock {
public:
    explicit R8SystemClock(const std::atomic<bool> *cancelled = nullptr)
        : cancelled_(cancelled) {}
    std::uint64_t nowUs() const override {
        const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
    }
    int delayUs(std::uint32_t us) override {
        if (cancelled_ && cancelled_->load()) return -ECANCELED;
        if (us > 0) std::this_thread::sleep_for(std::chrono::microseconds(us));
        return (cancelled_ && cancelled_->load()) ? -ECANCELED : 0;
    }
private:
    const std::atomic<bool> *cancelled_;
};

// Typed low-level register/bus facade. Implementations wrap either
// HardwareSession (live Linux via octool_hwio kmod/HAL/helper) or a mock double.
class R8LowLevelBus {
public:
    virtual ~R8LowLevelBus() = default;
    virtual int checkpoint() const = 0;
    virtual int ioRead(std::uint16_t port, int width, std::uint32_t &out) = 0;
    virtual int ioWrite(std::uint16_t port, int width, std::uint32_t value) = 0;
    virtual int ecRead(std::uint8_t index, std::uint8_t &out) = 0;
    virtual int ecWrite(std::uint8_t index, std::uint8_t value) = 0;
    virtual int memRead(std::uint64_t phys, int width, std::uint64_t &out) = 0;
    virtual int memWrite(std::uint64_t phys, int width, std::uint64_t value) = 0;
    virtual int pciRead(unsigned bus, unsigned dev, unsigned fn,
                        std::uint16_t off, int width, std::uint32_t &out) = 0;
    virtual int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                         std::uint16_t off, int width, std::uint32_t value) = 0;
    virtual int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) = 0;
    virtual int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) = 0;
    virtual CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf = 0) = 0;
    virtual R8Clock &clock() = 0;
};

// Overflow-checked base+offset MMIO helpers. Unlike legacy RW_MMIO::Wr_MMIO*
// (which omitted base_addr on writes), these always compose base + offset and
// retain the full 64-bit value.
inline int r8MmioRead(R8LowLevelBus &bus, std::uint64_t base, std::uint64_t offset,
                      int width, std::uint64_t &out) {
    out = 0;
    if (base > std::numeric_limits<std::uint64_t>::max() - offset) return -EINVAL;
    return bus.memRead(base + offset, width, out);
}

inline int r8MmioWrite(R8LowLevelBus &bus, std::uint64_t base, std::uint64_t offset,
                       int width, std::uint64_t value) {
    if (base > std::numeric_limits<std::uint64_t>::max() - offset) return -EINVAL;
    return bus.memWrite(base + offset, width, value);
}

// Upfront CPUID leaf 0 vendor check for Intel-only live paths.
// Returns 0 on GenuineIntel OR unpopulated/unimplemented offline test mocks;
// returns -ENODEV on any real or mocked non-Intel x86 CPU (e.g. AuthenticAMD).
inline int r8RequireIntelCpu(R8LowLevelBus &bus, std::string *vendorOut = nullptr) {
    if (vendorOut) vendorOut->clear();
    const CpuIdReply r0 = bus.cpuid(0u, 0x00000000u, 0u);
    if (r0.error != 0) return 0; // Unimplemented offline mock (-ENOTSUP / -EOPNOTSUPP)
    if (r0.words[1] == 0u && r0.words[2] == 0u && r0.words[3] == 0u) return 0; // Unpopulated mock CpuIdReply{}
    if (vendorOut) {
        char v[13] = {};
        const std::uint32_t regs[3] = {r0.words[1], r0.words[3], r0.words[2]}; // EBX, EDX, ECX
        for (int i = 0; i < 3; ++i) {
            v[i * 4 + 0] = static_cast<char>(regs[i] & 0xFFu);
            v[i * 4 + 1] = static_cast<char>((regs[i] >> 8) & 0xFFu);
            v[i * 4 + 2] = static_cast<char>((regs[i] >> 16) & 0xFFu);
            v[i * 4 + 3] = static_cast<char>((regs[i] >> 24) & 0xFFu);
        }
        *vendorOut = v;
    }
    const bool isIntel = (r0.words[1] == 0x756e6547u &&  // "Genu"
                          r0.words[3] == 0x49656e69u &&  // "ineI"
                          r0.words[2] == 0x6c65746eu);   // "ntel"
    return isIntel ? 0 : -ENODEV;
}

// Concrete adapter bridging HardwareSession -> R8LowLevelBus.
class R8SessionBus final : public R8LowLevelBus {
public:
    R8SessionBus(HardwareSession &session, R8Clock &clock)
        : session_(session), clock_(clock) {}
    int checkpoint() const override { return session_.checkpoint(); }
    int ioRead(std::uint16_t port, int width, std::uint32_t &out) override {
        out = 0;
        Request req;
        req.space = Space::Io;
        req.write = false;
        req.address = port;
        req.width = width;
        const Reply reply = session_.execute(req);
        if (!reply.error) out = static_cast<std::uint32_t>(reply.value);
        return reply.error;
    }
    int ioWrite(std::uint16_t port, int width, std::uint32_t value) override {
        Request req;
        req.space = Space::Io;
        req.write = true;
        req.address = port;
        req.width = width;
        req.value = value;
        return session_.execute(req).error;
    }
    int ecRead(std::uint8_t index, std::uint8_t &out) override {
        out = 0;
        Request req;
        req.space = Space::Ec;
        req.write = false;
        req.address = index;
        req.width = 1;
        const Reply reply = session_.execute(req);
        if (!reply.error) out = static_cast<std::uint8_t>(reply.value);
        return reply.error;
    }
    int ecWrite(std::uint8_t index, std::uint8_t value) override {
        Request req;
        req.space = Space::Ec;
        req.write = true;
        req.address = index;
        req.width = 1;
        req.value = value;
        return session_.execute(req).error;
    }
    int memRead(std::uint64_t phys, int width, std::uint64_t &out) override {
        out = 0;
        Request req;
        req.space = Space::Memory;
        req.write = false;
        req.address = phys;
        req.width = width;
        const Reply reply = session_.execute(req);
        if (!reply.error) out = reply.value;
        return reply.error;
    }
    int memWrite(std::uint64_t phys, int width, std::uint64_t value) override {
        Request req;
        req.space = Space::Memory;
        req.write = true;
        req.address = phys;
        req.width = width;
        req.value = value;
        return session_.execute(req).error;
    }
    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int width, std::uint32_t &out) override {
        out = 0;
        Request req;
        req.space = Space::Pci;
        req.write = false;
        req.bus = bus;
        req.device = dev;
        req.function = fn;
        req.address = off;
        req.width = width;
        const Reply reply = session_.execute(req);
        if (!reply.error) out = static_cast<std::uint32_t>(reply.value);
        return reply.error;
    }
    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int width, std::uint32_t value) override {
        Request req;
        req.space = Space::Pci;
        req.write = true;
        req.bus = bus;
        req.device = dev;
        req.function = fn;
        req.address = off;
        req.width = width;
        req.value = value;
        return session_.execute(req).error;
    }
    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        out = 0;
        Request req;
        req.space = Space::Msr;
        req.write = false;
        req.cpu = cpu;
        req.address = reg;
        req.width = 8;
        const Reply reply = session_.execute(req);
        if (!reply.error) out = reply.value;
        return reply.error;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        Request req;
        req.space = Space::Msr;
        req.write = true;
        req.cpu = cpu;
        req.address = reg;
        req.width = 8;
        req.value = value;
        return session_.execute(req).error;
    }
    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf = 0) override {
        return session_.cpuid(cpu, leaf, subleaf);
    }
    R8Clock &clock() override { return clock_; }
private:
    HardwareSession &session_;
    R8Clock &clock_;
};

// ---------------------------------------------------------------------------
// EC & EC-Arbitration Transport (stopec / startec / wait_obf / Rd_EC_I2C_Cmd)
// ---------------------------------------------------------------------------
// Safety invariant: every status poll and OBF retry has a finite bound;
// never port infinite spin-waits from original peter_kernel or EC::wait_free.
struct R8EcLimits {
    unsigned maxStatusPolls = 10000;
    std::uint32_t pollDelayUs = 10;
    unsigned maxObfRetries = 4;
};

class R8EcTransport {
public:
    virtual ~R8EcTransport() = default;
    virtual int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) = 0;
    virtual int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) = 0;
    virtual int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) = 0;
    virtual int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) = 0;
    virtual int stopEc() = 0;
    virtual int startEc() = 0;
    virtual int readEcI2c(std::uint8_t addr, std::uint8_t reg,
                          std::uint8_t *buf, std::size_t len) = 0;
    virtual int writeEcI2c(std::uint8_t addr, std::uint8_t reg,
                           const std::uint8_t *buf, std::size_t len) = 0;
};

// RAII arbitration guard: guarantees startEc() runs whenever stopEc() succeeded,
// and surfaces any resume failure through resumeErrorOut without throwing.
class R8EcArbitrationGuard {
public:
    explicit R8EcArbitrationGuard(R8EcTransport *ec, int *resumeErrorOut = nullptr)
        : ec_(ec), resumeErrorOut_(resumeErrorOut), held_(false), acquireError_(0) {
        if (ec_) {
            acquireError_ = ec_->stopEc();
            held_ = (acquireError_ == 0);
        }
    }
    ~R8EcArbitrationGuard() { release(); }
    R8EcArbitrationGuard(const R8EcArbitrationGuard &) = delete;
    R8EcArbitrationGuard &operator=(const R8EcArbitrationGuard &) = delete;
    int acquireError() const { return acquireError_; }
    bool held() const { return held_; }
    int release() {
        if (!held_ || !ec_) return 0;
        held_ = false;
        const int rc = ec_->startEc();
        if (resumeErrorOut_ && *resumeErrorOut_ == 0) *resumeErrorOut_ = rc;
        return rc;
    }
private:
    R8EcTransport *ec_;
    int *resumeErrorOut_;
    bool held_;
    int acquireError_;
};

// ---------------------------------------------------------------------------
// SMBus / I2C Master Transport (MB_SMB & NVL_I2C_MASTER)
// ---------------------------------------------------------------------------
enum class R8BusProbeStatus { Miss, Hit, BusError };

struct R8BusStatus {
    int error = 0;
    unsigned polls = 0;
    std::uint32_t rawStatus = 0;
};

class R8SmbusI2cTransport {
public:
    virtual ~R8SmbusI2cTransport() = default;
    // Address probe (MB_SMB::valid_address) distinguishing Hit / Miss / BusError.
    virtual R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *diag = nullptr) = 0;
    virtual int readByte(std::uint8_t address, std::uint8_t command,
                         std::uint8_t &out, R8BusStatus *diag = nullptr) = 0;
    virtual int writeByte(std::uint8_t address, std::uint8_t command,
                          std::uint8_t value, R8BusStatus *diag = nullptr) = 0;
    virtual int readWord(std::uint8_t address, std::uint8_t command,
                         std::uint16_t &out, R8BusStatus *diag = nullptr) = 0;
    virtual int writeWord(std::uint8_t address, std::uint8_t command,
                          std::uint16_t value, R8BusStatus *diag = nullptr) = 0;
    virtual int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                          std::uint8_t *out, std::size_t outLen, R8BusStatus *diag = nullptr) = 0;
    virtual int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                           const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag = nullptr) = 0;
    virtual int resetController() = 0;
};

struct NvlI2cConfig {
    std::uint64_t mmioBase = 0;
    unsigned maxBusyPolls = 10000;
    std::uint32_t pollDelayUs = 10;
};

// ---------------------------------------------------------------------------
// VRM Controller Contract (VRM_PARENT, vrm1356, vrm2308, vrm2825, vrm3701)
// ---------------------------------------------------------------------------
enum class R8VrmFamily {
    Unknown,
    Vrm1356,
    Vrm1928,
    Vrm1929,
    Vrm192c,
    Vrm2206,
    Vrm2308,
    Vrm2825,
    Vrm2901,
    Vrm3701
};

struct R8VrmTransferResult {
    int error = 0;
    int resumeError = 0;
    bool writeAttempted = false;
    bool readbackVerified = false;
    std::uint32_t rawValue = 0;
    double scaledValue = 0.0;
};

class R8VrmController {
public:
    virtual ~R8VrmController() = default;
    virtual R8VrmFamily family() const = 0;
    virtual std::uint8_t address() const = 0;
    virtual int setLoopOrPage(std::uint8_t pageOrLoop) = 0;
    virtual R8VrmTransferResult readWord(std::uint16_t reg) = 0;
    virtual R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) = 0;
    virtual R8VrmTransferResult readDword(std::uint16_t reg) = 0;
    virtual R8VrmTransferResult writeDword(std::uint16_t reg, std::uint32_t value) = 0;
    virtual R8VrmTransferResult disableOcp(unsigned channel) = 0;
    // Matches vrm1356::wr_svid_cmd(page, cmd, data) (3-argument contract).
    virtual R8VrmTransferResult writeSvidCmd(std::uint8_t page, std::uint8_t cmd,
                                             std::uint32_t data) = 0;
};

} }
