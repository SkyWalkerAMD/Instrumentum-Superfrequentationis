// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "commands.h"
#include <iosfwd>
#include <string>
#include <vector>

namespace octool { namespace cli {

using R9CliHandlerFn = int (*)(const std::vector<std::string> &args,
                               std::ostream &out,
                               const BackendFactory &factory);

bool isR8Command(const std::string &name);
int runR8Command(const std::vector<std::string> &args, std::ostream &out);
int runR8Command(const std::vector<std::string> &args,
                 std::ostream &out,
                 const BackendFactory &factory);
const char *r8HelpAppendix();

} }
