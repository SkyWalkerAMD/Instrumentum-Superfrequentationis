// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstddef>
#include <map>
#include <string>
#include <vector>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

using BoardPanelDecodeFn = void (*)(const capture_json::Json &, BoardPanelResult &,
                                    const std::map<std::string, std::string> *);

struct PanelAction {
    const char *board;
    const char *name;
    bool editable;
    BoardPanelDecodeFn decode;
};

struct PanelActionTable {
    const PanelAction *entries;
    std::size_t count;
};

struct RegisteredPanelAction {
    std::string board;
    std::string name;
    bool editable;
};

inline const PanelAction *findPanelActionInTable(const PanelActionTable &table,
                                                 const std::string &board,
                                                 const std::string &name) {
    if (!table.entries) return nullptr;
    for (std::size_t i = 0; i < table.count; ++i) {
        if (board == table.entries[i].board && name == table.entries[i].name)
            return &table.entries[i];
    }
    return nullptr;
}

// Enumerate registered offline board/panel actions without opening hardware.
std::vector<RegisteredPanelAction> listLegacyPanelActions();
std::vector<RegisteredPanelAction> listR8PanelActions();

} }
