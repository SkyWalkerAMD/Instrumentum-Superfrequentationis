// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "../core/r9_live_transport.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#ifndef __linux__
#include "../core/r8_unported_panels.h"
#include <fstream>
#include <sstream>
#endif
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace platform {

// Pure Linux POSIX / sysfs lazy OS-device adapters for OCTool R9.
// INVARIANT: Constructing any factory object performs ZERO open(), ioctl(), or
// dlopen() syscalls until a method is invoked. attachLinuxR9Devices() only reads
// read-only DMI board_name from sysfs while keeping all hardware-bus/device
// adapters strictly lazy.

// ---------------------------------------------------------------------------
// Portable pure-C++11 helpers (usable and unit-tested on Linux, macOS, Windows)
// ---------------------------------------------------------------------------

// Converts an OCTool 8-bit shifted SMBus slave address (e.g. 0xA0 -> 0x50,
// 0x90 -> 0x48, 0x60 -> 0x30, 0x20 -> 0x10) into a Linux 7-bit I2C slave
// address in [0x03, 0x77]. Returns 0 on success or -EINVAL if out of range.
inline int linuxI2cSmbusAddr8ToAddr7(std::uint8_t address8, std::uint8_t &addr7Out) {
    addr7Out = 0u;
    const std::uint8_t addr7 = static_cast<std::uint8_t>(address8 >> 1u);
    if (addr7 < 0x03u || addr7 > 0x77u) return -EINVAL;
    addr7Out = addr7;
    return 0;
}

namespace detail {

inline std::string toLowerAscii(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(s[i]))));
    }
    return out;
}

inline bool containsPortToken(const std::string &lower, const char *token) {
    const std::size_t tokenLen = std::strlen(token);
    std::size_t pos = lower.find(token);
    while (pos != std::string::npos) {
        const std::size_t after = pos + tokenLen;
        const bool boundaryBefore = (pos == 0u) ||
            !std::isalnum(static_cast<unsigned char>(lower[pos - 1u]));
        const bool boundaryAfter = (after >= lower.size()) ||
            !std::isdigit(static_cast<unsigned char>(lower[after]));
        if (boundaryBefore && boundaryAfter) return true;
        pos = lower.find(token, pos + 1u);
    }
    return false;
}

inline bool isGpuOrDisplayAdapterName(const std::string &lower) {
    return lower.find("amdgpu") != std::string::npos ||
           lower.find("radeon") != std::string::npos ||
           lower.find("nvidia") != std::string::npos ||
           lower.find("nouveau") != std::string::npos ||
           lower.find("i915") != std::string::npos ||
           lower.find("gmbus") != std::string::npos ||
           lower.find("dpddc") != std::string::npos ||
           lower.find("drm_dp_aux") != std::string::npos ||
           lower.find("ddi ") != std::string::npos ||
           lower.find("ddc") != std::string::npos;
}

inline int scoreLinuxSmbusAdapterName(const std::string &name, bool preferAmd) {
    const std::string lower = toLowerAscii(name);
    if (lower.empty() || isGpuOrDisplayAdapterName(lower)) return 0;

    const bool hasSmbus = (lower.find("smbus") != std::string::npos);
    const bool isPiix4 = (lower.find("piix4") != std::string::npos);
    const bool isI801 = (lower.find("i801") != std::string::npos);
    const bool isIsmt = (lower.find("ismt") != std::string::npos);
    const bool isAux = (lower.find("aux") != std::string::npos);

    if (isPiix4) {
        const bool isPort0 = containsPortToken(lower, "port 0");
        const bool isPort1 = containsPortToken(lower, "port 1");
        const bool is0b20 = (lower.find("0b20") != std::string::npos);
        const bool hasAnyPort = (lower.find("port ") != std::string::npos);

        int sub = 3; // Generic "SMBus PIIX4 adapter" / "at 0b00"
        if (isAux || is0b20 || isPort1) {
            sub = 1; // Auxiliary / ASF PIIX4 bus (e.g. port 1 at 0b20 or AUX)
        } else if (isPort0) {
            sub = 4; // Primary motherboard SMBus: "SMBus PIIX4 adapter port 0 ..."
        } else if (hasAnyPort) {
            sub = 2; // Secondary muxed PIIX4 port (port 2/3/4)
        }
        return (preferAmd ? 300 : 200) + sub;
    }

    if (isI801 || isIsmt) {
        const int sub = isI801 ? (isAux ? 1 : 4) : (isAux ? 1 : 2);
        return (preferAmd ? 200 : 300) + sub;
    }

    if (hasSmbus) {
        return isAux ? 50 : 100;
    }

    return 0;
}

inline bool parseNumericSuffixWithPrefix(const std::string &name,
                                         const char *prefix,
                                         unsigned long long &numOut) {
    numOut = 0ull;
    if (!prefix) return false;
    const std::size_t plen = std::strlen(prefix);
    if (name.size() <= plen || name.compare(0u, plen, prefix) != 0) return false;
    for (std::size_t i = plen; i < name.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(name[i]))) return false;
    }
    char *end = nullptr;
    errno = 0;
    const unsigned long long val = std::strtoull(name.c_str() + plen, &end, 10);
    if (errno != 0 || end != name.c_str() + name.size()) return false;
    numOut = val;
    return true;
}

} // namespace detail

// Selects the preferred Linux /dev/i2c-<N> SMBus adapter bus index from a list of
// (busIndex, /sys/bus/i2c/devices/i2c-<N>/name) pairs.
// - When preferAmd is true, strongly prefers AMD FCH `SMBus PIIX4 adapter port 0` /
//   `SMBus PIIX4` over secondary/AUX PIIX4 ports and non-AMD SMBus controllers.
// - When preferAmd is false, strongly prefers Intel `SMBus I801` (then `SMBus iSMT`).
// - Ignores negative bus indices and GPU/DDC/DP-AUX/non-SMBus adapters.
// - Breaks equal-priority ties by choosing the lowest bus index.
// - Returns -1 if no eligible SMBus adapter is present.
inline int selectPreferredLinuxSmbusAdapter(
    const std::vector<std::pair<int, std::string> > &adapters,
    bool preferAmd) {
    int bestBus = -1;
    int bestScore = 0;
    for (std::size_t i = 0; i < adapters.size(); ++i) {
        const int bus = adapters[i].first;
        if (bus < 0) continue;
        const int score = detail::scoreLinuxSmbusAdapterName(adapters[i].second, preferAmd);
        if (score <= 0) continue;
        if (score > bestScore || (score == bestScore && (bestBus < 0 || bus < bestBus))) {
            bestScore = score;
            bestBus = bus;
        }
    }
    return bestBus;
}

// Strict-weak-ordering comparator for entries named "<prefix><N>" (e.g.
// "machinecheck0..N", "mc0..N"): sorts numeric suffixes ascending (2 before 10),
// placing numeric entries before non-numeric names, with lexicographical tie-break.
inline bool comparePrefixedNumericEntryNames(const std::string &a,
                                             const std::string &b,
                                             const char *prefix) {
    unsigned long long na = 0ull;
    unsigned long long nb = 0ull;
    const bool aNum = detail::parseNumericSuffixWithPrefix(a, prefix, na);
    const bool bNum = detail::parseNumericSuffixWithPrefix(b, prefix, nb);
    if (aNum != bNum) return aNum;
    if (aNum && na != nb) return na < nb;
    return a < b;
}

inline bool compareLinuxMachinecheckNames(const std::string &a, const std::string &b) {
    return comparePrefixedNumericEntryNames(a, b, "machinecheck");
}

inline void sortLinuxMachinecheckNames(std::vector<std::string> &names) {
    std::sort(names.begin(), names.end(), compareLinuxMachinecheckNames);
}

std::shared_ptr<core::R8SerialTransport> makeLinuxPosixSerialTransport();
std::shared_ptr<core::R8CryoTransport> makeLinuxPosixCryoTransport();
#ifdef __linux__
std::shared_ptr<core::R8WheaLogSource> makeLinuxSysfsWheaSource(
    std::shared_ptr<core::R8LowLevelBus> bus = std::shared_ptr<core::R8LowLevelBus>(),
    const std::string &sysRoot = "/sys",
    const std::string &kmsgPath = "/dev/kmsg");
#else
inline std::shared_ptr<core::R8WheaLogSource> makeLinuxSysfsWheaSource(
    std::shared_ptr<core::R8LowLevelBus> bus = std::shared_ptr<core::R8LowLevelBus>(),
    const std::string &sysRoot = "/sys",
    const std::string &kmsgPath = "/dev/kmsg") {
    class PortableSysfsWheaSource final : public core::R8WheaLogSource {
    public:
        PortableSysfsWheaSource(std::shared_ptr<core::R8LowLevelBus> b,
                                std::string sr,
                                std::string kp)
            : bus_(std::move(b)),
              sysRoot_(std::move(sr)),
              kmsgPath_(std::move(kp)) {}

        int fetchEventXmlLines(std::vector<std::string> &linesOut) override {
            linesOut.clear();
            return 0;
        }

        int resolveApicToThread(std::uint32_t, int &threadIdOut) override {
            threadIdOut = -1;
            return -ENOENT;
        }

        int resolvePidToName(std::uint32_t, std::string &nameOut) override {
            nameOut.clear();
            return -ENOENT;
        }

        int fetchLinuxMceFallback(std::vector<std::string> &mceLinesOut) override {
            mceLinesOut.clear();
            const std::string root = normalizeCustomRoot(sysRoot_);
            if (!root.empty()) {
                for (int i = 0; i < 32; ++i) {
                    const std::string name = "machinecheck" + std::to_string(i);
                    const std::string base = root + "/devices/system/machinecheck/" + name;
                    std::string checkInterval, tolerant, bank0;
                    const bool okInt = readTrimmed(base + "/check_interval", checkInterval);
                    const bool okTol = readTrimmed(base + "/tolerant", tolerant);
                    const bool okB0 = readTrimmed(base + "/bank0", bank0);
                    if (okInt || okTol || okB0) {
                        std::ostringstream oss;
                        oss << name;
                        if (okInt) oss << " check_interval=" << checkInterval;
                        if (okTol) oss << " tolerant=" << tolerant;
                        if (okB0) oss << " bank0=" << bank0;
                        mceLinesOut.push_back(oss.str());
                    }
                }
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

            const std::string root = normalizeCustomRoot(sysRoot_);
            if (!root.empty()) {
                scanEdacSysfs(root, out.memoryControllers);
            }

            if (!kmsgPath_.empty() && kmsgPath_ != "/dev/kmsg" &&
                kmsgPath_.find('\0') == std::string::npos) {
                std::ifstream ifs(kmsgPath_.c_str(), std::ios::binary);
                if (!ifs) {
                    out.kmsgAccessible = false;
                    out.kmsgError = (errno != 0) ? -errno : -ENOENT;
                } else {
                    out.kmsgAccessible = true;
                    out.kmsgError = 0;
                    static const std::size_t kMaxRecords = 65536u;
                    static const std::size_t kMaxBytes = 8u * 1024u * 1024u;
                    std::size_t totalBytes = 0u;
                    std::string line;
                    while (std::getline(ifs, line)) {
                        totalBytes += line.size() + 1u;
                        if (totalBytes > kMaxBytes || out.kmsgRecordsScanned >= kMaxRecords) {
                            out.kmsgTruncated = true;
                            break;
                        }
                        core::r8ParseLinuxKmsgLine(line, out, state);
                    }
                }
            } else {
                out.kmsgAccessible = false;
                out.kmsgError = -ENOENT;
            }

            core::r8FinalizeLinuxRasSummary(out, state);
            if (out.populated) return 0;
            return (out.kmsgError != 0) ? out.kmsgError : -ENOENT;
        }

    private:
        static std::string normalizeCustomRoot(const std::string &sr) {
            if (sr.empty() || sr == "/sys" || sr.find('\0') != std::string::npos) {
                return std::string();
            }
            std::string root = sr;
            while (root.size() > 1u && (root.back() == '/' || root.back() == '\\')) {
                root.pop_back();
            }
            return root;
        }

        static bool readTrimmed(const std::string &path, std::string &out) {
            out.clear();
            std::ifstream ifs(path.c_str(), std::ios::binary);
            if (!ifs) return false;
            char buf[257];
            ifs.read(buf, static_cast<std::streamsize>(sizeof(buf)));
            const std::streamsize got = ifs.gcount();
            if (got <= 0 || got > 256) return false;
            std::string raw(buf, static_cast<std::size_t>(got));
            const std::size_t nulPos = raw.find('\0');
            if (nulPos != std::string::npos) raw.resize(nulPos);
            const std::size_t b = raw.find_first_not_of(" \t\r\n");
            if (b == std::string::npos) return false;
            const std::size_t e = raw.find_last_not_of(" \t\r\n");
            out = raw.substr(b, e - b + 1u);
            return true;
        }

        static bool readU64(const std::string &path, std::uint64_t &out) {
            out = 0u;
            std::string s;
            if (!readTrimmed(path, s) || s.empty()) return false;
            for (std::size_t i = 0; i < s.size(); ++i) {
                if (!std::isdigit(static_cast<unsigned char>(s[i]))) return false;
            }
            char *end = nullptr;
            errno = 0;
            const unsigned long long v = std::strtoull(s.c_str(), &end, 10);
            if (errno != 0 || end != s.c_str() + s.size()) return false;
            out = static_cast<std::uint64_t>(v);
            return true;
        }

        static void scanEdacSysfs(const std::string &root,
                                  std::vector<core::R8LinuxEdacMcInfo> &outMcs) {
            for (int m = 0; m < 32; ++m) {
                const std::string mcId = "mc" + std::to_string(m);
                const std::string base = root + "/devices/system/edac/mc/" + mcId;
                std::string mcName;
                std::uint64_t ce = 0u, ue = 0u, ceNi = 0u, ueNi = 0u, secReset = 0u, szMb = 0u;
                const bool okName = readTrimmed(base + "/mc_name", mcName);
                const bool okCe = readU64(base + "/ce_count", ce);
                const bool okUe = readU64(base + "/ue_count", ue);
                const bool okCeNi = readU64(base + "/ce_noinfo_count", ceNi);
                const bool okUeNi = readU64(base + "/ue_noinfo_count", ueNi);
                const bool okReset = readU64(base + "/seconds_since_reset", secReset);
                const bool okSize = readU64(base + "/size_mb", szMb);
                if (!okName && !okCe && !okUe && !okCeNi && !okUeNi && !okReset && !okSize) {
                    continue;
                }
                core::R8LinuxEdacMcInfo info;
                info.id = mcId;
                info.mcName = mcName;
                info.sizeMb = szMb;
                info.secondsSinceReset = secReset;
                info.ceCount = ce;
                info.ueCount = ue;
                info.ceNoinfoCount = ceNi;
                info.ueNoinfoCount = ueNi;

                auto scanDimms = [&](const char *prefix) {
                    for (int d = 0; d < 32; ++d) {
                        const std::string dId = std::string(prefix) + std::to_string(d);
                        const std::string dBase = base + "/" + dId;
                        core::R8LinuxEdacDimmInfo di;
                        di.id = dId;
                        const bool hasLbl = readTrimmed(dBase + "/dimm_label", di.label);
                        const bool hasLoc = readTrimmed(dBase + "/dimm_location", di.location);
                        const bool hasMt = readTrimmed(dBase + "/dimm_mem_type", di.memType);
                        const bool hasEm = readTrimmed(dBase + "/dimm_edac_mode", di.edacMode);
                        const bool hasSz = readU64(dBase + "/size", di.sizeMb);
                        const bool hasCe = readU64(dBase + "/dimm_ce_count", di.ceCount);
                        const bool hasUe = readU64(dBase + "/dimm_ue_count", di.ueCount);
                        if (hasLbl || hasLoc || hasMt || hasEm || hasSz || hasCe || hasUe) {
                            info.dimms.push_back(di);
                        }
                    }
                };
                scanDimms("dimm");
                if (info.dimms.empty()) scanDimms("rank");
                if (info.dimms.empty()) {
                    for (int c = 0; c < 32; ++c) {
                        const std::string cId = "csrow" + std::to_string(c);
                        const std::string cBase = base + "/" + cId;
                        core::R8LinuxEdacDimmInfo di;
                        di.id = cId;
                        bool hasLbl = readTrimmed(cBase + "/ch0_dimm_label", di.label);
                        if (!hasLbl) hasLbl = readTrimmed(cBase + "/ch1_dimm_label", di.label);
                        const bool hasMt = readTrimmed(cBase + "/mem_type", di.memType);
                        const bool hasEm = readTrimmed(cBase + "/edac_mode", di.edacMode);
                        const bool hasSz = readU64(cBase + "/size_mb", di.sizeMb);
                        const bool hasCe = readU64(cBase + "/ce_count", di.ceCount);
                        const bool hasUe = readU64(cBase + "/ue_count", di.ueCount);
                        if (hasLbl || hasMt || hasEm || hasSz || hasCe || hasUe) {
                            info.dimms.push_back(di);
                        }
                    }
                }
                outMcs.push_back(info);
            }
        }

        std::shared_ptr<core::R8LowLevelBus> bus_;
        std::string sysRoot_;
        std::string kmsgPath_;
    };

    return std::shared_ptr<core::R8WheaLogSource>(
        new PortableSysfsWheaSource(std::move(bus), sysRoot, kmsgPath));
}
#endif
std::shared_ptr<core::R8IgclBackend> makeLinuxDlopenIgclBackend();
std::shared_ptr<core::R8SmbusI2cTransport> makeLinuxI2cDevTransport(int busNum);
// Scans /sys/bus/i2c/devices/i2c-*/name and returns the preferred SMBus bus index
// (AMD PIIX4 port 0 / PIIX4 when preferAmd, Intel I801 otherwise), or -1 if none found.
int discoverPreferredLinuxSmbusBus(bool preferAmd);
// Returns a lazy /dev/i2c-* SMBus transport. When explicitBus >= 0, targets /dev/i2c-<explicitBus>;
// when explicitBus < 0, lazily auto-discovers the host's preferred PIIX4/I801 bus on first I/O.
std::shared_ptr<core::R8SmbusI2cTransport> makeLinuxI2cSmbusTransportForHost(
    bool preferAmd, int explicitBus = -1);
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

#ifdef __linux__
// Reads Linux DMI baseboard product name from <sysRoot>/class/dmi/id/board_name,
// falling back to <sysRoot>/devices/virtual/dmi/id/board_name (max 256 bytes,
// ASCII whitespace trimmed). Returns "" on error.
std::string readLinuxDmiBoardName(const std::string &sysRoot = "/sys");

// Reads AMD k10temp CPU temperature from <sysRoot>/class/hwmon/hwmon*/{name,temp*_input,temp*_label}.
// Prefers Tccd* sensors when present (average and max), falling back to temp1_input (Tctl).
// Returns 0 on success or negative errno on failure.
int readLinuxK10TempC(double &avgCOut,
                      double &maxCOut,
                      const std::string &sysRoot = "/sys");
#else
// Returns "" on non-Linux for the default "/sys" root; supports bounded reads
// from a caller-provided temporary sysRoot for portable cross-platform unit tests.
inline std::string readLinuxDmiBoardName(const std::string &sysRoot = "/sys") {
    if (sysRoot.empty() || sysRoot == "/sys" || sysRoot.find('\0') != std::string::npos) {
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
        std::ifstream ifs(candidates[i].c_str(), std::ios::binary);
        if (!ifs) continue;
        char buf[257];
        ifs.read(buf, static_cast<std::streamsize>(sizeof(buf)));
        const std::streamsize got = ifs.gcount();
        if (got <= 0 || got > 256) continue;
        std::string raw(buf, static_cast<std::size_t>(got));
        const std::size_t nulPos = raw.find('\0');
        if (nulPos != std::string::npos) raw.resize(nulPos);
        const std::size_t b = raw.find_first_not_of(" \t\r\n");
        if (b == std::string::npos) continue;
        const std::size_t e = raw.find_last_not_of(" \t\r\n");
        return raw.substr(b, e - b + 1u);
    }
    return std::string();
}

inline int readLinuxK10TempC(double &avgCOut,
                             double &maxCOut,
                             const std::string &sysRoot = "/sys") {
    avgCOut = 0.0;
    maxCOut = 0.0;
    if (sysRoot.empty() || sysRoot == "/sys" || sysRoot.find('\0') != std::string::npos) {
        return -ENOENT;
    }
    std::string root = sysRoot;
    while (root.size() > 1u && (root.back() == '/' || root.back() == '\\')) {
        root.pop_back();
    }
    auto readTrimmed = [](const std::string &path, std::string &out) -> bool {
        out.clear();
        std::ifstream ifs(path.c_str(), std::ios::binary);
        if (!ifs) return false;
        char buf[129];
        ifs.read(buf, static_cast<std::streamsize>(sizeof(buf)));
        const std::streamsize got = ifs.gcount();
        if (got <= 0 || got > 128) return false;
        std::string raw(buf, static_cast<std::size_t>(got));
        const std::size_t nulPos = raw.find('\0');
        if (nulPos != std::string::npos) raw.resize(nulPos);
        const std::size_t b = raw.find_first_not_of(" \t\r\n");
        if (b == std::string::npos) return false;
        const std::size_t e = raw.find_last_not_of(" \t\r\n");
        out = raw.substr(b, e - b + 1u);
        return true;
    };
    auto parseTempC = [](const std::string &s, double &tempOut) -> bool {
        char *end = nullptr;
        errno = 0;
        const long long milli = std::strtoll(s.c_str(), &end, 10);
        if (errno != 0 || end == s.c_str() || *end != '\0') return false;
        const double c = static_cast<double>(milli) / 1000.0;
        if (c < -49.0 || c > 150.0) return false;
        tempOut = c;
        return true;
    };
    for (int idx = 0; idx < 16; ++idx) {
        const std::string dir = root + "/class/hwmon/hwmon" + std::to_string(idx);
        std::string name;
        if (!readTrimmed(dir + "/name", name) || name != "k10temp") continue;
        std::vector<double> tccdVals;
        bool hasTctl = false;
        double tctlVal = 0.0;
        for (int t = 1; t <= 16; ++t) {
            std::string valStr;
            double tempC = 0.0;
            if (!readTrimmed(dir + "/temp" + std::to_string(t) + "_input", valStr) ||
                !parseTempC(valStr, tempC)) {
                continue;
            }
            if (t == 1) {
                hasTctl = true;
                tctlVal = tempC;
            }
            std::string label;
            if (readTrimmed(dir + "/temp" + std::to_string(t) + "_label", label)) {
                if (detail::toLowerAscii(label).compare(0u, 4u, "tccd") == 0) {
                    tccdVals.push_back(tempC);
                }
            }
        }
        if (!tccdVals.empty()) {
            double sum = 0.0;
            double hi = tccdVals[0];
            for (std::size_t i = 0; i < tccdVals.size(); ++i) {
                sum += tccdVals[i];
                if (tccdVals[i] > hi) hi = tccdVals[i];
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
    }
    return -ENOENT;
}
#endif

// Populates all lazy Linux OS adapters on `bundle`.
// - When defaultI2cBus >= 0, binds a lazy /dev/i2c-<defaultI2cBus> adapter.
// - When defaultI2cBus < 0 (default), binds a lazy auto-discovering SMBus adapter that
//   selects the preferred PIIX4/I801 bus on first I/O (zero syscalls during attach).
void attachLinuxR9Devices(core::R9LiveTransportBundle &bundle, int defaultI2cBus = -1);

} } // namespace octool::platform
