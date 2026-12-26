// SPDX-License-Identifier: GPL-2.0-only
#include "r9_cli_common.h"

#ifdef __linux__
#include "platform/linux_r9_devices.h"
#include <sys/stat.h>
#endif

#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <ostream>
#include <sstream>
#include <utility>

namespace octool { namespace cli {

namespace {

bool containsKey(const std::vector<std::string> &list, const std::string &key) {
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (list[i] == key) return true;
    }
    return false;
}

std::string trimCopy(const std::string &s) {
    const std::size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    const std::size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1u);
}

} // namespace

int r9EmitEnvelope(std::ostream &out,
                   const std::string &command,
                   int code,
                   int error,
                   const std::string &detail,
                   const Fields &data) {
    out << object({
        {"schema_version", "1"},
        {"command", quote(command)},
        {"ok", boolean(code == 0)},
        {"error", number(static_cast<double>(error))},
        {"error_message", quote(detail)},
        {"data", object(data)}
    }) << '\n';
    if (!out) return 3;
    return code;
}

std::string r9HexString(std::uint64_t value, unsigned widthBytes) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::nouppercase;
    if (widthBytes > 0u) {
        oss << std::setfill('0') << std::setw(static_cast<int>(widthBytes * 2u));
    }
    oss << value;
    return oss.str();
}

std::string r9ErrnoMessage(int err) {
    const long long e = (err < 0) ? -static_cast<long long>(err) : static_cast<long long>(err);
    switch (e) {
    case 0: return std::string();
    case EINVAL: return "Invalid argument";
    case EACCES: return "Permission denied";
    case EPERM: return "Operation not permitted";
    case ENODEV: return "No such device";
    case ENOENT: return "No such file or directory";
    case EIO: return "Input/output error";
    case EBUSY: return "Device or resource busy";
    case ETIMEDOUT: return "Operation timed out";
    case ECANCELED: return "Operation canceled";
    case ERANGE: return "Result out of range";
    case EFBIG: return "File too large";
    case ENOMEM: return "Out of memory";
    case EOPNOTSUPP: return "Operation not supported";
    default: return "Error " + std::to_string(-e);
    }
}

int R9CliOptions::parse(const std::vector<std::string> &args,
                        std::size_t startIndex,
                        const std::vector<std::string> &allowedFlags,
                        const std::vector<std::string> &allowedValueKeys,
                        std::string &errorOut) {
    flags_.clear();
    values_.clear();
    positionals_.clear();
    errorOut.clear();

    for (std::size_t i = startIndex; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg.size() >= 2u && arg[0] == '-' && arg[1] == '-') {
            const std::size_t eq = arg.find('=');
            const std::string key = (eq == std::string::npos) ? arg : arg.substr(0, eq);
            const bool hasEq = (eq != std::string::npos);

            if (containsKey(allowedFlags, key)) {
                if (hasEq) {
                    errorOut = "Flag does not take a value: " + key;
                    return -EINVAL;
                }
                if (flags_.count(key) != 0u) {
                    errorOut = "Duplicate option: " + key;
                    return -EINVAL;
                }
                flags_.insert(key);
            } else if (containsKey(allowedValueKeys, key)) {
                if (values_.count(key) != 0u) {
                    errorOut = "Duplicate option: " + key;
                    return -EINVAL;
                }
                std::string val;
                if (hasEq) {
                    val = arg.substr(eq + 1u);
                } else {
                    if (i + 1u >= args.size()) {
                        errorOut = "Missing value for option: " + key;
                        return -EINVAL;
                    }
                    val = args[++i];
                }
                if (val.empty()) {
                    errorOut = "Empty value for option: " + key;
                    return -EINVAL;
                }
                values_[key] = val;
            } else {
                errorOut = "Unknown option: " + key;
                return -EINVAL;
            }
        } else if (!arg.empty() && arg[0] == '-') {
            errorOut = "Unknown option: " + arg;
            return -EINVAL;
        } else {
            positionals_.push_back(arg);
        }
    }
    return 0;
}

bool R9CliOptions::hasFlag(const std::string &flag) const {
    return flags_.count(flag) != 0u;
}

bool R9CliOptions::hasValue(const std::string &key) const {
    return values_.count(key) != 0u;
}

std::string R9CliOptions::getString(const std::string &key, const std::string &defaultVal) const {
    const auto it = values_.find(key);
    return (it == values_.end()) ? defaultVal : it->second;
}

bool R9CliOptions::parseUInt64(const std::string &text, std::uint64_t &out, std::uint64_t maxVal) {
    out = 0;
    const std::string t = trimCopy(text);
    if (t.empty() || t[0] == '-' || t[0] == '+') return false;
    int base = 10;
    std::size_t pos = 0;
    if (t.size() > 2u && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
        base = 16;
        pos = 2u;
    }
    if (pos >= t.size()) return false;
    for (std::size_t i = pos; i < t.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(t[i]);
        const bool ok = (base == 16) ? (std::isxdigit(ch) != 0) : (std::isdigit(ch) != 0);
        if (!ok) return false;
    }
    char *end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(t.c_str() + pos, &end, base);
    if (errno != 0 || end == t.c_str() + pos || *end != '\0') return false;
    if (static_cast<std::uint64_t>(v) > maxVal) return false;
    out = static_cast<std::uint64_t>(v);
    return true;
}

bool R9CliOptions::parseHex64(const std::string &text, std::uint64_t &out, std::uint64_t maxVal) {
    out = 0;
    const std::string t = trimCopy(text);
    if (t.empty() || t[0] == '-' || t[0] == '+') return false;
    std::size_t pos = 0;
    if (t.size() > 2u && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
        pos = 2u;
    }
    if (pos >= t.size()) return false;
    for (std::size_t i = pos; i < t.size(); ++i) {
        if (!std::isxdigit(static_cast<unsigned char>(t[i]))) return false;
    }
    char *end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(t.c_str() + pos, &end, 16);
    if (errno != 0 || end == t.c_str() + pos || *end != '\0') return false;
    if (static_cast<std::uint64_t>(v) > maxVal) return false;
    out = static_cast<std::uint64_t>(v);
    return true;
}

bool R9CliOptions::parseInt64(const std::string &text,
                              std::int64_t &out,
                              std::int64_t minVal,
                              std::int64_t maxVal) {
    out = 0;
    const std::string t = trimCopy(text);
    if (t.empty()) return false;
    std::size_t pos = 0;
    if (t[0] == '-' || t[0] == '+') pos = 1u;
    if (pos >= t.size()) return false;
    for (std::size_t i = pos; i < t.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(t[i]))) return false;
    }
    char *end = nullptr;
    errno = 0;
    const long long v = std::strtoll(t.c_str(), &end, 10);
    if (errno != 0 || end == t.c_str() || *end != '\0') return false;
    if (static_cast<std::int64_t>(v) < minVal || static_cast<std::int64_t>(v) > maxVal) {
        return false;
    }
    out = static_cast<std::int64_t>(v);
    return true;
}

bool R9CliOptions::parseDouble(const std::string &text,
                               double &out,
                               double minVal,
                               double maxVal) {
    out = 0.0;
    const std::string t = trimCopy(text);
    if (t.empty()) return false;
    char *end = nullptr;
    errno = 0;
    const double v = std::strtod(t.c_str(), &end);
    if (errno != 0 || end == t.c_str() || *end != '\0') return false;
    if (!std::isfinite(v) || v < minVal || v > maxVal) return false;
    out = v;
    return true;
}

bool R9CliOptions::parseBool(const std::string &text, bool &out) {
    const std::string t = trimCopy(text);
    if (t == "true" || t == "1" || t == "on" || t == "yes") {
        out = true;
        return true;
    }
    if (t == "false" || t == "0" || t == "off" || t == "no") {
        out = false;
        return true;
    }
    return false;
}

bool R9CliOptions::getUInt64(const std::string &key,
                             std::uint64_t &out,
                             std::string &errorOut,
                             std::uint64_t maxVal,
                             bool required,
                             std::uint64_t defaultVal) const {
    const auto it = values_.find(key);
    if (it == values_.end()) {
        if (required) {
            errorOut = "Missing required option: " + key;
            return false;
        }
        out = defaultVal;
        return true;
    }
    if (!parseUInt64(it->second, out, maxVal)) {
        errorOut = "Invalid unsigned integer for " + key + ": " + it->second;
        return false;
    }
    return true;
}

bool R9CliOptions::getHex64(const std::string &key,
                            std::uint64_t &out,
                            std::string &errorOut,
                            std::uint64_t maxVal,
                            bool required,
                            std::uint64_t defaultVal) const {
    const auto it = values_.find(key);
    if (it == values_.end()) {
        if (required) {
            errorOut = "Missing required option: " + key;
            return false;
        }
        out = defaultVal;
        return true;
    }
    if (!parseHex64(it->second, out, maxVal)) {
        errorOut = "Invalid hexadecimal value for " + key + ": " + it->second;
        return false;
    }
    return true;
}

bool R9CliOptions::getInt64(const std::string &key,
                            std::int64_t &out,
                            std::string &errorOut,
                            std::int64_t minVal,
                            std::int64_t maxVal,
                            bool required,
                            std::int64_t defaultVal) const {
    const auto it = values_.find(key);
    if (it == values_.end()) {
        if (required) {
            errorOut = "Missing required option: " + key;
            return false;
        }
        out = defaultVal;
        return true;
    }
    if (!parseInt64(it->second, out, minVal, maxVal)) {
        errorOut = "Invalid integer for " + key + ": " + it->second;
        return false;
    }
    return true;
}

bool R9CliOptions::getDouble(const std::string &key,
                             double &out,
                             std::string &errorOut,
                             double minVal,
                             double maxVal,
                             bool required,
                             double defaultVal) const {
    const auto it = values_.find(key);
    if (it == values_.end()) {
        if (required) {
            errorOut = "Missing required option: " + key;
            return false;
        }
        out = defaultVal;
        return true;
    }
    if (!parseDouble(it->second, out, minVal, maxVal)) {
        errorOut = "Invalid floating-point number for " + key + ": " + it->second;
        return false;
    }
    return true;
}

bool R9CliOptions::getBool(const std::string &key,
                           bool &out,
                           std::string &errorOut,
                           bool required,
                           bool defaultVal) const {
    const auto it = values_.find(key);
    if (it == values_.end()) {
        if (required) {
            errorOut = "Missing required option: " + key;
            return false;
        }
        out = defaultVal;
        return true;
    }
    if (!parseBool(it->second, out)) {
        errorOut = "Invalid boolean for " + key + ": " + it->second;
        return false;
    }
    return true;
}

int r9RequireApplyFlag(const R9CliOptions &opts,
                       const std::string &operationName,
                       std::string &errorOut) {
    if (opts.hasFlag("--apply")) return 0;
    errorOut = "Write operation '" + operationName + "' requires explicit --apply flag";
    return -EINVAL;
}

int r9RejectHardBlockedWrite(const std::string &featureName,
                             std::string &errorOut) {
    errorOut = "Live hardware write is permanently hard-blocked for '" + featureName + "'";
    return -EPERM;
}

R9CliLazyHardware::R9CliLazyHardware(const BackendFactory &factory,
                                     const core::R9LiveTransportConfig &config)
    : factory_(factory),
      config_(config),
      opened_(false),
      openError_(0) {}

void R9CliLazyHardware::attachOsDevicesOnly(core::R9LiveTransportBundle &bundle) const {
#ifdef __linux__
    octool::platform::attachLinuxR9Devices(bundle);
#else
    (void)bundle;
#endif
}

int R9CliLazyHardware::acquire(core::R9LiveTransportBundle &outBundle, std::string *errorOut) {
    if (opened_) {
        if (openError_ == 0) outBundle = cached_;
        else if (errorOut) *errorOut = r9ErrnoMessage(openError_);
        return openError_;
    }

    opened_ = true;
    if (!factory_) {
        openError_ = -ENODEV;
        if (errorOut) *errorOut = "No hardware backend factory available";
        return openError_;
    }

    std::unique_ptr<core::HardwareBackend> backend = factory_();
    if (!backend) {
        openError_ = -ENODEV;
        if (errorOut) *errorOut = "Hardware backend unavailable";
        return openError_;
    }

    auto service = std::make_shared<core::HardwareService>(std::move(backend));
    core::R9CallbackLowLevelBus::ExecFn execFn =
        [service](const core::Request &req) -> core::Reply {
            return service->execute(req);
        };
    core::R9CallbackLowLevelBus::CpuIdFn cpuidFn =
        [service](unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) -> core::CpuIdReply {
            return service->cpuid(cpu, leaf, subleaf);
        };

    cached_ = core::makeR9LiveTransportBundle(
        std::move(execFn), std::move(cpuidFn),
        core::R9CallbackLowLevelBus::CheckpointFn(), config_);
    attachOsDevicesOnly(cached_);
    openError_ = 0;
    outBundle = cached_;
    return 0;
}

int r9ReadCaptureFileBytes(const std::string &path,
                           std::vector<std::uint8_t> &out,
                           std::string &errorOut,
                           std::size_t maxBytes) {
    out.clear();
    errorOut.clear();
    if (path.empty() || path.find('\0') != std::string::npos) {
        errorOut = "Invalid capture file path";
        return -EINVAL;
    }

#ifdef __linux__
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) {
        const int err = -errno;
        errorOut = "Cannot access capture file: " + r9ErrnoMessage(err);
        return err;
    }
    if (!S_ISREG(st.st_mode)) {
        errorOut = "Capture path must be a regular file";
        return -EINVAL;
    }
    if (st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) > static_cast<std::uint64_t>(maxBytes)) {
        errorOut = "Capture file exceeds maximum size limit";
        return -EFBIG;
    }
#endif

    std::ifstream input(path.c_str(), std::ios::binary);
    if (!input) {
        errorOut = "Failed to open capture file: " + path;
        return -ENOENT;
    }

    char chunk[4096];
    while (input.good()) {
        input.read(chunk, sizeof(chunk));
        const std::streamsize got = input.gcount();
        if (got > 0) {
            const std::size_t n = static_cast<std::size_t>(got);
            if (out.size() + n > maxBytes) {
                out.clear();
                errorOut = "Capture file exceeds maximum size limit";
                return -EFBIG;
            }
            const std::uint8_t *ptr = reinterpret_cast<const std::uint8_t *>(chunk);
            out.insert(out.end(), ptr, ptr + n);
        }
    }
    if (input.bad()) {
        out.clear();
        errorOut = "I/O error while reading capture file";
        return -EIO;
    }
    return 0;
}

int r9ReadCaptureFileText(const std::string &path,
                          std::string &out,
                          std::string &errorOut,
                          std::size_t maxBytes) {
    out.clear();
    std::vector<std::uint8_t> bytes;
    const int rc = r9ReadCaptureFileBytes(path, bytes, errorOut, maxBytes);
    if (rc != 0) return rc;
    out.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    return 0;
}

} } // namespace octool::cli
