// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <map>
#include <string>
#include <vector>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

enum class EcramViewerEdition { Linux, Windows };
enum class EcramViewerOperation { Open, Advance, Edit, OtherTimer, Close, Delete };
struct EcramViewerEvent {
    EcramViewerOperation operation;
    unsigned window; // One-based opening order for Edit, OtherTimer, Close and Delete.
    unsigned toMs;   // Absolute fixture clock for Advance.
    std::map<std::string, std::string> fields; // Original QLineEdit names for Edit.
};

// Each call starts a new modeled process. A refresh stops at the grid callback.
// A successful replay replaces the viewer fields. Invalid input leaves the prior result intact.
void replayEcramViewerLifecycle(EcramViewerEdition edition, const std::vector<EcramViewerEvent> &events,
                                unsigned viewWindow, BoardPanelResult &result,
                                const std::map<std::string, std::string> *overrides = nullptr);
void decodeR7Wrx90D(const capture_json::Json &inputs, BoardPanelResult &result,
                    const std::map<std::string, std::string> *overrides = nullptr);
} }
