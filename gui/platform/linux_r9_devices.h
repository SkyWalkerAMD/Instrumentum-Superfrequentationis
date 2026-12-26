// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/r9_live_transport.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace octool { namespace platform {

// Pure Linux POSIX / sysfs lazy OS-device adapters for OCTool R9.
// INVARIANT: Constructing any factory object or calling attachLinuxR9Devices()
// performs ZERO open(), ioctl(), or dlopen() syscalls until a method is invoked.

std::shared_ptr<core::R8SerialTransport> makeLinuxPosixSerialTransport();
std::shared_ptr<core::R8CryoTransport> makeLinuxPosixCryoTransport();
std::shared_ptr<core::R8WheaLogSource> makeLinuxSysfsWheaSource(
    std::shared_ptr<core::R8LowLevelBus> bus = std::shared_ptr<core::R8LowLevelBus>());
std::shared_ptr<core::R8IgclBackend> makeLinuxDlopenIgclBackend();
std::shared_ptr<core::R8SmbusI2cTransport> makeLinuxI2cDevTransport(int busNum);
std::shared_ptr<core::R8SysfsTransport> makeLinuxPciSysfsTransport();
std::shared_ptr<core::R84ProcessAffinityBackend> makeLinuxProcessAffinityBackend();
std::shared_ptr<core::R8I3cUartTransport> makeLinuxI3cUartTransport(
    std::shared_ptr<core::R8Clock> clock = std::shared_ptr<core::R8Clock>());

struct LinuxCpuTopologyEntry {
    unsigned logicalCpu = 0;
    int physicalPackageId = -1;
    int coreId = -1;
    bool online = true;
};

struct LinuxAffinityOps {
    static int getProcessAffinity(std::uint32_t pid, std::vector<unsigned> &cpusOut);
    static int setProcessAffinity(std::uint32_t pid, const std::vector<unsigned> &cpus);
    static int queryOnlineTopology(std::vector<LinuxCpuTopologyEntry> &out);
};

// Populates all lazy Linux OS adapters on `bundle`. When defaultI2cBus >= 0,
// binds a lazy /dev/i2c-<defaultI2cBus> adapter (opened only upon first I/O).
void attachLinuxR9Devices(core::R9LiveTransportBundle &bundle, int defaultI2cBus = 0);

} } // namespace octool::platform
