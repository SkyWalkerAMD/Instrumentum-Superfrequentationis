// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "commands.h"

#include <iosfwd>
#include <memory>
#include <string>
#include <vector>

namespace octool { namespace core {
class R8I3cUartTransport;
class R8SmbusI2cTransport;
} } // namespace octool::core

namespace octool { namespace cli {

// Domain D13 (R8.4-S10 I3C Master/Slave, Wizard FSM & Register Grid) CLI handlers.
// Authoritative parity entry: `r9-i3c` with 10 subcommands matching r9_parity_catalog.cpp.

bool isR9D13Command(const std::string &name);

int runR9D13Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory);

// Test/DI entry point allowing deterministic mock R8I3cUartTransport / R8SmbusI2cTransport
// injection while executing the exact same option validation, --apply safety gates,
// and r84_s10_i3c protocol engine paths as runR9D13Command().
int runR9D13CommandWithTransport(
    const std::vector<std::string> &args,
    std::ostream &out,
    const BackendFactory &factory,
    const std::shared_ptr<core::R8I3cUartTransport> &uartOverride,
    const std::shared_ptr<core::R8SmbusI2cTransport> &i2cOverride =
        std::shared_ptr<core::R8SmbusI2cTransport>());

const char *r9D13HelpAppendix();

} } // namespace octool::cli
