// SPDX-License-Identifier: GPL-2.0-only
#pragma once

namespace octool { namespace core {
namespace capture_json { struct Json; }
class Tr5LoadlineSimulation;
struct BoardPanelResult;

// The second Apply slot reuses the two load-line devices during the ensuing full refresh.
void appendTr5LoadlinePanelRefresh(const capture_json::Json &inputs, Tr5LoadlineSimulation &loadlines,
                                   BoardPanelResult &result);
} }
