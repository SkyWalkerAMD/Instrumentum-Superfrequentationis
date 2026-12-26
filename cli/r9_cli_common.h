// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "commands.h"
#include "json.h"
#include "core/r9_live_transport.h"

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace octool { namespace cli {

constexpr std::size_t kR9MaxCaptureFileBytes = 4u * 1024u * 1024u; // 4 MiB bounded read

// Emits the canonical OCTool CLI JSON envelope (`schema_version: 1`) and
// returns `code` (or 3 if writing to `out` failed).
int r9EmitEnvelope(std::ostream &out,
                   const std::string &command,
                   int code,
                   int error,
                   const std::string &detail,
                   const Fields &data);

// Formats an unsigned integer as exact `0x...` hex string.
std::string r9HexString(std::uint64_t value, unsigned widthBytes = 0);

// Maps negative or positive errno to a deterministic English diagnostic string.
std::string r9ErrnoMessage(int err);

// Strict CLI option & value parser shared by all R9 domain CLI commands (D01..D13).
// Rejects unknown flags, duplicate flags/keys, missing values, and malformed numbers
// BEFORE any hardware backend factory is invoked.
class R9CliOptions {
public:
    int parse(const std::vector<std::string> &args,
              std::size_t startIndex,
              const std::vector<std::string> &allowedFlags,
              const std::vector<std::string> &allowedValueKeys,
              std::string &errorOut);

    bool hasFlag(const std::string &flag) const;
    bool hasValue(const std::string &key) const;
    std::string getString(const std::string &key,
                          const std::string &defaultVal = std::string()) const;
    const std::vector<std::string> &positionals() const { return positionals_; }

    static bool parseUInt64(const std::string &text,
                            std::uint64_t &out,
                            std::uint64_t maxVal = ~static_cast<std::uint64_t>(0));
    static bool parseHex64(const std::string &text,
                           std::uint64_t &out,
                           std::uint64_t maxVal = ~static_cast<std::uint64_t>(0));
    static bool parseInt64(const std::string &text,
                           std::int64_t &out,
                           std::int64_t minVal,
                           std::int64_t maxVal);
    static bool parseDouble(const std::string &text,
                            double &out,
                            double minVal = -1e300,
                            double maxVal = 1e300);
    static bool parseBool(const std::string &text, bool &out);

    bool getUInt64(const std::string &key,
                   std::uint64_t &out,
                   std::string &errorOut,
                   std::uint64_t maxVal = ~static_cast<std::uint64_t>(0),
                   bool required = false,
                   std::uint64_t defaultVal = 0) const;
    bool getHex64(const std::string &key,
                  std::uint64_t &out,
                  std::string &errorOut,
                  std::uint64_t maxVal = ~static_cast<std::uint64_t>(0),
                  bool required = false,
                  std::uint64_t defaultVal = 0) const;
    bool getInt64(const std::string &key,
                  std::int64_t &out,
                  std::string &errorOut,
                  std::int64_t minVal,
                  std::int64_t maxVal,
                  bool required = false,
                  std::int64_t defaultVal = 0) const;
    bool getDouble(const std::string &key,
                   double &out,
                   std::string &errorOut,
                   double minVal = -1e300,
                   double maxVal = 1e300,
                   bool required = false,
                   double defaultVal = 0.0) const;
    bool getBool(const std::string &key,
                 bool &out,
                 std::string &errorOut,
                 bool required = false,
                 bool defaultVal = false) const;

private:
    std::set<std::string> flags_;
    std::map<std::string, std::string> values_;
    std::vector<std::string> positionals_;
};

// Enforces explicit `--apply` opt-in for any hardware-writing CLI subcommand.
// Returns 0 when `--apply` is present; returns -EINVAL otherwise.
int r9RequireApplyFlag(const R9CliOptions &opts,
                       const std::string &operationName,
                       std::string &errorOut);

// Enforces permanent live-write block (e.g. H01 Flash EC) returning -EPERM.
int r9RejectHardBlockedWrite(const std::string &featureName,
                             std::string &errorOut);

// Strictly lazy live transport builder over BackendFactory.
// INVARIANT: Construction NEVER invokes `factory()`. `factory()` is called
// at most once when `acquire()` runs AFTER all CLI argument validation succeeds.
class R9CliLazyHardware {
public:
    explicit R9CliLazyHardware(
        const BackendFactory &factory,
        const core::R9LiveTransportConfig &config = core::R9LiveTransportConfig());

    bool opened() const { return opened_; }
    int openError() const { return openError_; }

    // Instantiates HardwareService + R9LiveTransportBundle (+ lazy Linux OS devices)
    // on first call. Returns 0 or negative -errno.
    int acquire(core::R9LiveTransportBundle &outBundle, std::string *errorOut = nullptr);

    // Populates only lazy OS-device adapters without invoking BackendFactory.
    void attachOsDevicesOnly(core::R9LiveTransportBundle &bundle) const;

private:
    BackendFactory factory_;
    core::R9LiveTransportConfig config_;
    bool opened_;
    int openError_;
    core::R9LiveTransportBundle cached_;
};

// Bounded regular-file readers for offline captures (max 4 MiB default).
int r9ReadCaptureFileBytes(const std::string &path,
                           std::vector<std::uint8_t> &out,
                           std::string &errorOut,
                           std::size_t maxBytes = kR9MaxCaptureFileBytes);

int r9ReadCaptureFileText(const std::string &path,
                          std::string &out,
                          std::string &errorOut,
                          std::size_t maxBytes = kR9MaxCaptureFileBytes);

} } // namespace octool::cli
