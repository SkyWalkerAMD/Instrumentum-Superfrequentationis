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
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <limits>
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
constexpr std::size_t kMaxWheaKmsgRecords = 65536u;
constexpr std::size_t kMaxWheaKmsgBytes = 8u * 1024u * 1024u;
constexpr unsigned kMaxWheaEpipeRetries = 8u;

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
    if (val < static_cast<long>(std::numeric_limits<int>::min()) ||
        val > static_cast<long>(std::numeric_limits<int>::max())) {
        return false;
    }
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

bool parseUint64Decimal(const std::string &text, std::uint64_t &out) {
    out = 0u;
    const std::string t = trimAscii(text);
    if (t.empty()) return false;
    for (std::size_t i = 0; i < t.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(t[i]))) return false;
    }
    char *end = nullptr;
    errno = 0;
    const unsigned long long val = std::strtoull(t.c_str(), &end, 10);
    if (errno != 0 || end != t.c_str() + t.size()) return false;
    out = static_cast<std::uint64_t>(val);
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

// Linux UAPI struct termios2 / TCGETS2 / TCSETS2 / BOTHER for arbitrary/high baud rates
// (e.g. 8000000 RX baud in R8SerialMonController) without <asm/termbits.h> vs <termios.h> conflicts.
struct LinuxTermios2 {
    std::uint32_t c_iflag;
    std::uint32_t c_oflag;
    std::uint32_t c_cflag;
    std::uint32_t c_lflag;
    std::uint8_t c_line;
    std::uint8_t c_cc[19];
    std::uint32_t c_ispeed;
    std::uint32_t c_ospeed;
};

static_assert(sizeof(LinuxTermios2) == 44u, "Linux x86_64/asm-generic termios2 ABI size");
constexpr unsigned long kLinuxIoctlTcgets2 = _IOR('T', 0x2Au, LinuxTermios2);
constexpr unsigned long kLinuxIoctlTcsets2 = _IOW('T', 0x2Bu, LinuxTermios2);
constexpr std::uint32_t kLinuxCbaudMask = 0010017u;
constexpr std::uint32_t kLinuxBother = 0010000u;
constexpr unsigned kLinuxIbshift = 16u;

int configureSerialFd(int fd, std::uint32_t txBaud, std::uint32_t rxBaud) {
    if (txBaud == 0u || rxBaud == 0u) return -EINVAL;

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
    if (mapPosixBaud(txBaud, outSpeed) && mapPosixBaud(rxBaud, inSpeed)) {
        if (::cfsetospeed(&tio, outSpeed) != 0) return -errno;
        if (::cfsetispeed(&tio, inSpeed) != 0) return -errno;
        if (::tcsetattr(fd, TCSANOW, &tio) != 0) return -errno;
        return 0;
    }

    // Apply raw framing first, then program custom / high (> 4 Mbaud) split TX/RX speeds via TCSETS2/BOTHER.
    if (::tcsetattr(fd, TCSANOW, &tio) != 0) return -errno;
    LinuxTermios2 tio2;
    std::memset(&tio2, 0, sizeof(tio2));
    if (::ioctl(fd, kLinuxIoctlTcgets2, &tio2) != 0) return -errno;
    tio2.c_cflag &= ~kLinuxCbaudMask;
    tio2.c_cflag &= ~(kLinuxCbaudMask << kLinuxIbshift);
    tio2.c_cflag |= kLinuxBother | (kLinuxBother << kLinuxIbshift);
    tio2.c_ospeed = txBaud;
    tio2.c_ispeed = rxBaud;
    if (::ioctl(fd, kLinuxIoctlTcsets2, &tio2) != 0) return -errno;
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
    LinuxPosixSerialTransport(const LinuxPosixSerialTransport &) = delete;
    LinuxPosixSerialTransport &operator=(const LinuxPosixSerialTransport &) = delete;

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
        while (out.size() < kMaxSysfsReadBytes) {
            const std::size_t want = std::min(sizeof(tmp), kMaxSysfsReadBytes - out.size());
            const ssize_t n = ::read(fd_, tmp, want);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                return -errno;
            }
            if (n == 0) break;
            out.insert(out.end(), tmp, tmp + n);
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
    LinuxPosixCryoTransport(const LinuxPosixCryoTransport &) = delete;
    LinuxPosixCryoTransport &operator=(const LinuxPosixCryoTransport &) = delete;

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
        (void)::tcflush(fd_, TCIFLUSH);
        int rc = writeAllWithTimeout(fd_, tx, 8u, 500);
        if (rc != 0) return rc;

        const bool isHeartBeat = (tx[1] == 0x00u);
        const std::uint8_t expectedReply = static_cast<std::uint8_t>((tx[1] + 0x7Fu) & 0xFFu);
        for (int attempt = 0; attempt < 10; ++attempt) {
            rc = readExactWithTimeout(fd_, rx, 8u, 500);
            if (rc != 0) return rc;
            if (rx[0] == 0xAAu && (isHeartBeat || rx[1] == expectedReply)) {
                return 0;
            }
            // Resync if 0xAA landed mid-frame due to a stale leading byte.
            std::size_t syncPos = 8u;
            for (std::size_t k = 1u; k < 8u; ++k) {
                if (rx[k] == 0xAAu) {
                    syncPos = k;
                    break;
                }
            }
            if (syncPos < 8u) {
                const std::size_t keep = 8u - syncPos;
                std::memmove(rx, rx + syncPos, keep);
                rc = readExactWithTimeout(fd_, rx + keep, syncPos, 500);
                if (rc != 0) return rc;
                if (rx[0] == 0xAAu && (isHeartBeat || rx[1] == expectedReply)) {
                    return 0;
                }
            }
        }
        return -EBADMSG;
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
// 3. Linux Sysfs WHEA / MCE / EDAC + /dev/kmsg Source (R8WheaLogSource)
//    INVARIANT: Constructor performs ZERO open()/readdir()/ioctl() syscalls.
// ---------------------------------------------------------------------------
class LinuxSysfsWheaSource final : public core::R8WheaLogSource {
public:
    explicit LinuxSysfsWheaSource(std::shared_ptr<core::R8LowLevelBus> bus,
                                  std::string sysRoot = "/sys",
                                  std::string kmsgPath = "/dev/kmsg")
        : bus_(std::move(bus)),
          sysRoot_(std::move(sysRoot)),
          kmsgPath_(std::move(kmsgPath)) {}

    int fetchEventXmlLines(std::vector<std::string> &linesOut) override {
        linesOut.clear();
        // Linux uses /sys MCE & EDAC + /dev/kmsg RAS fallback rather than Windows EVTX XML.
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
        const std::string root = normalizedSysRoot();
        if (!root.empty()) {
            // 1. Read <sysRoot>/devices/system/machinecheck/machinecheck*
            const std::string mcRoot = root + "/devices/system/machinecheck";
            DIR *mcDir = ::opendir(mcRoot.c_str());
            if (mcDir) {
                std::vector<std::string> cpus;
                struct dirent *ent = nullptr;
                while ((ent = ::readdir(mcDir)) != nullptr) {
                    const std::string name(ent->d_name);
                    if (startsWith(name, "machinecheck")) cpus.push_back(name);
                }
                ::closedir(mcDir);
                sortLinuxMachinecheckNames(cpus);
                for (std::size_t i = 0; i < cpus.size(); ++i) {
                    const std::string base = mcRoot + "/" + cpus[i];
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

            // 2. Read <sysRoot>/devices/system/edac/mc/mc* (and per-DIMM topology lines)
            std::vector<core::R8LinuxEdacMcInfo> mcs;
            scanEdacSysfs(root, mcs);
            for (std::size_t i = 0; i < mcs.size(); ++i) {
                const core::R8LinuxEdacMcInfo &mc = mcs[i];
                std::ostringstream oss;
                oss << "edac/" << mc.id;
                if (!mc.mcName.empty()) oss << " name=" << mc.mcName;
                oss << " ce_count=" << mc.ceCount
                    << " ue_count=" << mc.ueCount;
                if (mc.ceNoinfoCount > 0u) oss << " ce_noinfo=" << mc.ceNoinfoCount;
                if (mc.ueNoinfoCount > 0u) oss << " ue_noinfo=" << mc.ueNoinfoCount;
                if (mc.sizeMb > 0u) oss << " size_mb=" << mc.sizeMb;
                if (mc.secondsSinceReset > 0u) oss << " seconds_since_reset=" << mc.secondsSinceReset;
                mceLinesOut.push_back(oss.str());

                for (std::size_t d = 0; d < mc.dimms.size(); ++d) {
                    const core::R8LinuxEdacDimmInfo &dimm = mc.dimms[d];
                    std::ostringstream doss;
                    doss << "edac/" << mc.id << "/" << dimm.id;
                    if (!dimm.label.empty()) doss << " label=" << dimm.label;
                    doss << " size_mb=" << dimm.sizeMb
                         << " ce=" << dimm.ceCount
                         << " ue=" << dimm.ueCount;
                    if (!dimm.memType.empty()) doss << " type=" << dimm.memType;
                    if (!dimm.edacMode.empty()) doss << " edac=" << dimm.edacMode;
                    mceLinesOut.push_back(doss.str());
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

    int fetchLinuxRasSummary(core::R8LinuxRasSummary &out) override {
        out = core::R8LinuxRasSummary();
        core::R8LinuxKmsgParseState state;

        // 1. Walk <sysRoot>/devices/system/edac/mc/mc*
        const std::string root = normalizedSysRoot();
        if (!root.empty()) {
            scanEdacSysfs(root, out.memoryControllers);
        }

        // 2. Bounded non-blocking /dev/kmsg read (strictly S_ISCHR or S_ISREG only)
        readBoundedKmsg(out, state);

        // 3. Finalize totals and deduped DIMM labels (never double-counts sysfs vs kmsg)
        core::r8FinalizeLinuxRasSummary(out, state);
        if (out.populated) return 0;
        return (out.kmsgError != 0) ? out.kmsgError : -ENOENT;
    }

private:
    std::string normalizedSysRoot() const {
        if (sysRoot_.empty() || sysRoot_.find('\0') != std::string::npos) {
            return std::string();
        }
        std::string root = sysRoot_;
        while (root.size() > 1u && (root.back() == '/' || root.back() == '\\')) {
            root.pop_back();
        }
        return root;
    }

    static bool readSysfsTrimmed(const std::string &path, std::string &out, std::size_t maxBytes = 256u) {
        out.clear();
        std::string raw;
        if (readSmallFile(path, raw, maxBytes) != 0) return false;
        const std::size_t nulPos = raw.find('\0');
        if (nulPos != std::string::npos) raw.resize(nulPos);
        out = trimAscii(raw);
        return !out.empty();
    }

    static bool readSysfsU64(const std::string &path, std::uint64_t &out) {
        out = 0u;
        std::string text;
        if (!readSysfsTrimmed(path, text, 64u)) return false;
        return parseUint64Decimal(text, out);
    }

    static void scanEdacSysfs(const std::string &root,
                              std::vector<core::R8LinuxEdacMcInfo> &outMcs) {
        const std::string edacRoot = root + "/devices/system/edac/mc";
        DIR *edacDir = ::opendir(edacRoot.c_str());
        if (!edacDir) return;

        std::vector<std::string> mcNames;
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(edacDir)) != nullptr) {
            const std::string name(ent->d_name);
            if (startsWith(name, "mc") && name.size() > 2u &&
                std::isdigit(static_cast<unsigned char>(name[2]))) {
                mcNames.push_back(name);
            }
        }
        ::closedir(edacDir);

        std::sort(mcNames.begin(), mcNames.end(),
                  [](const std::string &a, const std::string &b) {
                      return comparePrefixedNumericEntryNames(a, b, "mc");
                  });

        for (std::size_t i = 0; i < mcNames.size(); ++i) {
            const std::string base = edacRoot + "/" + mcNames[i];
            core::R8LinuxEdacMcInfo mc;
            mc.id = mcNames[i];
            const bool hasName = readSysfsTrimmed(base + "/mc_name", mc.mcName, 256u);
            const bool hasCe = readSysfsU64(base + "/ce_count", mc.ceCount);
            const bool hasUe = readSysfsU64(base + "/ue_count", mc.ueCount);
            const bool hasCeNi = readSysfsU64(base + "/ce_noinfo_count", mc.ceNoinfoCount);
            const bool hasUeNi = readSysfsU64(base + "/ue_noinfo_count", mc.ueNoinfoCount);
            const bool hasReset = readSysfsU64(base + "/seconds_since_reset", mc.secondsSinceReset);
            const bool hasSize = readSysfsU64(base + "/size_mb", mc.sizeMb);
            if (!hasName && !hasCe && !hasUe && !hasCeNi && !hasUeNi && !hasReset && !hasSize) {
                continue;
            }

            DIR *mcDir = ::opendir(base.c_str());
            if (mcDir) {
                std::vector<std::string> dimmNames;
                std::vector<std::string> rankNames;
                std::vector<std::string> csrowNames;
                while ((ent = ::readdir(mcDir)) != nullptr) {
                    const std::string sub(ent->d_name);
                    if (startsWith(sub, "dimm") && sub.size() > 4u &&
                        std::isdigit(static_cast<unsigned char>(sub[4]))) {
                        dimmNames.push_back(sub);
                    } else if (startsWith(sub, "rank") && sub.size() > 4u &&
                               std::isdigit(static_cast<unsigned char>(sub[4]))) {
                        rankNames.push_back(sub);
                    } else if (startsWith(sub, "csrow") && sub.size() > 5u &&
                               std::isdigit(static_cast<unsigned char>(sub[5]))) {
                        csrowNames.push_back(sub);
                    }
                }
                ::closedir(mcDir);

                auto populateDimmOrRank = [&](std::vector<std::string> &entries, const char *prefix) {
                    std::sort(entries.begin(), entries.end(),
                              [prefix](const std::string &a, const std::string &b) {
                                  return comparePrefixedNumericEntryNames(a, b, prefix);
                              });
                    for (std::size_t d = 0; d < entries.size(); ++d) {
                        const std::string dBase = base + "/" + entries[d];
                        core::R8LinuxEdacDimmInfo di;
                        di.id = entries[d];
                        const bool okLbl = readSysfsTrimmed(dBase + "/dimm_label", di.label, 256u);
                        const bool okLoc = readSysfsTrimmed(dBase + "/dimm_location", di.location, 256u);
                        const bool okMt = readSysfsTrimmed(dBase + "/dimm_mem_type", di.memType, 128u);
                        const bool okEm = readSysfsTrimmed(dBase + "/dimm_edac_mode", di.edacMode, 128u);
                        const bool okSz = readSysfsU64(dBase + "/size", di.sizeMb);
                        const bool okCe = readSysfsU64(dBase + "/dimm_ce_count", di.ceCount);
                        const bool okUe = readSysfsU64(dBase + "/dimm_ue_count", di.ueCount);
                        if (okLbl || okLoc || okMt || okEm || okSz || okCe || okUe) {
                            mc.dimms.push_back(di);
                        }
                    }
                };

                if (!dimmNames.empty()) {
                    populateDimmOrRank(dimmNames, "dimm");
                } else if (!rankNames.empty()) {
                    populateDimmOrRank(rankNames, "rank");
                } else if (!csrowNames.empty()) {
                    std::sort(csrowNames.begin(), csrowNames.end(),
                              [](const std::string &a, const std::string &b) {
                                  return comparePrefixedNumericEntryNames(a, b, "csrow");
                              });
                    for (std::size_t c = 0; c < csrowNames.size(); ++c) {
                        const std::string cBase = base + "/" + csrowNames[c];
                        core::R8LinuxEdacDimmInfo di;
                        di.id = csrowNames[c];
                        bool okLbl = readSysfsTrimmed(cBase + "/ch0_dimm_label", di.label, 256u);
                        if (!okLbl) okLbl = readSysfsTrimmed(cBase + "/ch1_dimm_label", di.label, 256u);
                        const bool okMt = readSysfsTrimmed(cBase + "/mem_type", di.memType, 128u);
                        const bool okEm = readSysfsTrimmed(cBase + "/edac_mode", di.edacMode, 128u);
                        const bool okSz = readSysfsU64(cBase + "/size_mb", di.sizeMb);
                        const bool okCe = readSysfsU64(cBase + "/ce_count", di.ceCount);
                        const bool okUe = readSysfsU64(cBase + "/ue_count", di.ueCount);
                        if (okLbl || okMt || okEm || okSz || okCe || okUe) {
                            mc.dimms.push_back(di);
                        }
                    }
                }
            }

            outMcs.push_back(mc);
        }
    }

    void readBoundedKmsg(core::R8LinuxRasSummary &out,
                         core::R8LinuxKmsgParseState &state) const {
        if (kmsgPath_.empty() || kmsgPath_.find('\0') != std::string::npos) {
            out.kmsgAccessible = false;
            out.kmsgError = -EINVAL;
            return;
        }
        const int fd = ::open(kmsgPath_.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            out.kmsgAccessible = false;
            out.kmsgError = -errno;
            return;
        }

        struct stat st;
        if (::fstat(fd, &st) != 0) {
            out.kmsgAccessible = false;
            out.kmsgError = -errno;
            ::close(fd);
            return;
        }
        // Strictly accept character device (/dev/kmsg) or regular file (test fixture).
        // Reject FIFOs, sockets, and directories cleanly with -EINVAL to guarantee zero blocking.
        const bool isChr = S_ISCHR(st.st_mode);
        const bool isReg = S_ISREG(st.st_mode);
        if (!isChr && !isReg) {
            out.kmsgAccessible = false;
            out.kmsgError = -EINVAL;
            ::close(fd);
            return;
        }

        out.kmsgAccessible = true;
        out.kmsgError = 0;

        char buf[8192];
        std::size_t bytesRead = 0u;
        if (isChr) {
            std::size_t recordsRead = 0u;
            unsigned epipeRetries = 0u;
            for (;;) {
                if (recordsRead >= kMaxWheaKmsgRecords || bytesRead >= kMaxWheaKmsgBytes) {
                    out.kmsgTruncated = true;
                    break;
                }
                const ssize_t n = ::read(fd, buf, sizeof(buf));
                if (n < 0) {
                    if (errno == EINTR) continue;
                    if (errno == EPIPE) {
                        // Kernel ring buffer wrapped past current read cursor; continue safely.
                        if (++epipeRetries > kMaxWheaEpipeRetries) {
                            out.kmsgTruncated = true;
                            break;
                        }
                        continue;
                    }
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    out.kmsgError = -errno;
                    break;
                }
                if (n == 0) break;

                bytesRead += static_cast<std::size_t>(n);
                ++recordsRead;

                const std::string rec(buf, static_cast<std::size_t>(n));
                std::size_t start = 0u;
                while (start < rec.size()) {
                    std::size_t nl = rec.find('\n', start);
                    if (nl == std::string::npos) nl = rec.size();
                    core::r8ParseLinuxKmsgLine(rec.substr(start, nl - start), out, state);
                    start = (nl < rec.size()) ? (nl + 1u) : rec.size();
                }
            }
        } else {
            std::string pending;
            for (;;) {
                if (bytesRead >= kMaxWheaKmsgBytes || out.kmsgRecordsScanned >= kMaxWheaKmsgRecords) {
                    out.kmsgTruncated = true;
                    break;
                }
                const std::size_t remaining = kMaxWheaKmsgBytes - bytesRead;
                const std::size_t want = std::min<std::size_t>(sizeof(buf), remaining);
                const ssize_t n = ::read(fd, buf, want);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    out.kmsgError = -errno;
                    break;
                }
                if (n == 0) break;

                bytesRead += static_cast<std::size_t>(n);
                pending.append(buf, static_cast<std::size_t>(n));

                std::size_t start = 0u;
                for (;;) {
                    const std::size_t nl = pending.find('\n', start);
                    if (nl == std::string::npos) break;
                    if (out.kmsgRecordsScanned >= kMaxWheaKmsgRecords) {
                        out.kmsgTruncated = true;
                        break;
                    }
                    core::r8ParseLinuxKmsgLine(pending.substr(start, nl - start), out, state);
                    start = nl + 1u;
                }
                pending.erase(0u, start);
                if (pending.size() > 65536u) {
                    // Guard against malformed single giant line without newlines.
                    pending.resize(65536u);
                    out.kmsgTruncated = true;
                }
                if (out.kmsgTruncated) break;
            }
            if (!pending.empty() && !out.kmsgTruncated &&
                out.kmsgRecordsScanned < kMaxWheaKmsgRecords) {
                core::r8ParseLinuxKmsgLine(pending, out, state);
            }
        }
        ::close(fd);
    }

    std::shared_ptr<core::R8LowLevelBus> bus_;
    std::string sysRoot_;
    std::string kmsgPath_;
};

// ---------------------------------------------------------------------------
// 4. Linux Lazy dlopen("libigcl.so") + dlsym() + DRM hwmon Fallback (R8IgclBackend)
//    ZERO DT_NEEDED on libigcl.so; zero syscalls in constructor.
// ---------------------------------------------------------------------------
class LinuxDlopenIgclBackend final : public core::R8IgclBackend {
public:
    LinuxDlopenIgclBackend()
        : dlHandle_(nullptr),
          apiHandle_(nullptr),
          igclActive_(false),
          initialized_(false) {
        clearSymbols();
    }
    ~LinuxDlopenIgclBackend() override { close(); }
    LinuxDlopenIgclBackend(const LinuxDlopenIgclBackend &) = delete;
    LinuxDlopenIgclBackend &operator=(const LinuxDlopenIgclBackend &) = delete;

    int init(std::uint32_t &ctlResult) override {
        close();
        ctlResult = kCtlResultErrorLoad;
        std::uint32_t igclRc = kCtlResultErrorLoad;

        // 1. Probe optional libigcl.so dynamically and bind real ctl* entry points via dlsym().
        dlHandle_ = ::dlopen("libigcl.so", RTLD_LAZY | RTLD_LOCAL);
        if (dlHandle_) {
            if (resolveCoreSymbols()) {
                resolveOptionalSymbols();
                std::uint8_t initArgs[0x24];
                std::memset(initArgs, 0, sizeof(initArgs));
                putU32(initArgs, 0x00u, 0x24u);       // Size
                initArgs[0x04u] = 0u;                  // Version
                putU32(initArgs, 0x08u, 0x00010000u); // AppVersion 1.0
                putU32(initArgs, 0x0Cu, 1u);          // CTL_INIT_FLAG_USE_LEVEL_ZERO
                void *handle = nullptr;
                igclRc = fnCtlInit_(initArgs, &handle);
                if (igclRc == 0u && handle != nullptr) {
                    apiHandle_ = handle;
                    igclActive_ = true;
                    initialized_ = true;
                    ctlResult = 0u;
                    return 0;
                }
            }
            // Symbols missing or ctlInit failed: release dlHandle_ cleanly before DRM fallback.
            ::dlclose(dlHandle_);
            dlHandle_ = nullptr;
            clearSymbols();
        }

        // 2. Graceful fallback: Intel DRM / hwmon sysfs read-only discovery.
        scanIntelDrmCards();
        if (cards_.empty()) {
            ctlResult = igclRc;
            return -ENOENT;
        }
        initialized_ = true;
        ctlResult = 0u;
        return 0;
    }

    int enumerateAdapters(std::vector<core::R8ArcAdapterInfo> &out) override {
        out.clear();
        if (!initialized_) return -ENODEV;
        if (igclActive_) {
            igclAdapters_.clear();
            std::uint32_t count = 0u;
            if (fnCtlEnumerateDevices_(apiHandle_, &count, nullptr) != 0u || count == 0u) {
                return 0;
            }
            if (count > 64u) count = 64u;
            igclAdapters_.assign(count, nullptr);
            if (fnCtlEnumerateDevices_(apiHandle_, &count, igclAdapters_.data()) != 0u) {
                igclAdapters_.clear();
                return -EIO;
            }
            igclAdapters_.resize(count);
            for (std::uint32_t i = 0u; i < count; ++i) {
                if (!igclAdapters_[i]) continue;
                std::uint8_t props[0x140];
                std::uint8_t devIdBuf[8] = {0};
                std::memset(props, 0, sizeof(props));
                putU32(props, 0x00u, 0x140u);
                void *pDevId = devIdBuf;
                std::memcpy(props + 0x08u, &pDevId, sizeof(pDevId));
                putU32(props, 0x10u, static_cast<std::uint32_t>(sizeof(devIdBuf)));
                if (fnCtlGetDeviceProperties_(igclAdapters_[i], props) != 0u) continue;
                const std::uint32_t devType = getU32(props, 0x14u);
                std::string name = extractIgclAdapterName(props, i);
                out.push_back(core::R8ArcAdapterInfo(i, devType, name));
            }
            return 0;
        }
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
        if (igclActive_) {
            if (adapterIndex >= igclAdapters_.size() || !igclAdapters_[adapterIndex]) {
                return -EINVAL;
            }
            if (fnCtlOverclockWaiverSet_) {
                (void)fnCtlOverclockWaiverSet_(igclAdapters_[adapterIndex]);
            }
            return 0;
        }
        if (adapterIndex >= cards_.size()) return -EINVAL;
        // Read-only sysfs fallback never enables GPU overclocking writes.
        return 0;
    }

    int readTelemetrySample(std::uint32_t adapterIndex,
                            core::R8ArcTelemetrySnapshot &out) override {
        out = core::R8ArcTelemetrySnapshot();
        if (!initialized_) return -ENODEV;
        if (igclActive_) {
            return readIgclTelemetrySample(adapterIndex, out);
        }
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
        if (igclActive_ && apiHandle_ && fnCtlClose_) {
            (void)fnCtlClose_(apiHandle_);
        }
        apiHandle_ = nullptr;
        igclActive_ = false;
        igclAdapters_.clear();
        clearSymbols();
        if (dlHandle_) {
            ::dlclose(dlHandle_);
            dlHandle_ = nullptr;
        }
        cards_.clear();
        initialized_ = false;
    }

private:
    using FnCtlInit = std::uint32_t (*)(void *, void **);
    using FnCtlClose = std::uint32_t (*)(void *);
    using FnCtlEnumerate = std::uint32_t (*)(void *, std::uint32_t *, void **);
    using FnCtlHandlePtr = std::uint32_t (*)(void *, void *);
    using FnCtlWaiver = std::uint32_t (*)(void *);
    using FnCtlFanState = std::uint32_t (*)(void *, std::uint32_t, std::int32_t *);
    using FnCtlTempState = std::uint32_t (*)(void *, double *);

    template <typename Fn>
    bool loadSym(const char *name, Fn &out) {
        out = nullptr;
        if (!dlHandle_) return false;
        void *sym = ::dlsym(dlHandle_, name);
        if (!sym) return false;
        std::memcpy(&out, &sym, sizeof(out));
        return true;
    }

    void clearSymbols() {
        fnCtlInit_ = nullptr;
        fnCtlClose_ = nullptr;
        fnCtlEnumerateDevices_ = nullptr;
        fnCtlGetDeviceProperties_ = nullptr;
        fnCtlOverclockWaiverSet_ = nullptr;
        fnCtlPowerTelemetryGet_ = nullptr;
        fnCtlEnumPowerDomains_ = nullptr;
        fnCtlPowerGetProperties_ = nullptr;
        fnCtlPowerGetLimits_ = nullptr;
        fnCtlEnumFrequencyDomains_ = nullptr;
        fnCtlFrequencyGetProperties_ = nullptr;
        fnCtlFrequencyGetState_ = nullptr;
        fnCtlFrequencyGetThrottleTime_ = nullptr;
        fnCtlFrequencyGetRange_ = nullptr;
        fnCtlEnumMemoryModules_ = nullptr;
        fnCtlMemoryGetProperties_ = nullptr;
        fnCtlMemoryGetState_ = nullptr;
        fnCtlEnumTemperatureSensors_ = nullptr;
        fnCtlTemperatureGetProperties_ = nullptr;
        fnCtlTemperatureGetState_ = nullptr;
        fnCtlEnumFans_ = nullptr;
        fnCtlFanGetState_ = nullptr;
        fnCtlPciGetProperties_ = nullptr;
        fnCtlPciGetState_ = nullptr;
    }

    bool resolveCoreSymbols() {
        return loadSym("ctlInit", fnCtlInit_) &&
               loadSym("ctlClose", fnCtlClose_) &&
               loadSym("ctlEnumerateDevices", fnCtlEnumerateDevices_) &&
               loadSym("ctlGetDeviceProperties", fnCtlGetDeviceProperties_) &&
               loadSym("ctlPowerTelemetryGet", fnCtlPowerTelemetryGet_);
    }

    void resolveOptionalSymbols() {
        (void)loadSym("ctlOverclockWaiverSet", fnCtlOverclockWaiverSet_);
        (void)loadSym("ctlEnumPowerDomains", fnCtlEnumPowerDomains_);
        (void)loadSym("ctlPowerGetProperties", fnCtlPowerGetProperties_);
        (void)loadSym("ctlPowerGetLimits", fnCtlPowerGetLimits_);
        (void)loadSym("ctlEnumFrequencyDomains", fnCtlEnumFrequencyDomains_);
        (void)loadSym("ctlFrequencyGetProperties", fnCtlFrequencyGetProperties_);
        (void)loadSym("ctlFrequencyGetState", fnCtlFrequencyGetState_);
        (void)loadSym("ctlFrequencyGetThrottleTime", fnCtlFrequencyGetThrottleTime_);
        (void)loadSym("ctlFrequencyGetRange", fnCtlFrequencyGetRange_);
        (void)loadSym("ctlEnumMemoryModules", fnCtlEnumMemoryModules_);
        (void)loadSym("ctlMemoryGetProperties", fnCtlMemoryGetProperties_);
        (void)loadSym("ctlMemoryGetState", fnCtlMemoryGetState_);
        (void)loadSym("ctlEnumTemperatureSensors", fnCtlEnumTemperatureSensors_);
        (void)loadSym("ctlTemperatureGetProperties", fnCtlTemperatureGetProperties_);
        (void)loadSym("ctlTemperatureGetState", fnCtlTemperatureGetState_);
        (void)loadSym("ctlEnumFans", fnCtlEnumFans_);
        (void)loadSym("ctlFanGetState", fnCtlFanGetState_);
        (void)loadSym("ctlPciGetProperties", fnCtlPciGetProperties_);
        (void)loadSym("ctlPciGetState", fnCtlPciGetState_);
    }

    static void putU32(std::uint8_t *buf, std::size_t off, std::uint32_t v) {
        std::memcpy(buf + off, &v, sizeof(v));
    }
    static std::uint32_t getU32(const std::uint8_t *buf, std::size_t off) {
        std::uint32_t v = 0u;
        std::memcpy(&v, buf + off, sizeof(v));
        return v;
    }
    static std::int32_t getI32(const std::uint8_t *buf, std::size_t off) {
        std::int32_t v = 0;
        std::memcpy(&v, buf + off, sizeof(v));
        return v;
    }
    static std::uint64_t getU64(const std::uint8_t *buf, std::size_t off) {
        std::uint64_t v = 0u;
        std::memcpy(&v, buf + off, sizeof(v));
        return v;
    }
    static std::int64_t getI64(const std::uint8_t *buf, std::size_t off) {
        std::int64_t v = 0;
        std::memcpy(&v, buf + off, sizeof(v));
        return v;
    }
    static double getF64(const std::uint8_t *buf, std::size_t off) {
        double v = 0.0;
        std::memcpy(&v, buf + off, sizeof(v));
        return std::isfinite(v) ? v : 0.0;
    }

    static std::string extractIgclAdapterName(const std::uint8_t props[0x140], std::uint32_t idx) {
        const std::uint32_t vendor = getU32(props, 0x40u);
        const std::uint32_t devId = getU32(props, 0x44u);
        // ctl_device_adapter_properties_t::name[100] starts at offset 0x58 on LP64.
        std::string n;
        for (std::size_t i = 0; i < 100u && props[0x58u + i] != 0u; ++i) {
            const unsigned char ch = props[0x58u + i];
            if (ch < 0x20u || ch > 0x7Eu) {
                n.clear();
                break;
            }
            n.push_back(static_cast<char>(ch));
        }
        if (!n.empty()) return n;
        std::ostringstream oss;
        oss << "Intel IGCL GPU #" << idx;
        if (vendor != 0u || devId != 0u) {
            oss << " (0x" << std::hex << vendor << ":0x" << devId << ")";
        }
        return oss.str();
    }

    int readIgclTelemetrySample(std::uint32_t adapterIndex, core::R8ArcTelemetrySnapshot &out) {
        if (adapterIndex >= igclAdapters_.size() || !igclAdapters_[adapterIndex]) {
            return -EINVAL;
        }
        void *adapter = igclAdapters_[adapterIndex];
        std::uint8_t pwrTel[0x328];
        std::memset(pwrTel, 0, sizeof(pwrTel));
        putU32(pwrTel, 0x00u, 0x328u);
        if (fnCtlPowerTelemetryGet_(adapter, pwrTel) == 0u) {
            out.power.valid = true;
            out.power.gpuEnergyJ = getF64(pwrTel, 0x018u);
            out.power.gpuVoltageV = getF64(pwrTel, 0x048u);
            out.power.gpuFreqMhz = getF64(pwrTel, 0x060u);
            out.power.gpuTempC = getF64(pwrTel, 0x078u);
            out.power.gpuActivityPct = getF64(pwrTel, 0x090u);
            out.power.renderActivityPct = getF64(pwrTel, 0x0A8u);
            out.power.mediaActivityPct = getF64(pwrTel, 0x0C0u);
            out.power.vramEnergyJ = getF64(pwrTel, 0x0E0u);
            out.power.vramVoltageV = getF64(pwrTel, 0x0F8u);
            out.power.vramFreqUnit = getU32(pwrTel, 0x104u);
            out.power.vramFreqMts = getF64(pwrTel, 0x110u);
            out.power.vramEffFreqUnit = getU32(pwrTel, 0x11Cu);
            out.power.vramEffFreqMts = getF64(pwrTel, 0x128u);
            out.power.vramReadBwGibs = getF64(pwrTel, 0x140u);
            out.power.vramWriteBwGibs = getF64(pwrTel, 0x158u);
            out.power.vramTempC = getF64(pwrTel, 0x170u);
            out.power.fanSpeedRpm = getF64(pwrTel, 0x2C0u);
        }

        // Power domains
        if (fnCtlEnumPowerDomains_ && fnCtlPowerGetProperties_ && fnCtlPowerGetLimits_) {
            std::uint32_t cnt = 0u;
            if (fnCtlEnumPowerDomains_(adapter, &cnt, nullptr) == 0u && cnt > 0u && cnt <= 64u) {
                std::vector<void *> handles(cnt, nullptr);
                if (fnCtlEnumPowerDomains_(adapter, &cnt, handles.data()) == 0u) {
                    for (std::uint32_t i = 0u; i < cnt; ++i) {
                        if (!handles[i]) continue;
                        std::uint8_t prop[0x14];
                        std::uint8_t lim[0x24];
                        std::memset(prop, 0, sizeof(prop));
                        std::memset(lim, 0, sizeof(lim));
                        putU32(prop, 0x00u, 0x14u);
                        putU32(lim, 0x00u, 0x24u);
                        (void)fnCtlPowerGetProperties_(handles[i], prop);
                        (void)fnCtlPowerGetLimits_(handles[i], lim);
                        out.powerDomains.push_back(core::R8ArcPowerDomain(
                            "PwrHandle" + std::to_string(i),
                            true,
                            static_cast<double>(getI32(prop, 0x0Cu)),
                            static_cast<double>(getI32(lim, 0x0Cu)),
                            static_cast<double>(getI32(prop, 0x10u)),
                            static_cast<double>(getI32(lim, 0x10u)),
                            lim[0x14u] != 0u,
                            static_cast<double>(getI32(lim, 0x18u)),
                            static_cast<double>(getI32(lim, 0x1Cu)),
                            static_cast<double>(getI32(lim, 0x20u))));
                    }
                }
            }
        }

        // Frequency domains
        if (fnCtlEnumFrequencyDomains_ && fnCtlFrequencyGetProperties_ && fnCtlFrequencyGetState_) {
            std::uint32_t cnt = 0u;
            if (fnCtlEnumFrequencyDomains_(adapter, &cnt, nullptr) == 0u && cnt > 0u && cnt <= 64u) {
                std::vector<void *> handles(cnt, nullptr);
                if (fnCtlEnumFrequencyDomains_(adapter, &cnt, handles.data()) == 0u) {
                    for (std::uint32_t i = 0u; i < cnt; ++i) {
                        if (!handles[i]) continue;
                        std::uint8_t prop[0x20];
                        std::uint8_t st[0x38];
                        std::memset(prop, 0, sizeof(prop));
                        std::memset(st, 0, sizeof(st));
                        putU32(prop, 0x00u, 0x20u);
                        putU32(st, 0x00u, 0x38u);
                        (void)fnCtlFrequencyGetProperties_(handles[i], prop);
                        (void)fnCtlFrequencyGetState_(handles[i], st);
                        std::uint64_t ttime = 0u;
                        if (fnCtlFrequencyGetThrottleTime_) {
                            std::uint8_t tt[0x18];
                            std::memset(tt, 0, sizeof(tt));
                            putU32(tt, 0x00u, 0x18u);
                            if (fnCtlFrequencyGetThrottleTime_(handles[i], tt) == 0u) {
                                ttime = getU64(tt, 0x08u);
                            }
                        }
                        double rngMin = 0.0;
                        double rngMax = 0.0;
                        if (fnCtlFrequencyGetRange_) {
                            std::uint8_t rg[0x18];
                            std::memset(rg, 0, sizeof(rg));
                            putU32(rg, 0x00u, 0x18u);
                            if (fnCtlFrequencyGetRange_(handles[i], rg) == 0u) {
                                rngMin = getF64(rg, 0x08u);
                                rngMax = getF64(rg, 0x10u);
                            }
                        }
                        const std::string domPrefix = (getI32(prop, 0x08u) == 0) ? "Gpu_Hand" : "Mem_Hand";
                        const bool canCtl = (prop[0x0Cu] != 0u);
                        out.frequencies.push_back(core::R8ArcFrequencyDomain(
                            domPrefix + std::to_string(i),
                            true,
                            getF64(st, 0x28u),
                            getF64(st, 0x10u),
                            getF64(st, 0x18u),
                            getF64(prop, 0x10u),
                            canCtl ? 1.0 : 0.0,
                            rngMin,
                            static_cast<std::uint64_t>(getU32(st, 0x30u)),
                            canCtl,
                            getF64(st, 0x20u),
                            getF64(prop, 0x18u),
                            ttime,
                            getF64(st, 0x08u),
                            rngMax));
                    }
                }
            }
        }

        // Memory modules
        if (fnCtlEnumMemoryModules_ && fnCtlMemoryGetProperties_) {
            std::uint32_t cnt = 0u;
            if (fnCtlEnumMemoryModules_(adapter, &cnt, nullptr) == 0u && cnt > 0u && cnt <= 64u) {
                std::vector<void *> handles(cnt, nullptr);
                if (fnCtlEnumMemoryModules_(adapter, &cnt, handles.data()) == 0u) {
                    for (std::uint32_t i = 0u; i < cnt; ++i) {
                        if (!handles[i]) continue;
                        std::uint8_t prop[0x20];
                        std::memset(prop, 0, sizeof(prop));
                        putU32(prop, 0x00u, 0x20u);
                        if (fnCtlMemoryGetProperties_(handles[i], prop) != 0u) continue;
                        std::uint64_t virtBytes = 0u;
                        if (fnCtlMemoryGetState_) {
                            std::uint8_t st[0x18];
                            std::memset(st, 0, sizeof(st));
                            putU32(st, 0x00u, 0x18u);
                            if (fnCtlMemoryGetState_(handles[i], st) == 0u) {
                                virtBytes = getU64(st, 0x10u);
                            }
                        }
                        const std::int32_t rawType = getI32(prop, 0x08u);
                        const core::R8ArcMemoryType mtype =
                            (rawType >= 0 && rawType <= 15)
                                ? static_cast<core::R8ArcMemoryType>(rawType)
                                : core::R8ArcMemoryType::Unknown;
                        const std::string loc = ((getU32(prop, 0x0Cu) & 1u) != 0u) ? "Device" : "System";
                        out.memoryModules.push_back(core::R8ArcMemoryModule(
                            loc,
                            true,
                            static_cast<std::uint32_t>(getI32(prop, 0x18u) > 0 ? getI32(prop, 0x18u) : 0),
                            getU64(prop, 0x10u),
                            virtBytes,
                            mtype));
                    }
                }
            }
        }

        // PCIe properties & state (dividing bytes by 1 GiB, preserving GiB hardening)
        if (fnCtlPciGetProperties_) {
            std::uint8_t prop[0x40];
            std::memset(prop, 0, sizeof(prop));
            putU32(prop, 0x00u, 0x40u);
            if (fnCtlPciGetProperties_(adapter, prop) == 0u) {
                out.pci.available = true;
                out.pci.domain = getU32(prop, 0x10u);
                out.pci.maxGen = getI32(prop, 0x28u);
                out.pci.maxWidth = getI32(prop, 0x2Cu);
                out.pci.maxBwGibs = static_cast<double>(getI64(prop, 0x30u)) / 1073741824.0;
                if (fnCtlPciGetState_) {
                    std::uint8_t st[0x20];
                    std::memset(st, 0, sizeof(st));
                    putU32(st, 0x00u, 0x20u);
                    if (fnCtlPciGetState_(adapter, st) == 0u) {
                        out.pci.currentGen = getI32(st, 0x10u);
                        out.pci.currentWidth = getI32(st, 0x14u);
                        out.pci.currentMaxBwGibs = static_cast<double>(getI64(st, 0x18u)) / 1073741824.0;
                    }
                }
            }
        }

        // Temperatures
        if (fnCtlEnumTemperatureSensors_ && fnCtlTemperatureGetProperties_ && fnCtlTemperatureGetState_) {
            std::uint32_t cnt = 0u;
            if (fnCtlEnumTemperatureSensors_(adapter, &cnt, nullptr) == 0u && cnt > 0u && cnt <= 64u) {
                std::vector<void *> handles(cnt, nullptr);
                if (fnCtlEnumTemperatureSensors_(adapter, &cnt, handles.data()) == 0u) {
                    for (std::uint32_t i = 0u; i < cnt; ++i) {
                        if (!handles[i]) continue;
                        std::uint8_t prop[0x18];
                        std::memset(prop, 0, sizeof(prop));
                        putU32(prop, 0x00u, 0x18u);
                        if (fnCtlTemperatureGetProperties_(handles[i], prop) != 0u) continue;
                        double tc = 0.0;
                        if (fnCtlTemperatureGetState_(handles[i], &tc) != 0u || !std::isfinite(tc)) {
                            continue;
                        }
                        const std::int32_t t = getI32(prop, 0x08u);
                        const char *prefix = (t == 0) ? "Global_TSTS" :
                                             (t == 1) ? "Gpu_TSTS" :
                                             (t == 2) ? "Memory_TSTS" : "Unknown_TSTS";
                        out.temperatures.push_back(core::R8ArcTempSensor(
                            std::string(prefix) + std::to_string(i), true, tc));
                    }
                }
            }
        }

        // Fans
        if (fnCtlEnumFans_ && fnCtlFanGetState_) {
            std::uint32_t cnt = 0u;
            if (fnCtlEnumFans_(adapter, &cnt, nullptr) == 0u && cnt > 0u && cnt <= 64u) {
                std::vector<void *> handles(cnt, nullptr);
                if (fnCtlEnumFans_(adapter, &cnt, handles.data()) == 0u) {
                    for (std::uint32_t i = 0u; i < cnt; ++i) {
                        if (!handles[i]) continue;
                        std::int32_t rpm = 0;
                        if (fnCtlFanGetState_(handles[i], 0u, &rpm) == 0u) {
                            out.fans.push_back(core::R8ArcFanSensor(
                                "Fan" + std::to_string(i), true, static_cast<double>(rpm)));
                        }
                    }
                }
            }
        }

        return 0;
    }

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
    void *apiHandle_;
    bool igclActive_;
    bool initialized_;
    std::vector<void *> igclAdapters_;
    std::vector<DrmCardEntry> cards_;

    FnCtlInit fnCtlInit_;
    FnCtlClose fnCtlClose_;
    FnCtlEnumerate fnCtlEnumerateDevices_;
    FnCtlHandlePtr fnCtlGetDeviceProperties_;
    FnCtlWaiver fnCtlOverclockWaiverSet_;
    FnCtlHandlePtr fnCtlPowerTelemetryGet_;
    FnCtlEnumerate fnCtlEnumPowerDomains_;
    FnCtlHandlePtr fnCtlPowerGetProperties_;
    FnCtlHandlePtr fnCtlPowerGetLimits_;
    FnCtlEnumerate fnCtlEnumFrequencyDomains_;
    FnCtlHandlePtr fnCtlFrequencyGetProperties_;
    FnCtlHandlePtr fnCtlFrequencyGetState_;
    FnCtlHandlePtr fnCtlFrequencyGetThrottleTime_;
    FnCtlHandlePtr fnCtlFrequencyGetRange_;
    FnCtlEnumerate fnCtlEnumMemoryModules_;
    FnCtlHandlePtr fnCtlMemoryGetProperties_;
    FnCtlHandlePtr fnCtlMemoryGetState_;
    FnCtlEnumerate fnCtlEnumTemperatureSensors_;
    FnCtlHandlePtr fnCtlTemperatureGetProperties_;
    FnCtlTempState fnCtlTemperatureGetState_;
    FnCtlEnumerate fnCtlEnumFans_;
    FnCtlFanState fnCtlFanGetState_;
    FnCtlHandlePtr fnCtlPciGetProperties_;
    FnCtlHandlePtr fnCtlPciGetState_;
};

// ---------------------------------------------------------------------------
// 5. Linux /dev/i2c-N Transport (R8SmbusI2cTransport)
//    Lazy open on first I/O call; expects OCTool 8-bit shifted slave addresses.
// ---------------------------------------------------------------------------
bool detectHostCpuVendorIsAmd() {
    std::ifstream cpuinfo("/proc/cpuinfo");
    if (!cpuinfo) return false;
    std::string line;
    while (std::getline(cpuinfo, line)) {
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string key = trimAscii(line.substr(0, colon));
        if (key == "vendor_id") {
            const std::string val = trimAscii(line.substr(colon + 1u));
            return (val == "AuthenticAMD");
        }
    }
    return false;
}

class LinuxI2cDevTransport final : public core::R8SmbusI2cTransport {
public:
    enum class BusSelectMode {
        ExplicitBus,
        AutoPreferAmd,
        AutoPreferIntel,
        AutoDetectHost
    };

    explicit LinuxI2cDevTransport(int busNum)
        : mode_(BusSelectMode::ExplicitBus),
          explicitBusNum_(busNum),
          resolvedBusNum_(busNum),
          fd_(-1) {}
    explicit LinuxI2cDevTransport(BusSelectMode mode)
        : mode_(mode),
          explicitBusNum_(-1),
          resolvedBusNum_(-1),
          fd_(-1) {}
    ~LinuxI2cDevTransport() override { closeFd(); }
    LinuxI2cDevTransport(const LinuxI2cDevTransport &) = delete;
    LinuxI2cDevTransport &operator=(const LinuxI2cDevTransport &) = delete;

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

        // Read-only SMBus Byte Data probe at register 0x00 (matches R8MbSmbTransport::probeAddress).
        union i2c_smbus_data data;
        std::memset(&data, 0, sizeof(data));
        struct i2c_smbus_ioctl_data args;
        std::memset(&args, 0, sizeof(args));
        args.read_write = I2C_SMBUS_READ;
        args.command = 0;
        args.size = I2C_SMBUS_BYTE_DATA;
        args.data = &data;
        if (::ioctl(fd_, I2C_SMBUS, &args) == 0) {
            return core::R8BusProbeStatus::Hit;
        }
        int err = errno;
        if (err == EOPNOTSUPP) {
            // Fallback for adapters without Read Byte Data: read-only Receive Byte.
            std::memset(&data, 0, sizeof(data));
            std::memset(&args, 0, sizeof(args));
            args.read_write = I2C_SMBUS_READ;
            args.command = 0;
            args.size = I2C_SMBUS_BYTE;
            args.data = &data;
            if (::ioctl(fd_, I2C_SMBUS, &args) == 0) {
                return core::R8BusProbeStatus::Hit;
            }
            err = errno;
        }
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

        std::uint8_t addr7Byte = 0u;
        rc = linuxI2cSmbusAddr8ToAddr7(address, addr7Byte);
        if (rc != 0) {
            if (diag) diag->error = rc;
            return rc;
        }
        const std::uint16_t addr7 = static_cast<std::uint16_t>(addr7Byte);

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
            const int rdwrErr = errno;
            if (rdwrErr == EOPNOTSUPP && cmdLen == 1u &&
                outLen >= 1u && outLen <= static_cast<std::size_t>(I2C_SMBUS_BLOCK_MAX)) {
                rc = selectSlave(address);
                if (rc == 0) {
                    union i2c_smbus_data sdata;
                    std::memset(&sdata, 0, sizeof(sdata));
                    sdata.block[0] = static_cast<std::uint8_t>(outLen);
                    struct i2c_smbus_ioctl_data sargs;
                    std::memset(&sargs, 0, sizeof(sargs));
                    sargs.read_write = I2C_SMBUS_READ;
                    sargs.command = cmd[0];
                    sargs.size = I2C_SMBUS_I2C_BLOCK_DATA;
                    sargs.data = &sdata;
                    if (::ioctl(fd_, I2C_SMBUS, &sargs) == 0) {
                        if (static_cast<std::size_t>(sdata.block[0]) >= outLen) {
                            std::memcpy(out, &sdata.block[1], outLen);
                            return 0;
                        }
                        if (out && outLen > 0) std::memset(out, 0, outLen);
                        if (diag) diag->error = -EIO;
                        return -EIO;
                    }
                    rc = -errno;
                }
            } else {
                rc = -rdwrErr;
            }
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

        std::uint8_t addr7Byte = 0u;
        rc = linuxI2cSmbusAddr8ToAddr7(address, addr7Byte);
        if (rc != 0) {
            if (diag) diag->error = rc;
            return rc;
        }
        const std::uint16_t addr7 = static_cast<std::uint16_t>(addr7Byte);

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
            const int rdwrErr = errno;
            if (rdwrErr == EOPNOTSUPP && cmdLen == 1u &&
                dataLen >= 1u && dataLen <= static_cast<std::size_t>(I2C_SMBUS_BLOCK_MAX)) {
                rc = selectSlave(address);
                if (rc == 0) {
                    union i2c_smbus_data sdata;
                    std::memset(&sdata, 0, sizeof(sdata));
                    sdata.block[0] = static_cast<std::uint8_t>(dataLen);
                    std::memcpy(&sdata.block[1], data, dataLen);
                    struct i2c_smbus_ioctl_data sargs;
                    std::memset(&sargs, 0, sizeof(sargs));
                    sargs.read_write = I2C_SMBUS_WRITE;
                    sargs.command = cmd[0];
                    sargs.size = I2C_SMBUS_I2C_BLOCK_DATA;
                    sargs.data = &sdata;
                    if (::ioctl(fd_, I2C_SMBUS, &sargs) == 0) {
                        return 0;
                    }
                    rc = -errno;
                }
            } else {
                rc = -rdwrErr;
            }
            if (diag) diag->error = rc;
            return rc;
        }
        return 0;
    }

    int resetController() override {
        closeFd();
        if (mode_ != BusSelectMode::ExplicitBus) {
            resolvedBusNum_ = -1;
        }
        return 0;
    }

private:
    int ensureOpen() {
        if (fd_ >= 0) return 0;
        int busToOpen = explicitBusNum_;
        if (mode_ == BusSelectMode::ExplicitBus) {
            if (busToOpen < 0) return -EINVAL;
        } else {
            if (resolvedBusNum_ < 0) {
                const bool preferAmd =
                    (mode_ == BusSelectMode::AutoPreferAmd) ? true :
                    (mode_ == BusSelectMode::AutoPreferIntel) ? false :
                    detectHostCpuVendorIsAmd();
                resolvedBusNum_ = discoverPreferredLinuxSmbusBus(preferAmd);
            }
            if (resolvedBusNum_ < 0) return -ENODEV;
            busToOpen = resolvedBusNum_;
        }
        const std::string path = "/dev/i2c-" + std::to_string(busToOpen);
        const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) return -errno;
        fd_ = fd;
        return 0;
    }

    int selectSlave(std::uint8_t address8) {
        std::uint8_t addr7Byte = 0u;
        const int convRc = linuxI2cSmbusAddr8ToAddr7(address8, addr7Byte);
        if (convRc != 0) return convRc;
        const unsigned long addr7 = static_cast<unsigned long>(addr7Byte);
        if (::ioctl(fd_, I2C_SLAVE, addr7) == 0) return 0;
        const int err = errno;
        if (err == EBUSY) {
            // A kernel slave driver (e.g., spd5118 / ee1004 / jc42) may already
            // own this address on the bus; fall back to I2C_SLAVE_FORCE while
            // still serializing through the kernel i2c_adapter lock.
            if (::ioctl(fd_, I2C_SLAVE_FORCE, addr7) == 0) return 0;
        }
        return -err;
    }

    void closeFd() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    BusSelectMode mode_;
    int explicitBusNum_;
    int resolvedBusNum_;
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
        int writeErr = 0;
        std::size_t written = 0;
        while (written < value.size()) {
            const ssize_t n = ::write(fd, value.data() + written, value.size() - written);
            if (n < 0) {
                if (errno == EINTR) continue;
                writeErr = -errno;
                break;
            }
            if (n == 0) {
                writeErr = -EIO;
                break;
            }
            written += static_cast<std::size_t>(n);
        }
        const int closeErr = (::close(fd) != 0) ? -errno : 0;
        if (writeErr != 0) return writeErr;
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
            errno = 0;
            char *end = nullptr;
            const unsigned long pidVal = std::strtoul(name, &end, 10);
            if (errno != 0 || end == name || *end != '\0' || pidVal == 0ul ||
                pidVal > static_cast<unsigned long>(std::numeric_limits<std::uint32_t>::max())) {
                continue;
            }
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
    LinuxI3cUartTransport(const LinuxI3cUartTransport &) = delete;
    LinuxI3cUartTransport &operator=(const LinuxI3cUartTransport &) = delete;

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
        const std::uint32_t rawTimeout = timeoutMs > 0u ? timeoutMs : kDefaultTimeoutMs;
        const std::uint32_t maxIntMs = static_cast<std::uint32_t>(std::numeric_limits<int>::max());
        timeoutMs_ = (rawTimeout > maxIntMs) ? maxIntMs : rawTimeout;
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
    std::shared_ptr<core::R8LowLevelBus> bus,
    const std::string &sysRoot,
    const std::string &kmsgPath) {
    return std::shared_ptr<core::R8WheaLogSource>(
        new LinuxSysfsWheaSource(std::move(bus), sysRoot, kmsgPath));
}

std::shared_ptr<core::R8IgclBackend> makeLinuxDlopenIgclBackend() {
    return std::shared_ptr<core::R8IgclBackend>(new LinuxDlopenIgclBackend());
}

std::shared_ptr<core::R8SmbusI2cTransport> makeLinuxI2cDevTransport(int busNum) {
    return std::shared_ptr<core::R8SmbusI2cTransport>(new LinuxI2cDevTransport(busNum));
}

int discoverPreferredLinuxSmbusBus(bool preferAmd) {
    DIR *dir = ::opendir("/sys/bus/i2c/devices");
    if (!dir) return -1;
    std::vector<std::pair<int, std::string> > adapters;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        const std::string entryName(ent->d_name);
        if (!startsWith(entryName, "i2c-") || entryName.size() <= 4u) continue;
        bool allDigits = true;
        for (std::size_t i = 4u; i < entryName.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(entryName[i]))) {
                allDigits = false;
                break;
            }
        }
        if (!allDigits) continue;
        int busNum = -1;
        if (!parseIntDecimal(entryName.substr(4u), busNum) || busNum < 0) continue;
        std::string adapterName;
        if (readSmallFile("/sys/bus/i2c/devices/" + entryName + "/name", adapterName, 256u) == 0) {
            adapters.push_back(std::make_pair(busNum, trimAscii(adapterName)));
        }
    }
    ::closedir(dir);
    return selectPreferredLinuxSmbusAdapter(adapters, preferAmd);
}

std::shared_ptr<core::R8SmbusI2cTransport> makeLinuxI2cSmbusTransportForHost(
    bool preferAmd, int explicitBus) {
    if (explicitBus >= 0) {
        return makeLinuxI2cDevTransport(explicitBus);
    }
    return std::shared_ptr<core::R8SmbusI2cTransport>(
        new LinuxI2cDevTransport(preferAmd
            ? LinuxI2cDevTransport::BusSelectMode::AutoPreferAmd
            : LinuxI2cDevTransport::BusSelectMode::AutoPreferIntel));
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

std::string readLinuxDmiBoardName(const std::string &sysRoot) {
    if (sysRoot.empty() || sysRoot.find('\0') != std::string::npos) {
        return std::string();
    }
    std::string root = sysRoot;
    while (root.size() > 1u && (root.back() == '/' || root.back() == '\\')) {
        root.pop_back();
    }
    const std::string candidates[2] = {
        root + "/class/dmi/id/board_name",
        root + "/devices/virtual/dmi/id/board_name"
    };
    for (int i = 0; i < 2; ++i) {
        std::string raw;
        if (readSmallFile(candidates[i], raw, 256u) == 0) {
            const std::size_t nulPos = raw.find('\0');
            if (nulPos != std::string::npos) raw.resize(nulPos);
            const std::string trimmed = trimAscii(raw);
            if (!trimmed.empty()) return trimmed;
        }
    }
    return std::string();
}

int readLinuxK10TempC(double &avgCOut, double &maxCOut, const std::string &sysRoot) {
    avgCOut = 0.0;
    maxCOut = 0.0;
    if (sysRoot.empty() || sysRoot.find('\0') != std::string::npos) {
        return -EINVAL;
    }
    std::string root = sysRoot;
    while (root.size() > 1u && (root.back() == '/' || root.back() == '\\')) {
        root.pop_back();
    }
    const std::string hwmonRoot = root + "/class/hwmon";
    DIR *dir = ::opendir(hwmonRoot.c_str());
    if (!dir) return -errno;

    std::vector<std::string> hwmonNames;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        const std::string name(ent->d_name);
        if (startsWith(name, "hwmon") && name.size() > 5u) {
            hwmonNames.push_back(name);
        }
    }
    ::closedir(dir);

    std::sort(hwmonNames.begin(), hwmonNames.end(),
              [](const std::string &a, const std::string &b) {
                  return comparePrefixedNumericEntryNames(a, b, "hwmon");
              });

    for (std::size_t i = 0; i < hwmonNames.size(); ++i) {
        const std::string base = hwmonRoot + "/" + hwmonNames[i];
        std::string drvName;
        if (readSmallFile(base + "/name", drvName, 128u) != 0) continue;
        if (trimAscii(drvName) != "k10temp") continue;

        DIR *hdir = ::opendir(base.c_str());
        if (!hdir) continue;
        std::vector<int> tempIndices;
        while ((ent = ::readdir(hdir)) != nullptr) {
            const std::string fn(ent->d_name);
            if (!startsWith(fn, "temp")) continue;
            const std::string suffix = "_input";
            if (fn.size() <= 4u + suffix.size()) continue;
            if (fn.compare(fn.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
            const std::string numStr = fn.substr(4u, fn.size() - 4u - suffix.size());
            int idx = -1;
            if (parseIntDecimal(numStr, idx) && idx > 0 && idx <= 64) {
                tempIndices.push_back(idx);
            }
        }
        ::closedir(hdir);
        std::sort(tempIndices.begin(), tempIndices.end());

        std::vector<double> tccdVals;
        std::vector<double> allVals;
        bool hasTctl = false;
        double tctlVal = 0.0;

        for (std::size_t k = 0; k < tempIndices.size(); ++k) {
            const int idx = tempIndices[k];
            const std::string prefix = base + "/temp" + std::to_string(idx);
            std::string rawVal;
            long long milli = 0;
            if (readSmallFile(prefix + "_input", rawVal, 64u) != 0 ||
                !parseLongLongDecimal(rawVal, milli)) {
                continue;
            }
            const double tempC = static_cast<double>(milli) / 1000.0;
            if (!std::isfinite(tempC) || tempC < -49.0 || tempC > 150.0) continue;

            allVals.push_back(tempC);
            if (idx == 1) {
                hasTctl = true;
                tctlVal = tempC;
            }
            std::string label;
            if (readSmallFile(prefix + "_label", label, 128u) == 0) {
                const std::string lowerLbl = detail::toLowerAscii(trimAscii(label));
                if (lowerLbl.compare(0u, 4u, "tccd") == 0) {
                    tccdVals.push_back(tempC);
                }
            }
        }

        if (!tccdVals.empty()) {
            double sum = 0.0;
            double hi = tccdVals[0];
            for (std::size_t t = 0; t < tccdVals.size(); ++t) {
                sum += tccdVals[t];
                if (tccdVals[t] > hi) hi = tccdVals[t];
            }
            avgCOut = sum / static_cast<double>(tccdVals.size());
            maxCOut = hi;
            return 0;
        }
        if (hasTctl) {
            avgCOut = tctlVal;
            maxCOut = tctlVal;
            return 0;
        }
        if (!allVals.empty()) {
            double sum = 0.0;
            double hi = allVals[0];
            for (std::size_t t = 0; t < allVals.size(); ++t) {
                sum += allVals[t];
                if (allVals[t] > hi) hi = allVals[t];
            }
            avgCOut = sum / static_cast<double>(allVals.size());
            maxCOut = hi;
            return 0;
        }
    }
    return -ENOENT;
}

void attachLinuxR9Devices(core::R9LiveTransportBundle &bundle, int defaultI2cBus) {
    bundle.dmiBoardName = readLinuxDmiBoardName("/sys");
    bundle.serial = makeLinuxPosixSerialTransport();
    bundle.cryo = makeLinuxPosixCryoTransport();
    bundle.whea = makeLinuxSysfsWheaSource(bundle.lowLevel);
    bundle.igcl = makeLinuxDlopenIgclBackend();
    if (defaultI2cBus >= 0) {
        bundle.i2cDev = makeLinuxI2cDevTransport(defaultI2cBus);
    } else {
        bundle.i2cDev = std::shared_ptr<core::R8SmbusI2cTransport>(
            new LinuxI2cDevTransport(LinuxI2cDevTransport::BusSelectMode::AutoDetectHost));
    }
    bundle.pciSysfs = makeLinuxPciSysfsTransport();
    bundle.affinityBackend = makeLinuxProcessAffinityBackend();
    bundle.i3cUart = makeLinuxI3cUartTransport(bundle.clock);
}

} } // namespace octool::platform
