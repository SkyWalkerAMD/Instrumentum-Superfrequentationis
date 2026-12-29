// SPDX-License-Identifier: GPL-2.0-only
#include "linux_hwio.h"
#include "linux_cpu.h"
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace octool {
namespace platform {
namespace {

#if defined(__GNUC__) || defined(__clang__)
typedef std::uint16_t __attribute__((aligned(1))) HwioU16Ua;
typedef std::uint32_t __attribute__((aligned(1))) HwioU32Ua;
typedef std::uint64_t __attribute__((aligned(1))) HwioU64Ua;
#else
typedef std::uint16_t HwioU16Ua;
typedef std::uint32_t HwioU32Ua;
typedef std::uint64_t HwioU64Ua;
#endif

int negErrnoOrEio()
{
    return errno > 0 ? -errno : -EIO;
}

class LinuxHardwareBackend final : public core::HardwareBackend {
public:
    explicit LinuxHardwareBackend(hwio_t *handle) : handle_(handle) {}
    ~LinuxHardwareBackend() override {
        if (roMemFd_ >= 0) {
            close(roMemFd_);
            roMemFd_ = -1;
        }
        hwio_close(handle_);
    }

    core::Reply execute(const core::Request &r) override {
        core::Reply result;
        // Defend the adapter as well as the service: direct callers must not
        // truncate addresses, PCI fields or register values before the HAL.
        if (core::validateRequest(r) != core::ValidationError::None) {
            result.error = -EINVAL; return result;
        }
        if (!handle_) { result.error = -ENOMEM; return result; }
        std::uint64_t value = 0;
        std::uint32_t pci = 0;
        switch (r.space) {
        case core::Space::Msr:
            result.error = r.write ? hwio_wrmsr(handle_, r.cpu, std::uint32_t(r.address), r.value) :
                hwio_rdmsr(handle_, r.cpu, std::uint32_t(r.address), &value);
            break;
        case core::Space::Memory:
            if (r.write) {
                result.error = hwio_mem_write(handle_, r.address, r.width, r.value);
            } else {
                result.error = hwio_mem_read(handle_, r.address, r.width, &value);
                if ((result.error == -EAGAIN || result.error == -EINVAL) &&
                    hwio_backend_for(handle_, HWIO_FAM_MMIO) == HWIO_BE_DIRECT) {
                    std::uint64_t wbValue = 0;
                    if (readDirectMemWb(r.address, r.width, wbValue) == 0) {
                        value = wbValue;
                        result.error = 0;
                    }
                }
            }
            break;
        case core::Space::Pci: {
            const auto bus = static_cast<std::uint8_t>(r.bus);
            const auto device = static_cast<std::uint8_t>(r.device);
            const auto function = static_cast<std::uint8_t>(r.function);
            const auto offset = static_cast<std::uint16_t>(r.address);
            result.error = r.write ? hwio_pci_write(handle_, bus, device, function, offset,
                                                    r.width, std::uint32_t(r.value)) :
                hwio_pci_read(handle_, bus, device, function, offset, r.width, &pci);
            value = pci;
            break;
        }
        case core::Space::Io: {
            std::uint32_t ioVal = 0;
            const auto port = static_cast<std::uint16_t>(r.address);
            result.error = r.write ? hwio_io_write(handle_, port, r.width, static_cast<std::uint32_t>(r.value)) :
                hwio_io_read(handle_, port, r.width, &ioVal);
            value = ioVal;
            break;
        }
        case core::Space::Ec: {
            std::uint8_t ecVal = 0;
            const auto index = static_cast<std::uint8_t>(r.address);
            result.error = r.write ? hwio_ec_write(handle_, index, static_cast<std::uint8_t>(r.value)) :
                hwio_ec_read(handle_, index, &ecVal);
            value = ecVal;
            break;
        }
        }
        if (!result.error) result.value = r.write ? r.value : value;
        return result;
    }

    core::Reply readEcBank(std::uint8_t bank, std::uint8_t index) override {
        core::Reply result;
        if (!handle_) { result.error = -ENOMEM; return result; }
        std::uint8_t ecVal = 0;
        result.error = hwio_ec_bank_read(handle_, bank, index, &ecVal);
        if (!result.error) result.value = ecVal;
        return result;
    }

    core::Reply writeEcBank(std::uint8_t bank, std::uint8_t index, std::uint8_t value) override {
        core::Reply result;
        if (!handle_) { result.error = -ENOMEM; return result; }
        result.error = hwio_ec_bank_write(handle_, bank, index, value);
        if (!result.error) result.value = value;
        return result;
    }

    core::CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) override {
        core::CpuIdReply reply;
        if (!handle_) { reply.error = -ENOMEM; return reply; }
        if (hwio_backend_for(handle_, HWIO_FAM_CPU) == HWIO_BE_MODULE) {
            reply.error = hwio_cpuid(handle_, cpu, leaf, subleaf, reply.words);
        } else {
            // The direct HAL uses the calling CPU. Pin only this worker and
            // restore its affinity before returning it to the caller's pool.
            reply.error = onLinuxCpu(cpu, [&] { return hwio_cpuid(handle_, cpu, leaf, subleaf, reply.words); });
        }
        if (reply.error) for (auto &word : reply.words) word = 0;
        return reply;
    }

    core::Backend backend(core::Space space) const override {
        if (!handle_) return core::Backend::Unavailable;
        enum hwio_family family = HWIO_FAM_PCI;
        switch (space) {
        case core::Space::Msr: family = HWIO_FAM_MSR; break;
        case core::Space::Memory: family = HWIO_FAM_MMIO; break;
        case core::Space::Pci: family = HWIO_FAM_PCI; break;
        case core::Space::Io: family = HWIO_FAM_IO; break;
        case core::Space::Ec: family = HWIO_FAM_EC; break;
        }
        switch (hwio_backend_for(handle_, family)) {
        case HWIO_BE_MODULE: return core::Backend::Module;
        case HWIO_BE_DIRECT: return core::Backend::Direct;
        default: return core::Backend::Unavailable;
        }
    }
private:
    int readDirectMemWb(std::uint64_t phys, int width, std::uint64_t &out) {
        if (width != 1 && width != 2 && width != 4 && width != 8)
            return -EINVAL;
        if (phys > std::numeric_limits<std::uint64_t>::max() - static_cast<std::uint64_t>(width - 1))
            return -EINVAL;

        const long pg = sysconf(_SC_PAGESIZE);
        if (pg <= 0)
            return -EINVAL;
        const std::uint64_t pageSize = static_cast<std::uint64_t>(pg);
        const std::uint64_t pageMask = pageSize - 1;
        if ((pageSize & pageMask) != 0)
            return -EINVAL;

        const std::uint64_t baseU64 = phys & ~pageMask;
        const std::uint64_t offU64 = phys & pageMask;
        const std::uint64_t lenU64 = offU64 + static_cast<std::uint64_t>(width);
        const std::uint64_t mapBytes = (lenU64 > pageSize) ? (2ULL * pageSize) : pageSize;
        const std::uint64_t maxOff = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());

        if (maxOff < mapBytes || baseU64 > maxOff - (mapBytes - 1))
            return -EINVAL;
        if (offU64 > std::numeric_limits<std::size_t>::max() - static_cast<std::uint64_t>(width))
            return -EINVAL;

        const off_t base = static_cast<off_t>(baseU64);
        if (base < 0)
            return -EINVAL;
        const std::size_t off = static_cast<std::size_t>(offU64);
        const std::size_t length = static_cast<std::size_t>(lenU64);

        if (roMemFd_ < 0) {
            // Open /dev/mem read-only without O_SYNC so x86 PAT keeps the
            // write-back (WB) cache attribute on firmware-reserved DRAM (e.g.
            // AMD SMU PM tables) instead of failing UC- mapping with -EAGAIN.
            roMemFd_ = open("/dev/mem", O_RDONLY | O_CLOEXEC);
            if (roMemFd_ < 0)
                return negErrnoOrEio();
        }

        void *map = mmap(nullptr, length, PROT_READ, MAP_SHARED, roMemFd_, base);
        if (map == MAP_FAILED)
            return negErrnoOrEio();

        const volatile void *p = static_cast<const char *>(map) + off;
        switch (width) {
        case 1: out = *static_cast<const volatile std::uint8_t *>(p); break;
        case 2: out = *static_cast<const volatile HwioU16Ua *>(p); break;
        case 4: out = *static_cast<const volatile HwioU32Ua *>(p); break;
        case 8: out = *static_cast<const volatile HwioU64Ua *>(p); break;
        default: munmap(map, length); return -EINVAL;
        }
        munmap(map, length);
        return 0;
    }

    hwio_t *handle_;
    int roMemFd_ = -1;
};

} // namespace

std::unique_ptr<core::HardwareBackend> makeLinuxHardwareBackend(hwio_t *handle)
{
    return std::unique_ptr<core::HardwareBackend>(new LinuxHardwareBackend(handle));
}

std::unique_ptr<core::HardwareBackend> makeHardwareBackend()
{
    return makeLinuxHardwareBackend(hwio_open(nullptr));
}

} // namespace platform
} // namespace octool
