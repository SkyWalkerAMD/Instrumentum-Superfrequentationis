// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <iosfwd>
#include <string>
#include <vector>

namespace octool { namespace cli {

bool isR8Command(const std::string &name);
int runR8Command(const std::vector<std::string> &args, std::ostream &out);
const char *r8HelpAppendix();

} }
