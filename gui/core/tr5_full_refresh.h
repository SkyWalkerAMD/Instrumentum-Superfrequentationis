// SPDX-License-Identifier: GPL-2.0-only
#pragma once

namespace octool { namespace core {
namespace capture_json { struct Json; }
class Tr5FirstApplyBus;
class Tr5LoadlineSimulation;
struct BoardPanelResult;

// A write-side wait occurs before refresh reads or changes any controls.
void appendTr5BeforeRefreshDisplay(const capture_json::Json &inputs, BoardPanelResult &result);

// Replays tr5_mb2::refresh against the same simulated EC that accepted the
// preceding edits. Clocks and the two load-line devices come from full_refresh.
void appendTr5FullRefresh(const capture_json::Json &inputs, Tr5FirstApplyBus &bus,
                          BoardPanelResult &result);
void appendTr5FullRefresh(const capture_json::Json &inputs, Tr5FirstApplyBus &bus,
                          Tr5LoadlineSimulation &loadlines, BoardPanelResult &result);
void decodeTr5FullRefresh(const capture_json::Json &inputs, BoardPanelResult &result);
} }
