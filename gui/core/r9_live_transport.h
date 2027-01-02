// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "hardware.h"
#include "r8_bus_vrm.h"
#include "r8_hw_transport.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace octool { namespace core {

// Forward declarations for optional OS-device adapters attached to R9LiveTransportBundle.
// Force Sensor (both R8NvlPressureEngine & R8ForceSensorCompatController) operates directly
// over R8EcTransport (`bundle.ec`), matching r8_new_panels.h and r8_unported_panels.h.
class R8SerialTransport;
class R8CryoTransport;
class R8WheaLogSource;
using R8WheaSource = R8WheaLogSource;
class R8IgclBackend;
class R8SysfsTransport;
class R84ProcessAffinityBackend;
class R8I3cUartTransport;
class R8BluetoothTransport;

// ---------------------------------------------------------------------------
// Thread-safe, null-safe callback implementation of R8LowLevelBus.
// Routes all 5 register spaces (Io, Ec, Memory, Pci, Msr) + cpuid() through
// caller-supplied callbacks, returning -EACCES when callbacks are unset.
// ---------------------------------------------------------------------------
class R9CallbackLowLevelBus final : public R8LowLevelBus {
public:
    using ExecFn = std::function<Reply(const Request &)>;
    using CpuIdFn = std::function<CpuIdReply(unsigned, std::uint32_t, std::uint32_t)>;
    using CheckpointFn = std::function<int()>;

    R9CallbackLowLevelBus(ExecFn execFn,
                          CpuIdFn cpuidFn,
                          CheckpointFn checkpointFn = CheckpointFn(),
                          std::shared_ptr<R8Clock> clock = std::shared_ptr<R8Clock>());

    int checkpoint() const override;
    int ioRead(std::uint16_t port, int width, std::uint32_t &out) override;
    int ioWrite(std::uint16_t port, int width, std::uint32_t value) override;
    int ecRead(std::uint8_t index, std::uint8_t &out) override;
    int ecWrite(std::uint8_t index, std::uint8_t value) override;
    int memRead(std::uint64_t phys, int width, std::uint64_t &out) override;
    int memWrite(std::uint64_t phys, int width, std::uint64_t value) override;
    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int width, std::uint32_t &out) override;
    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int width, std::uint32_t value) override;
    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override;
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override;
    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf = 0) override;
    R8Clock &clock() override;

private:
    Reply executeChecked(const Request &req);

    ExecFn execFn_;
    CpuIdFn cpuidFn_;
    CheckpointFn checkpointFn_;
    std::shared_ptr<R8Clock> clock_;
    mutable std::mutex mutex_;
};

// Configuration for constructing a unified live transport graph.
struct R9LiveTransportConfig {
    R8EcPortConfig ecConfig;
    R8MbSmbConfig mbSmbConfig;
    R8NvlI2cMasterConfig nvlI2cConfig;
    bool useLegacyNvlConfig = false;
    NvlI2cConfig legacyNvlI2cConfig;
    R8AmdFchSmbConfig amdFchSmbConfig;
    bool enableAmdFchSmb = false;
    bool autoDiscoverAmdFchSmb = false;
};

// Unified live transport bundle shared verbatim by both GUI (HardwareAccess)
// and CLI (BackendFactory). Every core shared_ptr aliases one internal graph
// owner so widgets/workers keeping only a subset (e.g. `ec` or `ecSmbus`)
// never hold dangling references to `lowLevel` or `clock`.
struct R9LiveTransportBundle {
    std::shared_ptr<R8Clock> clock;
    std::shared_ptr<R8LowLevelBus> lowLevel;
    std::shared_ptr<R8EcPortTransport> ecPort;
    std::shared_ptr<R8EcTransport> ec;
    std::shared_ptr<R8EcSmbusTransport> ecSmbusConcrete;
    std::shared_ptr<R8SmbusI2cTransport> ecSmbus;
    std::shared_ptr<R8MbSmbTransport> mbSmbConcrete;
    std::shared_ptr<R8SmbusI2cTransport> mbSmb;
    bool mbSmbDiscovered = false;
    std::shared_ptr<R8NvlI2cMaster> nvlI2cConcrete;
    std::shared_ptr<R8SmbusI2cTransport> nvlI2c;
    std::shared_ptr<R8AmdFchSmbTransport> amdFchSmbConcrete;
    std::shared_ptr<R8SmbusI2cTransport> amdFchSmb;
    bool hasAmdFchSmb = false;
    std::string dmiBoardName;

    // Optional OS-device transports (lazily bound on Linux via attachLinuxR9Devices).
    std::shared_ptr<R8SerialTransport> serial;
    std::shared_ptr<R8CryoTransport> cryo;
    std::shared_ptr<R8WheaLogSource> whea;
    std::shared_ptr<R8IgclBackend> igcl;
    std::shared_ptr<R8SmbusI2cTransport> i2cDev;
    std::shared_ptr<R8SysfsTransport> pciSysfs;
    std::shared_ptr<R84ProcessAffinityBackend> affinityBackend;
    std::shared_ptr<R8I3cUartTransport> i3cUart;
    std::shared_ptr<R8BluetoothTransport> bluetooth;

    bool hasLowLevel() const { return static_cast<bool>(lowLevel); }

    R8VrmFactoryDeps makeVrmFactoryDeps(
        bool isStrixHalo = false,
        R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite) const;
};

// Builds a live transport graph over an existing R8LowLevelBus.
// Returns an empty bundle (except clock if provided) when lowLevel is null.
R9LiveTransportBundle makeR9LiveTransportBundleFromBus(
    std::shared_ptr<R8LowLevelBus> lowLevel,
    const R9LiveTransportConfig &config = R9LiveTransportConfig(),
    std::shared_ptr<R8Clock> clockOverride = std::shared_ptr<R8Clock>());

// Builds a live transport graph backed by R9CallbackLowLevelBus.
// Construction performs ZERO hardware reads/writes when autoDiscoverAmdFchSmb is false.
R9LiveTransportBundle makeR9LiveTransportBundle(
    R9CallbackLowLevelBus::ExecFn execFn,
    R9CallbackLowLevelBus::CpuIdFn cpuidFn,
    R9CallbackLowLevelBus::CheckpointFn checkpointFn = R9CallbackLowLevelBus::CheckpointFn(),
    const R9LiveTransportConfig &config = R9LiveTransportConfig(),
    std::shared_ptr<R8Clock> clock = std::shared_ptr<R8Clock>());

// Lazily discovers AMD FCH SMBus on `bundle.lowLevel` and attaches
// `bundle.amdFchSmbConcrete` / `bundle.amdFchSmb` / `bundle.hasAmdFchSmb`.
// Returns true if already attached or discovered; returns false (with optional
// `*errorOut` set to the discovery error, e.g. -ENODEV on non-AMD hosts) otherwise.
bool ensureAmdFchSmb(R9LiveTransportBundle &bundle, int *errorOut = nullptr);

// Lazily discovers Intel PCH SMBus (BAR4 I/O or BAR0 MMIO on PCI 00:1f.4) on
// `bundle.lowLevel` and rebinds `bundle.mbSmbConcrete` / `bundle.mbSmb` while
// preserving existing polling/retry/mode settings. Performs ZERO I/O in constructors.
bool ensureMbSmb(R9LiveTransportBundle &bundle, int *errorOut = nullptr);

// Upfront CPUID vendor check for Intel-only live commands/panels over a bundle.
// Protects EC/SMBus/VRM-only Intel paths too while allowing lowLevel==nullptr mocks.
inline int r9RequireIntelLiveHost(const R9LiveTransportBundle &bundle,
                                  std::string *vendorOut = nullptr) {
    if (vendorOut) vendorOut->clear();
    return bundle.lowLevel ? r8RequireIntelCpu(*bundle.lowLevel, vendorOut) : 0;
}

// Symmetric upfront CPUID vendor check for AMD-only live commands/panels over a bundle.
inline int r9RequireAmdLiveHost(const R9LiveTransportBundle &bundle,
                                std::string *vendorOut = nullptr) {
    if (vendorOut) vendorOut->clear();
    return bundle.lowLevel ? r8RequireAmdCpu(*bundle.lowLevel, vendorOut) : 0;
}

// Upfront Intel generation check over a live transport bundle.
inline int r9RequireIntelLiveGen(const R9LiveTransportBundle &bundle,
                                 std::uint32_t allowedMask,
                                 std::string *detailOut = nullptr) {
    if (detailOut) detailOut->clear();
    return bundle.lowLevel ? r8RequireIntelGen(*bundle.lowLevel, allowedMask, detailOut) : 0;
}

} } // namespace octool::core
