// SPDX-License-Identifier: GPL-2.0-only
#include "r8_commands.h"
#include "r9_cli_common.h"
#include "r9_d01_cmd.h"
#include "r9_d02_cmd.h"
#include "r9_d03_cmd.h"
#include "r9_d04_cmd.h"
#include "r9_d05_cmd.h"
#include "r9_d06_cmd.h"
#include "r9_d07_cmd.h"
#include "r9_d08_cmd.h"
#include "r9_d09_cmd.h"
#include "r9_d10_cmd.h"
#include "r9_d11_cmd.h"
#include "r9_d12_cmd.h"
#include "r9_d13_cmd.h"
#include "json.h"
#include "core/board_panel_registry.h"
#include "core/r9_parity_catalog.h"
#include <cerrno>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace octool { namespace cli {
namespace {

bool isSingleHelpInvocation(const std::vector<std::string> &args) {
    return args.size() == 2u && (args[1] == "--help" || args[1] == "-h");
}

int emitHelpText(std::ostream &out, const char *text) {
    if (text) out << text;
    return out.good() ? 0 : 3;
}

int runR8Actions(const std::vector<std::string> &args, std::ostream &out) {
    if (isSingleHelpInvocation(args)) {
        return emitHelpText(
            out,
            "Usage: octool-cli r8-actions [--board NAME] [--editable-only|--readonly-only] [--json]\n"
            "  List registered R8 offline capture actions (no hardware access).\n");
    }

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
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, error.what(), {});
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
    return r9EmitEnvelope(out, args[0], 0, 0, "", data);
}

int runR9Parity(const std::vector<std::string> &args, std::ostream &out) {
    if (isSingleHelpInvocation(args)) {
        return emitHelpText(
            out,
            "Usage: octool-cli r9-parity [--domain D01..D13] [--feature-id ID] [--command NAME] [--safety LEVEL] [--json]\n"
            "  List R9 GUI/CLI 1:1 parity catalog (no hardware access).\n");
    }

    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> allowedFlags = {"--json"};
    const std::vector<std::string> allowedKeys = {
        "--domain", "--feature-id", "--command", "--safety"
    };
    if (opts.parse(args, 1u, allowedFlags, allowedKeys, parseErr) != 0) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {});
    }

    const bool hasDomain = opts.hasValue("--domain");
    const bool hasFeature = opts.hasValue("--feature-id");
    const bool hasCommand = opts.hasValue("--command");
    const bool hasSafety = opts.hasValue("--safety");
    const std::string domainFilter = opts.getString("--domain");
    const std::string featureFilter = opts.getString("--feature-id");
    const std::string commandFilter = opts.getString("--command");
    const std::string safetyFilter = opts.getString("--safety");

    if (hasSafety &&
        safetyFilter != "read_only" &&
        safetyFilter != "explicit_apply_confirm" &&
        safetyFilter != "hard_blocked") {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Invalid --safety filter: " + safetyFilter, {});
    }

    const auto &entries = core::listR9ParityEntries();
    std::set<std::string> domains;
    std::vector<std::string> items;
    items.reserve(entries.size());

    for (std::size_t i = 0; i < entries.size(); ++i) {
        const core::R9ParityEntry &e = entries[i];
        domains.insert(e.domain);
        if (hasDomain && e.domain != domainFilter) continue;
        if (hasFeature && e.featureId != featureFilter) continue;
        if (hasCommand && e.cliCommand != commandFilter) continue;
        if (hasSafety && safetyFilter != core::r9WriteSafetyName(e.safety)) continue;

        std::vector<std::string> subs;
        subs.reserve(e.cliSubcommands.size());
        for (std::size_t j = 0; j < e.cliSubcommands.size(); ++j) {
            subs.push_back(quote(e.cliSubcommands[j]));
        }

        items.push_back(object({
            {"feature_id", quote(e.featureId)},
            {"domain", quote(e.domain)},
            {"title", quote(e.title)},
            {"gui_tab_group", quote(e.guiTabGroup)},
            {"gui_object_name", quote(e.guiObjectName)},
            {"cli_command", quote(e.cliCommand)},
            {"cli_subcommands", array(subs)},
            {"supports_live", boolean(e.supportsLive)},
            {"supports_offline", boolean(e.supportsOffline)},
            {"safety", quote(core::r9WriteSafetyName(e.safety))}
        }));
    }

    std::vector<std::string> domainList;
    domainList.reserve(domains.size());
    for (const auto &d : domains) domainList.push_back(quote(d));

    const Fields data = {
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"total_entries", number(static_cast<double>(entries.size()))},
        {"matched_entries", number(static_cast<double>(items.size()))},
        {"domains", array(domainList)},
        {"entries", array(items)}
    };
    return r9EmitEnvelope(out, args[0], 0, 0, "", data);
}

using R9DomainMatchFn = bool (*)(const std::string &name);
using R9DomainHelpFn = const char *(*)();

struct R9DomainRoute {
    R9DomainMatchFn matches;
    R9CliHandlerFn run;
    R9DomainHelpFn help;
};

const R9DomainRoute *r9DomainRoutes(std::size_t &countOut) {
    static const R9DomainRoute kDomains[] = {
        {&isR9D01Command, &runR9D01Command, &r9D01HelpAppendix},
        {&isR9D02Command, &runR9D02Command, &r9D02HelpAppendix},
        {&isR9D03Command, &runR9D03Command, &r9D03HelpAppendix},
        {&isR9D04Command, &runR9D04Command, &r9D04HelpAppendix},
        {&isR9D05Command, &runR9D05Command, &r9D05HelpAppendix},
        {&isR9D06Command, &runR9D06Command, &r9D06HelpAppendix},
        {&isR9D07Command, &runR9D07Command, &r9D07HelpAppendix},
        {&isR9D08Command, &runR9D08Command, &r9D08HelpAppendix},
        {&isR9D09Command, &runR9D09Command, &r9D09HelpAppendix},
        {&isR9D10Command, &runR9D10Command, &r9D10HelpAppendix},
        {&isR9D11Command, &runR9D11Command, &r9D11HelpAppendix},
        {&isR9D12Command, &runR9D12Command, &r9D12HelpAppendix},
        {&isR9D13Command, &runR9D13Command, &r9D13HelpAppendix}
    };
    countOut = sizeof(kDomains) / sizeof(kDomains[0]);
    return kDomains;
}

const R9DomainRoute *findR9DomainRoute(const std::string &name) {
    std::size_t count = 0u;
    const R9DomainRoute *routes = r9DomainRoutes(count);
    for (std::size_t i = 0u; i < count; ++i) {
        if (routes[i].matches(name)) return &routes[i];
    }
    return nullptr;
}

std::string buildR8R9HelpAppendix() {
    std::string text =
        "\nR8/R9 registry and parity commands:\n"
        "  r8-actions [--board NAME] [--editable-only|--readonly-only] [--json]\n"
        "                                   List registered R8 offline capture actions (no hardware access)\n"
        "  r9-parity [--domain D01..D13] [--feature-id ID] [--command NAME] [--safety LEVEL] [--json]\n"
        "                                   List R9 GUI/CLI 1:1 parity catalog (no hardware access)\n";
    std::size_t count = 0u;
    const R9DomainRoute *routes = r9DomainRoutes(count);
    for (std::size_t i = 0u; i < count; ++i) {
        const char *chunk = routes[i].help();
        if (chunk && chunk[0] != '\0') {
            if (!text.empty() && text.back() != '\n' && chunk[0] != '\n') {
                text.push_back('\n');
            }
            text += chunk;
        }
    }
    return text;
}

} // namespace

bool isR8Command(const std::string &name) {
    return name == "r8-actions" ||
           name == "r9-parity" ||
           findR9DomainRoute(name) != nullptr;
}

int runR8Command(const std::vector<std::string> &args, std::ostream &out) {
    return runR8Command(args, out, BackendFactory());
}

int runR8Command(const std::vector<std::string> &args,
                 std::ostream &out,
                 const BackendFactory &factory) {
    if (args.empty()) {
        return r9EmitEnvelope(out, std::string(), 2, -EINVAL, "Unknown R8/R9 command", {});
    }
    if (args[0] == "r8-actions") {
        return runR8Actions(args, out);
    }
    if (args[0] == "r9-parity") {
        return runR9Parity(args, out);
    }
    if (const R9DomainRoute *route = findR9DomainRoute(args[0])) {
        if (isSingleHelpInvocation(args)) {
            return emitHelpText(out, route->help());
        }
        return route->run(args, out, factory);
    }
    return r9EmitEnvelope(out, args[0], 2, -EINVAL, "Unknown R8/R9 command", {});
}

const char *r8HelpAppendix() {
    static const std::string kAppendix = buildR8R9HelpAppendix();
    return kAppendix.c_str();
}

} } // namespace octool::cli
