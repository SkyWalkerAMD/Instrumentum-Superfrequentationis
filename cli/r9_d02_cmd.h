// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "commands.h"
#include "core/r9_live_transport.h"

#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <string>
#include <vector>

namespace octool { namespace cli {

// Injectable test/transport seam for D02 OS-device commands.
// When callbacks are unset (default), live subcommands acquire Linux lazy
// OS-device adapters via R9CliLazyHardware (attachLinuxR9Devices) ONLY after
// all CLI argument and --apply safety validation succeeds.
struct R9D02DeviceOverrides {
    std::function<std::shared_ptr<core::R8IgclBackend>()> makeIgcl;
    std::function<std::shared_ptr<core::R8CryoTransport>()> makeCryo;
    std::function<std::shared_ptr<core::R8SerialTransport>()> makeSerial;
    std::function<std::shared_ptr<core::R8WheaLogSource>(std::shared_ptr<core::R8LowLevelBus>)> makeWhea;
    std::function<std::int64_t()> nowNs;
};

bool isR9D02Command(const std::string &name);
int runR9D02Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory);
int runR9D02CommandWithDevices(const std::vector<std::string> &args,
                               std::ostream &out,
                               const BackendFactory &factory,
                               const R9D02DeviceOverrides &overrides);
const char *r9D02HelpAppendix();

} } // namespace octool::cli
