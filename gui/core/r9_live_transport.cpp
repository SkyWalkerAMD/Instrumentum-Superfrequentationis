// SPDX-License-Identifier: GPL-2.0-only
#include "r9_live_transport.h"

#include <cerrno>
#include <utility>

namespace octool { namespace core {

namespace {

// Owns the layered transport instances in exact dependency order so destruction
// always tears down upper transports before `lowLevel` and `clock`.
struct R9TransportGraphOwner {
    std::shared_ptr<R8Clock> clock;
    std::shared_ptr<R8LowLevelBus> lowLevel;
    std::unique_ptr<R8EcPortTransport> ecPort;
    std::unique_ptr<R8EcSmbusTransport> ecSmbus;
    std::unique_ptr<R8MbSmbTransport> mbSmb;
    std::unique_ptr<R8NvlI2cMaster> nvlI2c;
    std::unique_ptr<R8AmdFchSmbTransport> amdFchSmb;
};

struct R9AmdFchSmbOwner {
    std::shared_ptr<R8LowLevelBus> lowLevel;
    std::unique_ptr<R8AmdFchSmbTransport> transport;
};

struct R9MbSmbOwner {
    std::shared_ptr<R8LowLevelBus> lowLevel;
    std::unique_ptr<R8MbSmbTransport> transport;
};

} // namespace

R9CallbackLowLevelBus::R9CallbackLowLevelBus(ExecFn execFn,
                                             CpuIdFn cpuidFn,
                                             CheckpointFn checkpointFn,
                                             std::shared_ptr<R8Clock> clock)
    : execFn_(std::move(execFn)),
      cpuidFn_(std::move(cpuidFn)),
      checkpointFn_(std::move(checkpointFn)),
      clock_(clock ? std::move(clock) : std::shared_ptr<R8Clock>(new R8SystemClock())) {}

int R9CallbackLowLevelBus::checkpoint() const {
    CheckpointFn fn;
    bool hasAnyCallback = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fn = checkpointFn_;
        hasAnyCallback = static_cast<bool>(execFn_) || static_cast<bool>(cpuidFn_);
    }
    if (fn) return fn();
    return hasAnyCallback ? 0 : -EACCES;
}

Reply R9CallbackLowLevelBus::executeChecked(const Request &req) {
    Reply reply;
    const int cp = checkpoint();
    if (cp != 0) {
        reply.error = cp;
        reply.value = 0;
        return reply;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!execFn_) {
        reply.error = -EACCES;
        reply.value = 0;
        return reply;
    }
    reply = execFn_(req);
    if (reply.error != 0) {
        reply.value = 0;
    }
    return reply;
}

int R9CallbackLowLevelBus::ioRead(std::uint16_t port, int width, std::uint32_t &out) {
    out = 0;
    Request req;
    req.space = Space::Io;
    req.write = false;
    req.address = port;
    req.width = width;
    const Reply reply = executeChecked(req);
    if (reply.error == 0) out = static_cast<std::uint32_t>(reply.value);
    return reply.error;
}

int R9CallbackLowLevelBus::ioWrite(std::uint16_t port, int width, std::uint32_t value) {
    Request req;
    req.space = Space::Io;
    req.write = true;
    req.address = port;
    req.width = width;
    req.value = value;
    return executeChecked(req).error;
}

int R9CallbackLowLevelBus::ecRead(std::uint8_t index, std::uint8_t &out) {
    out = 0;
    Request req;
    req.space = Space::Ec;
    req.write = false;
    req.address = index;
    req.width = 1;
    const Reply reply = executeChecked(req);
    if (reply.error == 0) out = static_cast<std::uint8_t>(reply.value & 0xffu);
    return reply.error;
}

int R9CallbackLowLevelBus::ecWrite(std::uint8_t index, std::uint8_t value) {
    Request req;
    req.space = Space::Ec;
    req.write = true;
    req.address = index;
    req.width = 1;
    req.value = value;
    return executeChecked(req).error;
}

int R9CallbackLowLevelBus::memRead(std::uint64_t phys, int width, std::uint64_t &out) {
    out = 0;
    Request req;
    req.space = Space::Memory;
    req.write = false;
    req.address = phys;
    req.width = width;
    const Reply reply = executeChecked(req);
    if (reply.error == 0) out = reply.value;
    return reply.error;
}

int R9CallbackLowLevelBus::memWrite(std::uint64_t phys, int width, std::uint64_t value) {
    Request req;
    req.space = Space::Memory;
    req.write = true;
    req.address = phys;
    req.width = width;
    req.value = value;
    return executeChecked(req).error;
}

int R9CallbackLowLevelBus::pciRead(unsigned bus, unsigned dev, unsigned fn,
                                   std::uint16_t off, int width, std::uint32_t &out) {
    out = 0;
    Request req;
    req.space = Space::Pci;
    req.write = false;
    req.bus = bus;
    req.device = dev;
    req.function = fn;
    req.address = off;
    req.width = width;
    const Reply reply = executeChecked(req);
    if (reply.error == 0) out = static_cast<std::uint32_t>(reply.value);
    return reply.error;
}

int R9CallbackLowLevelBus::pciWrite(unsigned bus, unsigned dev, unsigned fn,
                                    std::uint16_t off, int width, std::uint32_t value) {
    Request req;
    req.space = Space::Pci;
    req.write = true;
    req.bus = bus;
    req.device = dev;
    req.function = fn;
    req.address = off;
    req.width = width;
    req.value = value;
    return executeChecked(req).error;
}

int R9CallbackLowLevelBus::msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) {
    out = 0;
    Request req;
    req.space = Space::Msr;
    req.write = false;
    req.cpu = cpu;
    req.address = reg;
    req.width = 8;
    const Reply reply = executeChecked(req);
    if (reply.error == 0) out = reply.value;
    return reply.error;
}

int R9CallbackLowLevelBus::msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) {
    Request req;
    req.space = Space::Msr;
    req.write = true;
    req.cpu = cpu;
    req.address = reg;
    req.width = 8;
    req.value = value;
    return executeChecked(req).error;
}

CpuIdReply R9CallbackLowLevelBus::cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) {
    CpuIdReply reply;
    const int cp = checkpoint();
    if (cp != 0) {
        reply.error = cp;
        return reply;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!cpuidFn_) {
        reply.error = -EACCES;
        return reply;
    }
    reply = cpuidFn_(cpu, leaf, subleaf);
    if (reply.error != 0) {
        for (int i = 0; i < 4; ++i) reply.words[i] = 0;
    }
    return reply;
}

R8Clock &R9CallbackLowLevelBus::clock() {
    return *clock_;
}

R8VrmFactoryDeps R9LiveTransportBundle::makeVrmFactoryDeps(bool isStrixHalo,
                                                           R8ExecutionMode mode) const {
    R8VrmFactoryDeps deps;
    deps.ec = ec.get();
    deps.ecPort = ecPort.get();
    deps.ecSmbus = ecSmbus.get();
    deps.ecSmbusConcrete = ecSmbusConcrete.get();
    deps.nvlI2c = nvlI2c.get();
    deps.mbSmb = mbSmb.get();
    deps.isStrixHalo = isStrixHalo;
    deps.mode = mode;
    return deps;
}

R9LiveTransportBundle makeR9LiveTransportBundleFromBus(
    std::shared_ptr<R8LowLevelBus> lowLevel,
    const R9LiveTransportConfig &config,
    std::shared_ptr<R8Clock> clockOverride) {
    R9LiveTransportBundle bundle;
    if (!lowLevel) {
        bundle.clock = clockOverride;
        return bundle;
    }

    auto owner = std::make_shared<R9TransportGraphOwner>();
    owner->clock = clockOverride
                       ? std::move(clockOverride)
                       : std::shared_ptr<R8Clock>(lowLevel, &lowLevel->clock());
    owner->lowLevel = std::move(lowLevel);
    owner->ecPort.reset(new R8EcPortTransport(*owner->lowLevel, config.ecConfig));
    owner->ecSmbus.reset(new R8EcSmbusTransport(*owner->ecPort));
    owner->mbSmb.reset(new R8MbSmbTransport(*owner->lowLevel, config.mbSmbConfig));
    if (config.useLegacyNvlConfig) {
        owner->nvlI2c.reset(new R8NvlI2cMaster(*owner->lowLevel, config.legacyNvlI2cConfig));
    } else {
        owner->nvlI2c.reset(new R8NvlI2cMaster(*owner->lowLevel, config.nvlI2cConfig));
    }
    if (config.autoDiscoverAmdFchSmb) {
        R8AmdFchSmbConfig fchCfg;
        if (R8AmdFchSmbTransport::discover(*owner->lowLevel, fchCfg) == 0) {
            fchCfg.maxBusyPolls = config.amdFchSmbConfig.maxBusyPolls;
            fchCfg.maxDonePolls = config.amdFchSmbConfig.maxDonePolls;
            fchCfg.pollDelayUs = config.amdFchSmbConfig.pollDelayUs;
            fchCfg.mode = config.amdFchSmbConfig.mode;
            owner->amdFchSmb.reset(new R8AmdFchSmbTransport(*owner->lowLevel, fchCfg));
        }
    } else if (config.enableAmdFchSmb) {
        owner->amdFchSmb.reset(new R8AmdFchSmbTransport(*owner->lowLevel, config.amdFchSmbConfig));
    }

    bundle.clock = std::shared_ptr<R8Clock>(owner, owner->clock.get());
    bundle.lowLevel = std::shared_ptr<R8LowLevelBus>(owner, owner->lowLevel.get());
    bundle.ecPort = std::shared_ptr<R8EcPortTransport>(owner, owner->ecPort.get());
    bundle.ec = std::shared_ptr<R8EcTransport>(owner, owner->ecPort.get());
    bundle.ecSmbusConcrete = std::shared_ptr<R8EcSmbusTransport>(owner, owner->ecSmbus.get());
    bundle.ecSmbus = std::shared_ptr<R8SmbusI2cTransport>(owner, owner->ecSmbus.get());
    bundle.mbSmbConcrete = std::shared_ptr<R8MbSmbTransport>(owner, owner->mbSmb.get());
    bundle.mbSmb = std::shared_ptr<R8SmbusI2cTransport>(owner, owner->mbSmb.get());
    bundle.nvlI2cConcrete = std::shared_ptr<R8NvlI2cMaster>(owner, owner->nvlI2c.get());
    bundle.nvlI2c = std::shared_ptr<R8SmbusI2cTransport>(owner, owner->nvlI2c.get());
    if (owner->amdFchSmb) {
        bundle.amdFchSmbConcrete = std::shared_ptr<R8AmdFchSmbTransport>(owner, owner->amdFchSmb.get());
        bundle.amdFchSmb = std::shared_ptr<R8SmbusI2cTransport>(owner, owner->amdFchSmb.get());
        bundle.hasAmdFchSmb = true;
    }
    return bundle;
}

R9LiveTransportBundle makeR9LiveTransportBundle(
    R9CallbackLowLevelBus::ExecFn execFn,
    R9CallbackLowLevelBus::CpuIdFn cpuidFn,
    R9CallbackLowLevelBus::CheckpointFn checkpointFn,
    const R9LiveTransportConfig &config,
    std::shared_ptr<R8Clock> clock) {
    std::shared_ptr<R8Clock> resolvedClock =
        clock ? std::move(clock) : std::shared_ptr<R8Clock>(new R8SystemClock());
    std::shared_ptr<R8LowLevelBus> bus(new R9CallbackLowLevelBus(
        std::move(execFn), std::move(cpuidFn), std::move(checkpointFn), resolvedClock));
    return makeR9LiveTransportBundleFromBus(std::move(bus), config, std::move(resolvedClock));
}

bool ensureAmdFchSmb(R9LiveTransportBundle &bundle, int *errorOut) {
    if (errorOut) *errorOut = 0;
    if (bundle.hasAmdFchSmb && bundle.amdFchSmbConcrete && bundle.amdFchSmb) {
        return true;
    }
    if (!bundle.lowLevel) {
        if (errorOut) *errorOut = -ENODEV;
        return false;
    }
    R8AmdFchSmbConfig cfg;
    const int rc = R8AmdFchSmbTransport::discover(*bundle.lowLevel, cfg);
    if (rc != 0) {
        if (errorOut) *errorOut = rc;
        return false;
    }
    auto fchOwner = std::make_shared<R9AmdFchSmbOwner>();
    fchOwner->lowLevel = bundle.lowLevel;
    fchOwner->transport.reset(new R8AmdFchSmbTransport(*fchOwner->lowLevel, cfg));
    bundle.amdFchSmbConcrete =
        std::shared_ptr<R8AmdFchSmbTransport>(fchOwner, fchOwner->transport.get());
    bundle.amdFchSmb =
        std::shared_ptr<R8SmbusI2cTransport>(fchOwner, fchOwner->transport.get());
    bundle.hasAmdFchSmb = true;
    return true;
}

bool ensureMbSmb(R9LiveTransportBundle &bundle, int *errorOut) {
    if (errorOut) *errorOut = 0;
    if (bundle.mbSmbDiscovered && bundle.mbSmbConcrete && bundle.mbSmb) {
        return true;
    }
    if (!bundle.lowLevel) {
        if (errorOut) *errorOut = -ENODEV;
        return false;
    }
    R8MbSmbConfig cfg;
    const int rc = R8MbSmbTransport::discover(*bundle.lowLevel, false, false, cfg);
    if (rc != 0) {
        if (errorOut) *errorOut = rc;
        return false;
    }
    if (bundle.mbSmbConcrete) {
        const R8MbSmbConfig &prev = bundle.mbSmbConcrete->config();
        cfg.maxBusyPolls = prev.maxBusyPolls;
        cfg.busyPollDelayUs = prev.busyPollDelayUs;
        cfg.maxTransferPolls = prev.maxTransferPolls;
        cfg.transferPollDelayUs = prev.transferPollDelayUs;
        cfg.maxRetries = prev.maxRetries;
        cfg.mode = prev.mode;
    }
    auto smbOwner = std::make_shared<R9MbSmbOwner>();
    smbOwner->lowLevel = bundle.lowLevel;
    smbOwner->transport.reset(new R8MbSmbTransport(*smbOwner->lowLevel, cfg));
    bundle.mbSmbConcrete =
        std::shared_ptr<R8MbSmbTransport>(smbOwner, smbOwner->transport.get());
    bundle.mbSmb =
        std::shared_ptr<R8SmbusI2cTransport>(smbOwner, smbOwner->transport.get());
    bundle.mbSmbDiscovered = true;
    return true;
}

} } // namespace octool::core
