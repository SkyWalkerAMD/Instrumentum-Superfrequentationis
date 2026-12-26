// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "commands.h"

#include <iosfwd>
#include <string>
#include <vector>

namespace octool { namespace cli {

bool isR9D01Command(const std::string &name);
int runR9D01Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory);
const char *r9D01HelpAppendix();

} } // namespace octool::cli
