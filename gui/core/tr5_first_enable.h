// SPDX-License-Identifier: GPL-2.0-only
#pragma once

namespace octool { namespace core {
class Tr5FirstApplyBus;

// Enable section of tr5_mb2's first Apply slot. The caller owns the simulated
// EC, the following Write / Applied! notice and the panel refresh.
void applyTr5FirstEnable(Tr5FirstApplyBus &bus, bool checked);
} }
