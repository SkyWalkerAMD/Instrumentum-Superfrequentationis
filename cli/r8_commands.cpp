// SPDX-License-Identifier: GPL-2.0-only
#include "r8_commands.h"
#include "json.h"
#include "core/board_panel_registry.h"
#include <cerrno>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace octool { namespace cli {
namespace {

int emitEnvelope(std::ostream &out, const std::string &command, int code, int error,
                 const std::string &detail, const Fields &data) {
    out << object({
        {"schema_version", "1"},
        {"command", quote(command)},
        {"ok", boolean(code == 0)},
        {"error", number(error)},
        {"error_message", quote(detail)},
        {"data", object(data)}
    }) << '\n';
    if (!out) return 3;
    return code;
}

int runR8Actions(const std::vector<std::string> &args, std::ostream &out) {
    bool seenJson = false;
    bool seenBoard = false;
    bool editableOnly = false;
    bool readonlyOnly = false;
    std::string boardFilter;

    try {
        for (std::size_t i = 1; i < args.size(); ++i) {
            const std::string &arg = args[i];
            if (arg == "--json") {
                if (seenJson) throw std::invalid_argument("Duplicate option: --json");
                seenJson = true;
            } else if (arg == "--editable-only") {
                if (editableOnly) throw std::invalid_argument("Duplicate option: --editable-only");
                editableOnly = true;
            } else if (arg == "--readonly-only") {
                if (readonlyOnly) throw std::invalid_argument("Duplicate option: --readonly-only");
                readonlyOnly = true;
            } else if (arg == "--board") {
                if (seenBoard) throw std::invalid_argument("Duplicate option: --board");
                if (i + 1 >= args.size()) throw std::invalid_argument("Missing value for option: --board");
                const std::string &val = args[++i];
                if (val.empty() || val[0] == '-') throw std::invalid_argument("Invalid board filter: " + val);
                seenBoard = true;
                boardFilter = val;
            } else {
                throw std::invalid_argument("Unknown option: " + arg);
            }
        }
        if (editableOnly && readonlyOnly) {
            throw std::invalid_argument("Conflicting options: --editable-only and --readonly-only");
        }
    } catch (const std::invalid_argument &error) {
        return emitEnvelope(out, args[0], 2, -EINVAL, error.what(), {});
    }

    const auto r8Actions = core::listR8PanelActions();
    const auto legacyActions = core::listLegacyPanelActions();

    std::set<std::string> uniqueBoards;
    std::vector<std::string> actionItems;
    actionItems.reserve(r8Actions.size());
    for (const auto &entry : r8Actions) {
        uniqueBoards.insert(entry.board);
        if (seenBoard && entry.board != boardFilter) continue;
        if (editableOnly && !entry.editable) continue;
        if (readonlyOnly && entry.editable) continue;
        actionItems.push_back(object({
            {"board", quote(entry.board)},
            {"action", quote(entry.name)},
            {"editable", boolean(entry.editable)}
        }));
    }

    std::vector<std::string> boardItems;
    boardItems.reserve(uniqueBoards.size());
    for (const auto &b : uniqueBoards) {
        boardItems.push_back(quote(b));
    }

    const std::string editableFilter = editableOnly ? "editable" : (readonlyOnly ? "readonly" : "all");
    const Fields data = {
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"total_r8_actions", number(static_cast<double>(r8Actions.size()))},
        {"legacy_explicit_actions", number(static_cast<double>(legacyActions.size()))},
        {"matched_actions", number(static_cast<double>(actionItems.size()))},
        {"board_filter", seenBoard ? quote(boardFilter) : std::string("null")},
        {"editable_filter", quote(editableFilter)},
        {"boards", array(boardItems)},
        {"actions", array(actionItems)}
    };
    return emitEnvelope(out, args[0], 0, 0, "", data);
}

} // namespace

bool isR8Command(const std::string &name) {
    return name == "r8-actions";
}

int runR8Command(const std::vector<std::string> &args, std::ostream &out) {
    if (!args.empty() && args[0] == "r8-actions") {
        return runR8Actions(args, out);
    }
    return emitEnvelope(out, args.empty() ? std::string() : args[0],
                        2, -EINVAL, "Unknown R8 command", {});
}

const char *r8HelpAppendix() {
    return "\nR8 offline registry commands:\n"
           "  r8-actions [--board NAME] [--editable-only|--readonly-only] [--json]\n"
           "                                   List registered R8 offline capture actions (no hardware access)\n";
}

} }
