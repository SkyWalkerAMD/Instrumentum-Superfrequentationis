// SPDX-License-Identifier: GPL-2.0-only
#include "linux_r9_devices.h"

#include "core/r8_route_actions.h"
#include "core/r8_unported_panels.h"
#include "core/r84_s07_ui_util.h"
#include "core/r84_s10_i3c.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <poll.h>
#include <sched.h>
#include <sstream>
#include <string>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <vector>

namespace octool { namespace platform {

namespace {

constexpr unsigned kMaxCpuCapacity = 1024u * 1024u;
constexpr std::size_t kMaxSysfsReadBytes = 64u * 1024u;
constexpr std::size_t kMaxSerialCaptureBytes = 4u * 1024u * 1024u;
constexpr std::size_t kMaxI2cBlockBytes = 512u;
constexpr std::uint32_t kCtlResultErrorLoad = 0x40000026u;

std::string trimAscii(const std::string &s) {
    const std::size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    const std::size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1u);
}

bool startsWith(const std::string &s, const char *prefix) {
    const std::size_t n = std::strlen(prefix);
    return s.size() >= n && s.compare(0, n, prefix) == 0;
}

bool isSafeDevicePath(const std::string &path) {
    if (path.empty()) return false;
    if (path.find('\0') != std::string::npos) return false;
    if (path.find("..") != std::string::npos) return false;
    return true;
}

int readSmallFile(const std::string &path, std::string &out, std::size_t maxBytes = kMaxSysfsReadBytes) {
    out.clear();
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -errno;
    std::string buf;
    char tmp[1024];
    for (;;) {
        const ssize_t n = ::read(fd, tmp, sizeof(tmp));
        if (n < 0) {
            if (errno == EINTR) continue;
            const int err = -errno;
            ::close(fd);
            return err;
        }
        if (n == 0) break;
        const std::size_t got = static_cast<std::size_t>(n);
        if (buf.size() + got > maxBytes) {
            ::close(fd);
            return -EFBIG;
        }
        buf.append(tmp, got);
    }
    ::close(fd);
    out = buf;
    return 0;
}

bool parseIntDecimal(const std::string &text, int &out) {
    const std::string t = trimAscii(text);
    if (t.empty()) return false;
    char *end = nullptr;
    errno = 0;
    const long val = std::strtol(t.c_str(), &end, 10);
    if (errno != 0 || end == t.c_str() || *end != '\0') return false;
    out = static_cast<int>(val);
    return true;
}

bool parseLongLongDecimal(const std::string &text, long long &out) {
    const std::string t = trimAscii(text);
    if (t.empty()) return false;
    char *end = nullptr;
    errno = 0;
    const long long val = std::strtoll(t.c_str(), &end, 10);
    if (errno != 0 || end == t.c_str() || *end != '\0') return false;
    out = val;
    return true;
}

bool mapPosixBaud(std::uint32_t baud, speed_t &out) {
    switch (baud) {
    case 9600u: out = B9600; return true;
    case 19200u: out = B19200; return true;
    case 38400u: out = B38400; return true;
    case 57600u: out = B57600; return true;
    case 115200u: out = B115200; return true;
#ifdef B230400
    case 230400u: out = B230400; return true;
#endif
#ifdef B460800
    case 460800u: out = B460800; return true;
#endif
#ifdef B500000
    case 500000u: out = B500000; return true;
#endif
#ifdef B576000
    case 576000u: out = B576000; return true;
#endif
#ifdef B921600
    case 921600u: out = B921600; return true;
#endif
#ifdef B1000000
    case 1000000u: out = B1000000; return true;
#endif
#ifdef B1152000
    case 1152000u: out = B1152000; return true;
#endif
#ifdef B1500000
    case 1500000u: out = B1500000; return true;
#endif
#ifdef B2000000
    case 2000000u: out = B2000000; return true;
#endif
#ifdef B2500000
    case 2500000u: out = B2500000; return true;
#endif
#ifdef B3000000
    case 3000000u: out = B3000000; return true;
#endif
#ifdef B3500000
    case 3500000u: out = B3500000; return true;
#endif
#ifdef B4000000
    case 4000000u: out = B4000000; return true;
#endif
    default:
        return false;
    }
}

int configureSerialFd(int fd, std::uint32_t txBaud, std::uint32_t rxBaud) {
    struct termios tio;
    std::memset(&tio, 0, sizeof(tio));
    if (::tcgetattr(fd, &tio) != 0) return -errno;
    ::cfmakeraw(&tio);
    tio.c_cflag |= (CLOCAL | CREAD | CS8);
    tio.c_cflag &= ~static_cast<tcflag_t>(PARENB | CSTOPB | CRTSCTS);
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;

    speed_t outSpeed = B115200;
    speed_t inSpeed = B115200;
    if (!mapPosixBaud(txBaud, outSpeed) || !mapPosixBaud(rxBaud, inSpeed)) {
        return -EINVAL;
    }
    if (::cfsetospeed(&tio, outSpeed) != 0) return -errno;
    if (::cfsetispeed(&tio, inSpeed) != 0) return -errno;
    if (::tcsetattr(fd, TCSANOW, &tio) != 0) return -errno;
    return 0;
}

int writeAllWithTimeout(int fd, const std::uint8_t *data, std::size_t len, int timeoutMs) {
    if (fd < 0) return -EBADF;
    if (len == 0) return 0;
    if (!data) return -EINVAL;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::size_t written = 0;
    while (written < len) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return -ETIMEDOUT;
        const int remainMs = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        const int pr = ::poll(&pfd, 1, remainMs > 0 ? remainMs : 1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (pr == 0) return -ETIMEDOUT;
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) return -EIO;
        const ssize_t n = ::write(fd, data + written, len - written);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -errno;
        }
        written += static_cast<std::size_t>(n);
    }
    return 0;
}

int readExactWithTimeout(int fd, std::uint8_t *buf, std::size_t len, int timeoutMs,
                         std::size_t *bytesReadOut = nullptr) {
    if (bytesReadOut) *bytesReadOut = 0;
    if (fd < 0) return -EBADF;
    if (len == 0) return 0;
    if (!buf) return -EINVAL;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::size_t got = 0;
    while (got < len) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            if (bytesReadOut) *bytesReadOut = got;
            return -ETIMEDOUT;
        }
        const int remainMs = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        const int pr = ::poll(&pfd, 1, remainMs > 0 ? remainMs : 1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            if (bytesReadOut) *bytesReadOut = got;
            return -errno;
        }
        if (pr == 0) {
            if (bytesReadOut) *bytesReadOut = got;
            return -ETIMEDOUT;
        }
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 && (pfd.revents & POLLIN) == 0) {
            if (bytesReadOut) *bytesReadOut = got;
            return -EIO;
        }
        const ssize_t n = ::read(fd, buf + got, len - got);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            if (bytesReadOut) *bytesReadOut = got;
            return -errno;
        }
        if (n == 0) {
            if (bytesReadOut) *bytesReadOut = got;
            return -EIO;
        }
        got += static_cast<std::size_t>(n);
    }
    if (bytesReadOut) *bytesReadOut = got;
    return 0;
}

std::vector<std::string> listTtyDevicePaths() {
    std::vector<std::string> ports;
    DIR *dir = ::opendir("/sys/class/tty");
    if (!dir) return ports;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        const std::string name(ent->d_name);
        if (startsWith(name, "ttyUSB") || startsWith(name, "ttyACM") || startsWith(name, "ttyS")) {
            ports.push_back("/dev/" + name);
        }
    }
    ::closedir(dir);
    std::sort(ports.begin(), ports.end());
    return ports;
}

// ---------------------------------------------------------------------------
// 1. POSIX Serial Transport (R8SerialTransport)
// ---------------------------------------------------------------------------
class LinuxPosixSerialTransport final : public core::R8SerialTransport {
public:
    LinuxPosixSerialTransport() : fd_(-1) {}
    ~LinuxPosixSerialTransport() override { closePort(); }

    std::vector<std::string> enumeratePorts() override {
        return listTtyDevicePaths();
    }

    int openPort(const std::string &port, std::uint32_t txBaud, std::uint32_t rxBaud) override {
        closePort();
        if (!isSafeDevicePath(port)) return -EINVAL;
        const int fd = ::open(port.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return -errno;
        const int cfgRc = configureSerialFd(fd, txBaud, rxBaud);
        if (cfgRc != 0) {
            ::close(fd);
            return cfgRc;
        }
        fd_ = fd;
        return 0;
    }

    int writeBytes(const std::uint8_t *data, std::size_t len) override {
        return writeAllWithTimeout(fd_, data, len, 500);
    }

    int readAvailable(std::vector<std::uint8_t> &out) override {
        out.clear();
        if (fd_ < 0) return -EBADF;
        struct pollfd pfd;
        pfd.fd = fd_;
        pfd.events = POLLIN;
        pfd.revents = 0;
        const int pr = ::poll(&pfd, 1, 20);
        if (pr < 0) return (errno == EINTR) ? 0 : -errno;
        if (pr == 0) return 0;
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 && (pfd.revents & POLLIN) == 0) {
            return -EIO;
        }
        std::uint8_t tmp[4096];
        for (;;) {
            const ssize_t n = ::read(fd_, tmp, sizeof(tmp));
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                return -errno;
            }
            if (n == 0) break;
            out.insert(out.end(), tmp, tmp + n);
            if (out.size() >= kMaxSysfsReadBytes) break;
        }
        return 0;
    }

    int captureBound(std::size_t packSize, std::vector<std::uint8_t> &out) override {
        out.clear();
        if (fd_ < 0) return -EBADF;
        if (packSize == 0 || packSize > kMaxSerialCaptureBytes) return -EINVAL;
        out.assign(packSize, static_cast<std::uint8_t>(0));
        std::size_t got = 0;
        const int rc = readExactWithTimeout(fd_, out.data(), packSize, 2000, &got);
        out.resize(got);
        return rc;
    }

    void closePort() override {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    int fd_;
};

// ---------------------------------------------------------------------------
// 2. POSIX Cryo Cooler Transport (R8CryoTransport)
// ---------------------------------------------------------------------------
class LinuxPosixCryoTransport final : public core::R8CryoTransport {
public:
    LinuxPosixCryoTransport() : fd_(-1) {}
    ~LinuxPosixCryoTransport() override { closeDevice(); }

    int openDevice(const std::string &port) override {
        closeDevice();
        if (!isSafeDevicePath(port)) return -EINVAL;
        const int fd = ::open(port.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return -errno;
        const int cfgRc = configureSerialFd(fd, 115200u, 115200u);
        if (cfgRc != 0) {
            ::close(fd);
            return cfgRc;
        }
        fd_ = fd;
        return 0;
    }

    int exchangeFrame(const std::uint8_t tx[8], std::uint8_t rx[8]) override {
        if (fd_ < 0) return -ENODEV;
        if (!tx || !rx) return -EINVAL;
        std::memset(rx, 0, 8u);
        int rc = writeAllWithTimeout(fd_, tx, 8u, 500);
        if (rc != 0) return rc;
        return readExactWithTimeout(fd_, rx, 8u, 500);
    }

    void closeDevice() override {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    int fd_;
};

// ---------------------------------------------------------------------------
// 3. Linux Sysfs WHEA / MCE / EDAC Source (R8WheaLogSource)
// ---------------------------------------------------------------------------
class LinuxSysfsWheaSource final : public core::R8WheaLogSource {
public:
    explicit LinuxSysfsWheaSource(std::shared_ptr<core::R8LowLevelBus> bus)
        : bus_(std::move(bus)) {}

    int fetchEventXmlLines(std::vector<std::string> &linesOut) override {
        linesOut.clear();
        // Linux uses /sys MCE & EDAC fallback rather than Windows EVTX XML.
        return 0;
    }

    int resolveApicToThread(std::uint32_t apicId, int &threadIdOut) override {
        threadIdOut = -1;
        std::ifstream cpuinfo("/proc/cpuinfo");
        if (!cpuinfo) return -ENOENT;
        int currentProc = -1;
        std::string line;
        while (std::getline(cpuinfo, line)) {
            const std::size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            const std::string key = trimAscii(line.substr(0, colon));
            const std::string val = trimAscii(line.substr(colon + 1u));
            int parsed = 0;
            if (key == "processor" && parseIntDecimal(val, parsed)) {
                currentProc = parsed;
            } else if ((key == "apicid" || key == "initial apicid") &&
                       currentProc >= 0 && parseIntDecimal(val, parsed) &&
                       parsed >= 0 && static_cast<std::uint32_t>(parsed) == apicId) {
                threadIdOut = currentProc;
                return 0;
            }
        }
        return -ENOENT;
    }

    int resolvePidToName(std::uint32_t pid, std::string &nameOut) override {
        nameOut.clear();
        std::string raw;
        const int rc = readSmallFile("/proc/" + std::to_string(pid) + "/comm", raw, 256u);
        if (rc != 0) return rc;
        nameOut = trimAscii(raw);
        return nameOut.empty() ? -ENOENT : 0;
    }

    int fetchLinuxMceFallback(std::vector<std::string> &mceLinesOut) override {
        mceLinesOut.clear();

        // 1. Read /sys/devices/system/machinecheck/machinecheck*
        DIR *mcDir = ::opendir("/sys/devices/system/machinecheck");
        if (mcDir) {
            std::vector<std::string> cpus;
            struct dirent *ent = nullptr;
            while ((ent = ::readdir(mcDir)) != nullptr) {
                const std::string name(ent->d_name);
                if (startsWith(name, "machinecheck")) cpus.push_back(name);
            }
            ::closedir(mcDir);
            std::sort(cpus.begin(), cpus.end());
            for (std::size_t i = 0; i < cpus.size(); ++i) {
                const std::string base = "/sys/devices/system/machinecheck/" + cpus[i];
                std::string checkInterval;
                std::string tolerant;
                std::string bank0;
                const int rcInt = readSmallFile(base + "/check_interval", checkInterval, 128u);
                const int rcTol = readSmallFile(base + "/tolerant", tolerant, 128u);
                const int rcB0 = readSmallFile(base + "/bank0", bank0, 128u);
                if (rcInt == 0 || rcTol == 0 || rcB0 == 0) {
                    std::ostringstream oss;
                    oss << cpus[i];
                    if (rcInt == 0) oss << " check_interval=" << trimAscii(checkInterval);
                    if (rcTol == 0) oss << " tolerant=" << trimAscii(tolerant);
                    if (rcB0 == 0) oss << " bank0=" << trimAscii(bank0);
                    mceLinesOut.push_back(oss.str());
                }
            }
        }

        // 2. Read /sys/devices/system/edac/mc/mc*
        DIR *edacDir = ::opendir("/sys/devices/system/edac/mc");
        if (edacDir) {
            std::vector<std::string> mcs;
            struct dirent *ent = nullptr;
            while ((ent = ::readdir(edacDir)) != nullptr) {
                const std::string name(ent->d_name);
                if (startsWith(name, "mc") && name.size() > 2u &&
                    std::isdigit(static_cast<unsigned char>(name[2]))) {
                    mcs.push_back(name);
                }
            }
            ::closedir(edacDir);
            std::sort(mcs.begin(), mcs.end());
            for (std::size_t i = 0; i < mcs.size(); ++i) {
                const std::string base = "/sys/devices/system/edac/mc/" + mcs[i];
                std::string mcName;
                std::string ceCount;
                std::string ueCount;
                const int rcName = readSmallFile(base + "/mc_name", mcName, 256u);
                const int rcCe = readSmallFile(base + "/ce_count", ceCount, 128u);
                const int rcUe = readSmallFile(base + "/ue_count", ueCount, 128u);
                if (rcName == 0 || rcCe == 0 || rcUe == 0) {
                    std::ostringstream oss;
                    oss << "edac/" << mcs[i];
                    if (rcName == 0) oss << " name=" << trimAscii(mcName);
                    if (rcCe == 0) oss << " ce_count=" << trimAscii(ceCount);
                    if (rcUe == 0) oss << " ue_count=" << trimAscii(ueCount);
                    mceLinesOut.push_back(oss.str());
                }
            }
        }

        // 3. Optional non-intrusive MSR_IA32_MCG_CAP read if lowLevel bus is live
        if (bus_ && mceLinesOut.empty()) {
            std::uint64_t mcgCap = 0;
            if (bus_->msrRead(0u, 0x179u, mcgCap) == 0 && (mcgCap & 0xffu) != 0u) {
                std::ostringstream oss;
                oss << "msr_mcg_cap banks=" << (mcgCap & 0xffu)
                    << " raw=0x" << std::hex << mcgCap;
                mceLinesOut.push_back(oss.str());
            }
        }

        return mceLinesOut.empty() ? -ENOENT : 0;
    }

private:
    std::shared_ptr<core::R8LowLevelBus> bus_;
};

// ---------------------------------------------------------------------------
// 4. Linux Lazy dlopen("libigcl.so") + DRM hwmon Fallback (R8IgclBackend)
//    ZERO DT_NEEDED on libigcl.so; zero syscalls in constructor.
// ---------------------------------------------------------------------------
class LinuxDlopenIgclBackend final : public core::R8IgclBackend {
public:
    LinuxDlopenIgclBackend() : dlHandle_(nullptr), initialized_(false) {}
    ~LinuxDlopenIgclBackend() override { close(); }

    int init(std::uint32_t &ctlResult) override {
        close();
        ctlResult = kCtlResultErrorLoad;

        // Probe optional libigcl.so dynamically (zero DT_NEEDED link dependency).
        dlHandle_ = ::dlopen("libigcl.so", RTLD_LAZY | RTLD_LOCAL);

        // Discover Intel DRM cards under /sys/class/drm/card* for read-only telemetry.
        scanIntelDrmCards();

        if (!dlHandle_ && cards_.empty()) {
            ctlResult = kCtlResultErrorLoad;
            return -ENOENT;
        }
        initialized_ = true;
        ctlResult = 0u;
        return 0;
    }

    int enumerateAdapters(std::vector<core::R8ArcAdapterInfo> &out) override {
        out.clear();
        if (!initialized_) return -ENODEV;
        for (std::size_t i = 0; i < cards_.size(); ++i) {
            out.push_back(core::R8ArcAdapterInfo(
                static_cast<std::uint32_t>(i),
                1u, // CTL_DEVICE_TYPE_GRAPHICS
                cards_[i].displayName));
        }
        return 0;
    }

    int setOverclockWaiver(std::uint32_t adapterIndex) override {
        if (!initialized_) return -ENODEV;
        if (adapterIndex >= cards_.size()) return -EINVAL;
        // Read-only sysfs fallback never enables GPU overclocking writes.
        return 0;
    }

    int readTelemetrySample(std::uint32_t adapterIndex,
                            core::R8ArcTelemetrySnapshot &out) override {
        out = core::R8ArcTelemetrySnapshot();
        if (!initialized_) return -ENODEV;
        if (adapterIndex >= cards_.size()) return -EINVAL;

        const DrmCardEntry &card = cards_[adapterIndex];
        bool anyData = false;

        // Read GT frequency if exposed by i915 / xe sysfs
        std::string text;
        long long val = 0;
        if (readSmallFile(card.cardPath + "/gt_act_freq_mhz", text, 64u) == 0 &&
            parseLongLongDecimal(text, val)) {
            out.power.gpuFreqMhz = static_cast<double>(val);
            anyData = true;
        } else if (readSmallFile(card.cardPath + "/gt_cur_freq_mhz", text, 64u) == 0 &&
                   parseLongLongDecimal(text, val)) {
            out.power.gpuFreqMhz = static_cast<double>(val);
            anyData = true;
        }

        // Read hwmon sensors if present
        if (!card.hwmonPath.empty()) {
            if (readSmallFile(card.hwmonPath + "/temp1_input", text, 64u) == 0 &&
                parseLongLongDecimal(text, val)) {
                const double c = static_cast<double>(val) / 1000.0;
                out.power.gpuTempC = c;
                out.temperatures.push_back(core::R8ArcTempSensor("Gpu_TSTS", true, c));
                anyData = true;
            }
            if (readSmallFile(card.hwmonPath + "/fan1_input", text, 64u) == 0 &&
                parseLongLongDecimal(text, val)) {
                const double rpm = static_cast<double>(val);
                out.power.fanSpeedRpm = rpm;
                out.fans.push_back(core::R8ArcFanSensor("Fan0", true, rpm));
                anyData = true;
            }
            if (readSmallFile(card.hwmonPath + "/in0_input", text, 64u) == 0 &&
                parseLongLongDecimal(text, val)) {
                out.power.gpuVoltageV = static_cast<double>(val) / 1000.0;
                anyData = true;
            }
            if (readSmallFile(card.hwmonPath + "/energy1_input", text, 64u) == 0 &&
                parseLongLongDecimal(text, val)) {
                out.power.gpuEnergyJ = static_cast<double>(val) / 1000000.0;
                anyData = true;
            }
            if (readSmallFile(card.hwmonPath + "/power1_cap", text, 64u) == 0 &&
                parseLongLongDecimal(text, val)) {
                out.powerDomains.push_back(core::R8ArcPowerDomain(
                    "PwrHandle0", true, 0.0, static_cast<double>(val) / 1000.0));
                anyData = true;
            }
        }

        if (out.power.gpuFreqMhz > 0.0) {
            out.frequencies.push_back(core::R8ArcFrequencyDomain(
                "Gpu_Hand", true, out.power.gpuFreqMhz, out.power.gpuFreqMhz,
                0.0, 0.0, 0.0, 0.0, 0u));
        }

        out.power.valid = anyData;
        return 0;
    }

    void close() override {
        if (dlHandle_) {
            ::dlclose(dlHandle_);
            dlHandle_ = nullptr;
        }
        cards_.clear();
        initialized_ = false;
    }

private:
    struct DrmCardEntry {
        std::string cardName;
        std::string cardPath;
        std::string hwmonPath;
        std::string displayName;
    };

    static std::string findFirstHwmon(const std::string &deviceDir) {
        const std::string hwmonRoot = deviceDir + "/hwmon";
        DIR *dir = ::opendir(hwmonRoot.c_str());
        if (!dir) return std::string();
        std::vector<std::string> names;
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(dir)) != nullptr) {
            const std::string n(ent->d_name);
            if (startsWith(n, "hwmon")) names.push_back(n);
        }
        ::closedir(dir);
        if (names.empty()) return std::string();
        std::sort(names.begin(), names.end());
        return hwmonRoot + "/" + names.front();
    }

    void scanIntelDrmCards() {
        cards_.clear();
        DIR *dir = ::opendir("/sys/class/drm");
        if (!dir) return;
        std::vector<std::string> cardNames;
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(dir)) != nullptr) {
            const std::string name(ent->d_name);
            if (!startsWith(name, "card")) continue;
            if (name.find('-') != std::string::npos) continue;
            if (name.size() <= 4u || !std::isdigit(static_cast<unsigned char>(name[4]))) continue;
            cardNames.push_back(name);
        }
        ::closedir(dir);
        std::sort(cardNames.begin(), cardNames.end());

        for (std::size_t i = 0; i < cardNames.size(); ++i) {
            const std::string cardPath = "/sys/class/drm/" + cardNames[i];
            const std::string devPath = cardPath + "/device";
            std::string vendor;
            if (readSmallFile(devPath + "/vendor", vendor, 64u) != 0) continue;
            const std::string v = trimAscii(vendor);
            if (v != "0x8086" && v != "0X8086") continue;

            std::string device;
            readSmallFile(devPath + "/device", device, 64u);
            DrmCardEntry entry;
            entry.cardName = cardNames[i];
            entry.cardPath = cardPath;
            entry.hwmonPath = findFirstHwmon(devPath);
            entry.displayName = "Intel DRM " + cardNames[i] +
                                (device.empty() ? std::string() : (" (0x8086:" + trimAscii(device) + ")"));
            cards_.push_back(entry);
        }
    }

    void *dlHandle_;
    bool initialized_;
    std::vector<DrmCardEntry> cards_;
};

// ---------------------------------------------------------------------------
// 5. Linux /dev/i2c-N Transport (R8SmbusI2cTransport)
//    Lazy open on first I/O call; expects OCTool 8-bit shifted slave addresses.
// ---------------------------------------------------------------------------
class LinuxI2cDevTransport final : public core::R8SmbusI2cTransport {
public:
    explicit LinuxI2cDevTransport(int busNum) : busNum_(busNum), fd_(-1) {}
    ~LinuxI2cDevTransport() override { closeFd(); }

    core::R8BusProbeStatus probeAddress(std::uint8_t address, core::R8BusStatus *diag) override {
        if (diag) *diag = core::R8BusStatus();
        int rc = ensureOpen();
        if (rc != 0) {
            if (diag) diag->error = rc;
            return core::R8BusProbeStatus::BusError;
        }
        rc = selectSlave(address);
        if (rc != 0) {
            if (diag) diag->error = rc;
            return core::R8BusProbeStatus::BusError;
        }
        union i2c_smbus_data data;
        std::memset(&data, 0, sizeof(data));
        struct i2c_smbus_ioctl_data args;
        std::memset(&args, 0, sizeof(args));
        args.read_write = I2C_SMBUS_READ;
        args.command = 0;
        args.size = I2C_SMBUS_BYTE;
        args.data = &data;
        if (::ioctl(fd_, I2C_SMBUS, &args) == 0) {
            return core::R8BusProbeStatus::Hit;
        }
        const int err = errno;
        if (err == ENXIO || err == EREMOTEIO) {
            if (diag) diag->error = -err;
            return core::R8BusProbeStatus::Miss;
        }
        if (diag) diag->error = -err;
        return core::R8BusProbeStatus::BusError;
    }

    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, core::R8BusStatus *diag) override {
        out = 0;
        if (diag) *diag = core::R8BusStatus();
        int rc = ensureOpen();
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
        rc = selectSlave(address);
        if (rc != 0) { if (diag) diag->error = rc; return rc; }

        union i2c_smbus_data data;
        std::memset(&data, 0, sizeof(data));
        struct i2c_smbus_ioctl_data args;
        std::memset(&args, 0, sizeof(args));
        args.read_write = I2C_SMBUS_READ;
        args.command = command;
        args.size = I2C_SMBUS_BYTE_DATA;
        args.data = &data;
        if (::ioctl(fd_, I2C_SMBUS, &args) != 0) {
            rc = -errno;
            if (diag) diag->error = rc;
            return rc;
        }
        out = data.byte;
        return 0;
    }

    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, core::R8BusStatus *diag) override {
        if (diag) *diag = core::R8BusStatus();
        int rc = ensureOpen();
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
        rc = selectSlave(address);
        if (rc != 0) { if (diag) diag->error = rc; return rc; }

        union i2c_smbus_data data;
        std::memset(&data, 0, sizeof(data));
        data.byte = value;
        struct i2c_smbus_ioctl_data args;
        std::memset(&args, 0, sizeof(args));
        args.read_write = I2C_SMBUS_WRITE;
        args.command = command;
        args.size = I2C_SMBUS_BYTE_DATA;
        args.data = &data;
        if (::ioctl(fd_, I2C_SMBUS, &args) != 0) {
            rc = -errno;
            if (diag) diag->error = rc;
            return rc;
        }
        return 0;
    }

    int readWord(std::uint8_t address, std::uint8_t command,
                 std::uint16_t &out, core::R8BusStatus *diag) override {
        out = 0;
        if (diag) *diag = core::R8BusStatus();
        int rc = ensureOpen();
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
        rc = selectSlave(address);
        if (rc != 0) { if (diag) diag->error = rc; return rc; }

        union i2c_smbus_data data;
        std::memset(&data, 0, sizeof(data));
        struct i2c_smbus_ioctl_data args;
        std::memset(&args, 0, sizeof(args));
        args.read_write = I2C_SMBUS_READ;
        args.command = command;
        args.size = I2C_SMBUS_WORD_DATA;
        args.data = &data;
        if (::ioctl(fd_, I2C_SMBUS, &args) != 0) {
            rc = -errno;
            if (diag) diag->error = rc;
            return rc;
        }
        out = data.word;
        return 0;
    }

    int writeWord(std::uint8_t address, std::uint8_t command,
                  std::uint16_t value, core::R8BusStatus *diag) override {
        if (diag) *diag = core::R8BusStatus();
        int rc = ensureOpen();
        if (rc != 0) { if (diag) diag->error = rc; return rc; }
        rc = selectSlave(address);
        if (rc != 0) { if (diag) diag->error = rc; return rc; }

        union i2c_smbus_data data;
        std::memset(&data, 0, sizeof(data));
        data.word = value;
        struct i2c_smbus_ioctl_data args;
        std::memset(&args, 0, sizeof(args));
        args.read_write = I2C_SMBUS_WRITE;
        args.command = command;
        args.size = I2C_SMBUS_WORD_DATA;
        args.data = &data;
        if (::ioctl(fd_, I2C_SMBUS, &args) != 0) {
            rc = -errno;
            if (diag) diag->error = rc;
            return rc;
        }
        return 0;
    }

    int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, core::R8BusStatus *diag) override {
        if (out && outLen > 0) std::memset(out, 0, outLen);
        if (diag) *diag = core::R8BusStatus();
        if ((cmdLen > 0 && !cmd) || (outLen > 0 && !out) ||
            cmdLen > kMaxI2cBlockBytes || outLen > kMaxI2cBlockBytes ||
            (cmdLen == 0 && outLen == 0)) {
            if (diag) diag->error = -EINVAL;
            return -EINVAL;
        }
        int rc = ensureOpen();
        if (rc != 0) { if (diag) diag->error = rc; return rc; }

        const std::uint16_t addr7 = static_cast<std::uint16_t>(address >> 1u);
        if (addr7 < 0x03u || addr7 > 0x77u) {
            if (diag) diag->error = -EINVAL;
            return -EINVAL;
        }

        std::vector<std::uint8_t> cmdCopy;
        if (cmdLen > 0) cmdCopy.assign(cmd, cmd + cmdLen);

        struct i2c_msg msgs[2];
        std::memset(msgs, 0, sizeof(msgs));
        std::uint32_t msgCount = 0;
        if (cmdLen > 0) {
            msgs[msgCount].addr = addr7;
            msgs[msgCount].flags = 0;
            msgs[msgCount].len = static_cast<std::uint16_t>(cmdLen);
            msgs[msgCount].buf = cmdCopy.data();
            ++msgCount;
        }
        if (outLen > 0) {
            msgs[msgCount].addr = addr7;
            msgs[msgCount].flags = I2C_M_RD;
            msgs[msgCount].len = static_cast<std::uint16_t>(outLen);
            msgs[msgCount].buf = out;
            ++msgCount;
        }
        struct i2c_rdwr_ioctl_data rdwr;
        std::memset(&rdwr, 0, sizeof(rdwr));
        rdwr.msgs = msgs;
        rdwr.nmsgs = msgCount;
        if (::ioctl(fd_, I2C_RDWR, &rdwr) < 0) {
            rc = -errno;
            if (out && outLen > 0) std::memset(out, 0, outLen);
            if (diag) diag->error = rc;
            return rc;
        }
        return 0;
    }

    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, core::R8BusStatus *diag) override {
        if (diag) *diag = core::R8BusStatus();
        if ((cmdLen > 0 && !cmd) || (dataLen > 0 && !data) ||
            cmdLen > kMaxI2cBlockBytes || dataLen > kMaxI2cBlockBytes ||
            cmdLen + dataLen == 0 || cmdLen + dataLen > kMaxI2cBlockBytes) {
            if (diag) diag->error = -EINVAL;
            return -EINVAL;
        }
        int rc = ensureOpen();
        if (rc != 0) { if (diag) diag->error = rc; return rc; }

        const std::uint16_t addr7 = static_cast<std::uint16_t>(address >> 1u);
        if (addr7 < 0x03u || addr7 > 0x77u) {
            if (diag) diag->error = -EINVAL;
            return -EINVAL;
        }

        std::vector<std::uint8_t> combined;
        combined.reserve(cmdLen + dataLen);
        if (cmdLen > 0) combined.insert(combined.end(), cmd, cmd + cmdLen);
        if (dataLen > 0) combined.insert(combined.end(), data, data + dataLen);

        struct i2c_msg msg;
        std::memset(&msg, 0, sizeof(msg));
        msg.addr = addr7;
        msg.flags = 0;
        msg.len = static_cast<std::uint16_t>(combined.size());
        msg.buf = combined.data();

        struct i2c_rdwr_ioctl_data rdwr;
        std::memset(&rdwr, 0, sizeof(rdwr));
        rdwr.msgs = &msg;
        rdwr.nmsgs = 1u;
        if (::ioctl(fd_, I2C_RDWR, &rdwr) < 0) {
            rc = -errno;
            if (diag) diag->error = rc;
            return rc;
        }
        return 0;
    }

    int resetController() override {
        closeFd();
        return 0;
    }

private:
    int ensureOpen() {
        if (fd_ >= 0) return 0;
        if (busNum_ < 0) return -EINVAL;
        const std::string path = "/dev/i2c-" + std::to_string(busNum_);
        const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) return -errno;
        fd_ = fd;
        return 0;
    }

    int selectSlave(std::uint8_t address8) {
        const unsigned long addr7 = static_cast<unsigned long>(address8 >> 1u);
        if (addr7 < 0x03ul || addr7 > 0x77ul) return -EINVAL;
        if (::ioctl(fd_, I2C_SLAVE, addr7) < 0) return -errno;
        return 0;
    }

    void closeFd() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    int busNum_;
    int fd_;
};

// ---------------------------------------------------------------------------
// 6. Linux PCI Sysfs Transport (R8SysfsTransport)
// ---------------------------------------------------------------------------
class LinuxPciSysfsTransport final : public core::R8SysfsTransport {
public:
    int listPciDevices(std::vector<core::MockPciSysfsDevice> &out) override {
        out.clear();
        DIR *dir = ::opendir("/sys/bus/pci/devices");
        if (!dir) return -errno;
        std::vector<std::string> bdfs;
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(dir)) != nullptr) {
            const std::string name(ent->d_name);
            if (name == "." || name == "..") continue;
            bdfs.push_back(name);
        }
        ::closedir(dir);
        std::sort(bdfs.begin(), bdfs.end());

        for (std::size_t i = 0; i < bdfs.size(); ++i) {
            const std::string base = "/sys/bus/pci/devices/" + bdfs[i];
            std::string vendor;
            std::string device;
            const int rcV = readSmallFile(base + "/vendor", vendor, 64u);
            const int rcD = readSmallFile(base + "/device", device, 64u);
            struct stat st;
            std::memset(&st, 0, sizeof(st));
            const bool bound = (::lstat((base + "/driver").c_str(), &st) == 0);
            const bool hasEnable = (::stat((base + "/enable").c_str(), &st) == 0);
            out.push_back(core::MockPciSysfsDevice(
                bdfs[i],
                trimAscii(vendor),
                trimAscii(device),
                bound,
                hasEnable,
                rcV == 0 && rcD == 0));
        }
        return 0;
    }

    int writeSysfs(const std::string &path, const std::string &value) override {
        if (!startsWith(path, "/sys/") || path.find("..") != std::string::npos ||
            path.find('\0') != std::string::npos) {
            return -EINVAL;
        }
        const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
        if (fd < 0) return -errno;
        const ssize_t n = ::write(fd, value.data(), value.size());
        const int writeErr = (n < 0) ? -errno : 0;
        const int closeErr = (::close(fd) != 0) ? -errno : 0;
        if (writeErr != 0) return writeErr;
        if (static_cast<std::size_t>(n) != value.size()) return -EIO;
        return closeErr;
    }
};

// ---------------------------------------------------------------------------
// 7. Linux Process Affinity Backend (R84ProcessAffinityBackend)
// ---------------------------------------------------------------------------
class LinuxProcessAffinityBackend final : public core::R84ProcessAffinityBackend {
public:
    int listProcesses(std::vector<core::R84ProcessEntry> &out) override {
        out.clear();
        DIR *dir = ::opendir("/proc");
        if (!dir) return -errno;
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(dir)) != nullptr) {
            const char *name = ent->d_name;
            if (!name || !std::isdigit(static_cast<unsigned char>(name[0]))) continue;
            bool allDigits = true;
            for (const char *p = name; *p; ++p) {
                if (!std::isdigit(static_cast<unsigned char>(*p))) {
                    allDigits = false;
                    break;
                }
            }
            if (!allDigits) continue;
            unsigned long pidVal = std::strtoul(name, nullptr, 10);
            if (pidVal == 0) continue;
            std::string comm;
            if (readSmallFile(std::string("/proc/") + name + "/comm", comm, 256u) == 0) {
                out.push_back(core::R84ProcessEntry(
                    static_cast<std::uint32_t>(pidVal), trimAscii(comm)));
            }
        }
        ::closedir(dir);
        std::sort(out.begin(), out.end(),
                  [](const core::R84ProcessEntry &a, const core::R84ProcessEntry &b) {
                      return a.pid < b.pid;
                  });
        return 0;
    }

    int setProcessAffinity(std::uint32_t pid, const core::R84CpuMask &mask) override {
        return LinuxAffinityOps::setProcessAffinity(pid, mask.cpuIds);
    }
};

// ---------------------------------------------------------------------------
// 8. Linux I3C USB-CDC UART Transport (R8I3cUartTransport)
// ---------------------------------------------------------------------------
class LinuxI3cUartTransport final : public core::R8I3cUartTransport {
public:
    explicit LinuxI3cUartTransport(std::shared_ptr<core::R8Clock> clock)
        : clock_(clock ? std::move(clock) : std::shared_ptr<core::R8Clock>(new core::R8SystemClock())),
          fd_(-1),
          timeoutMs_(kDefaultTimeoutMs) {}

    ~LinuxI3cUartTransport() override { closePort(); }

    std::vector<core::R8UsbSerialDevice> enumerateDevices() override {
        std::vector<core::R8UsbSerialDevice> out;
        const std::vector<std::string> paths = listTtyDevicePaths();
        for (std::size_t i = 0; i < paths.size(); ++i) {
            const std::size_t slash = paths[i].rfind('/');
            const std::string ttyName = (slash == std::string::npos) ? paths[i] : paths[i].substr(slash + 1u);
            std::string vid;
            std::string pid;
            const std::string base = "/sys/class/tty/" + ttyName + "/device";
            const char *const rels[3] = {"/..", "/../..", "/../../.."};
            for (int depth = 0; depth < 3; ++depth) {
                const std::string dir = base + rels[depth];
                if (readSmallFile(dir + "/idVendor", vid, 32u) == 0 &&
                    readSmallFile(dir + "/idProduct", pid, 32u) == 0) {
                    vid = trimAscii(vid);
                    pid = trimAscii(pid);
                    break;
                }
            }
            out.push_back(core::R8UsbSerialDevice(paths[i], vid, pid));
        }
        return out;
    }

    int openPort(const std::string &devPath,
                 std::uint32_t baudRate,
                 std::uint32_t timeoutMs) override {
        closePort();
        if (!isSafeDevicePath(devPath)) return -EINVAL;
        const int fd = ::open(devPath.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return -errno;
        const int cfgRc = configureSerialFd(fd, baudRate, baudRate);
        if (cfgRc != 0) {
            ::close(fd);
            return cfgRc;
        }
        fd_ = fd;
        timeoutMs_ = timeoutMs > 0u ? timeoutMs : kDefaultTimeoutMs;
        return 0;
    }

    void closePort() override {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    bool isConnected() const override { return fd_ >= 0; }

    int send64(const std::uint8_t frame[64]) override {
        if (fd_ < 0) return -ENODEV;
        const int rc = writeAllWithTimeout(fd_, frame, 64u, static_cast<int>(timeoutMs_));
        return (rc == 0) ? 64 : rc;
    }

    int receive64(std::uint8_t out[64], std::size_t maxLen) override {
        if (fd_ < 0) return -ENODEV;
        if (!out || maxLen == 0) return -EINVAL;
        const std::size_t want = maxLen > 64u ? 64u : maxLen;
        struct pollfd pfd;
        pfd.fd = fd_;
        pfd.events = POLLIN;
        pfd.revents = 0;
        const int pr = ::poll(&pfd, 1, static_cast<int>(timeoutMs_));
        if (pr < 0) return (errno == EINTR) ? 0 : -errno;
        if (pr == 0) return 0;
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 && (pfd.revents & POLLIN) == 0) {
            return -EIO;
        }
        const ssize_t n = ::read(fd_, out, want);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            return -errno;
        }
        return static_cast<int>(n);
    }

    core::R8Clock &clock() override { return *clock_; }

private:
    std::shared_ptr<core::R8Clock> clock_;
    int fd_;
    std::uint32_t timeoutMs_;
};

struct FreeCpuSet {
    void operator()(cpu_set_t *s) const { CPU_FREE(s); }
};
using CpuSetPtr = std::unique_ptr<cpu_set_t, FreeCpuSet>;

} // namespace

std::shared_ptr<core::R8SerialTransport> makeLinuxPosixSerialTransport() {
    return std::shared_ptr<core::R8SerialTransport>(new LinuxPosixSerialTransport());
}

std::shared_ptr<core::R8CryoTransport> makeLinuxPosixCryoTransport() {
    return std::shared_ptr<core::R8CryoTransport>(new LinuxPosixCryoTransport());
}

std::shared_ptr<core::R8WheaLogSource> makeLinuxSysfsWheaSource(
    std::shared_ptr<core::R8LowLevelBus> bus) {
    return std::shared_ptr<core::R8WheaLogSource>(new LinuxSysfsWheaSource(std::move(bus)));
}

std::shared_ptr<core::R8IgclBackend> makeLinuxDlopenIgclBackend() {
    return std::shared_ptr<core::R8IgclBackend>(new LinuxDlopenIgclBackend());
}

std::shared_ptr<core::R8SmbusI2cTransport> makeLinuxI2cDevTransport(int busNum) {
    return std::shared_ptr<core::R8SmbusI2cTransport>(new LinuxI2cDevTransport(busNum));
}

std::shared_ptr<core::R8SysfsTransport> makeLinuxPciSysfsTransport() {
    return std::shared_ptr<core::R8SysfsTransport>(new LinuxPciSysfsTransport());
}

std::shared_ptr<core::R84ProcessAffinityBackend> makeLinuxProcessAffinityBackend() {
    return std::shared_ptr<core::R84ProcessAffinityBackend>(new LinuxProcessAffinityBackend());
}

std::shared_ptr<core::R8I3cUartTransport> makeLinuxI3cUartTransport(
    std::shared_ptr<core::R8Clock> clock) {
    return std::shared_ptr<core::R8I3cUartTransport>(new LinuxI3cUartTransport(std::move(clock)));
}

int LinuxAffinityOps::getProcessAffinity(std::uint32_t pid, std::vector<unsigned> &cpusOut) {
    cpusOut.clear();
    for (unsigned cap = CPU_SETSIZE; cap <= kMaxCpuCapacity; cap *= 2u) {
        CpuSetPtr mask(CPU_ALLOC(cap));
        if (!mask) return -ENOMEM;
        const std::size_t bytes = CPU_ALLOC_SIZE(cap);
        CPU_ZERO_S(bytes, mask.get());
        if (::sched_getaffinity(static_cast<pid_t>(pid), bytes, mask.get()) == 0) {
            for (unsigned cpu = 0; cpu < cap; ++cpu) {
                if (CPU_ISSET_S(cpu, bytes, mask.get())) cpusOut.push_back(cpu);
            }
            return 0;
        }
        if (errno != EINVAL) return -errno;
    }
    return -ERANGE;
}

int LinuxAffinityOps::setProcessAffinity(std::uint32_t pid, const std::vector<unsigned> &cpus) {
    if (cpus.empty()) return -EINVAL;
    unsigned maxCpu = 0;
    for (std::size_t i = 0; i < cpus.size(); ++i) {
        if (cpus[i] >= kMaxCpuCapacity) return -ERANGE;
        if (cpus[i] > maxCpu) maxCpu = cpus[i];
    }
    unsigned cap = CPU_SETSIZE;
    while (cap <= maxCpu && cap < kMaxCpuCapacity) cap *= 2u;
    if (cap <= maxCpu) return -ERANGE;

    CpuSetPtr mask(CPU_ALLOC(cap));
    if (!mask) return -ENOMEM;
    const std::size_t bytes = CPU_ALLOC_SIZE(cap);
    CPU_ZERO_S(bytes, mask.get());
    for (std::size_t i = 0; i < cpus.size(); ++i) {
        CPU_SET_S(cpus[i], bytes, mask.get());
    }
    if (::sched_setaffinity(static_cast<pid_t>(pid), bytes, mask.get()) != 0) {
        return -errno;
    }
    return 0;
}

int LinuxAffinityOps::queryOnlineTopology(std::vector<LinuxCpuTopologyEntry> &out) {
    out.clear();
    DIR *dir = ::opendir("/sys/devices/system/cpu");
    if (!dir) return -errno;
    std::vector<unsigned> cpuIds;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        const std::string name(ent->d_name);
        if (!startsWith(name, "cpu") || name.size() <= 3u) continue;
        bool digits = true;
        for (std::size_t i = 3u; i < name.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(name[i]))) {
                digits = false;
                break;
            }
        }
        if (!digits) continue;
        int id = -1;
        if (parseIntDecimal(name.substr(3u), id) && id >= 0) {
            cpuIds.push_back(static_cast<unsigned>(id));
        }
    }
    ::closedir(dir);
    std::sort(cpuIds.begin(), cpuIds.end());

    for (std::size_t i = 0; i < cpuIds.size(); ++i) {
        const std::string base = "/sys/devices/system/cpu/cpu" + std::to_string(cpuIds[i]);
        LinuxCpuTopologyEntry entry;
        entry.logicalCpu = cpuIds[i];
        entry.online = true;

        std::string text;
        int val = 0;
        if (readSmallFile(base + "/online", text, 32u) == 0 && parseIntDecimal(text, val)) {
            entry.online = (val != 0);
        }
        if (readSmallFile(base + "/topology/physical_package_id", text, 32u) == 0 &&
            parseIntDecimal(text, val)) {
            entry.physicalPackageId = val;
        }
        if (readSmallFile(base + "/topology/core_id", text, 32u) == 0 &&
            parseIntDecimal(text, val)) {
            entry.coreId = val;
        }
        out.push_back(entry);
    }
    return 0;
}

void attachLinuxR9Devices(core::R9LiveTransportBundle &bundle, int defaultI2cBus) {
    bundle.serial = makeLinuxPosixSerialTransport();
    bundle.cryo = makeLinuxPosixCryoTransport();
    bundle.whea = makeLinuxSysfsWheaSource(bundle.lowLevel);
    bundle.igcl = makeLinuxDlopenIgclBackend();
    if (defaultI2cBus >= 0) {
        bundle.i2cDev = makeLinuxI2cDevTransport(defaultI2cBus);
    }
    bundle.pciSysfs = makeLinuxPciSysfsTransport();
    bundle.affinityBackend = makeLinuxProcessAffinityBackend();
    bundle.i3cUart = makeLinuxI3cUartTransport(bundle.clock);
}

} } // namespace octool::platform
