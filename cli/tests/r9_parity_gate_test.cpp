// SPDX-License-Identifier: GPL-2.0-only
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

#include "commands.h"
#include "r8_commands.h"
#include "core/r9_parity_catalog.h"

#include <cerrno>
#include <cstring>
#include <iostream>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

using octool::cli::BackendFactory;
using octool::cli::isR8Command;
using octool::cli::r8HelpAppendix;
using octool::cli::runR8Command;
using octool::core::HardwareBackend;
using octool::core::R9ParityEntry;
using octool::core::R9WriteSafety;
using octool::core::findR9ParityByCliCommand;
using octool::core::findR9ParityByFeatureId;
using octool::core::findR9ParityByGuiObject;
using octool::core::listR9ParityByDomain;
using octool::core::listR9ParityEntries;

void testCatalogIntegrity() {
    const std::vector<R9ParityEntry> &entries = listR9ParityEntries();
    assert(entries.size() == 27u);

    std::set<std::string> domains;
    std::set<std::string> featureIds;
    std::set<std::string> cliCommands;
    std::set<std::string> guiObjects;

    for (std::size_t i = 0u; i < entries.size(); ++i) {
        const R9ParityEntry &e = entries[i];
        assert(!e.featureId.empty());
        assert(!e.domain.empty());
        assert(!e.title.empty());
        assert(!e.guiTabGroup.empty());
        assert(!e.guiObjectName.empty());
        assert(!e.cliCommand.empty());
        assert(!e.cliSubcommands.empty());

        assert(featureIds.insert(e.featureId).second);
        assert(cliCommands.insert(e.cliCommand).second);
        assert(guiObjects.insert(e.guiObjectName).second);
        domains.insert(e.domain);

        assert(findR9ParityByFeatureId(e.featureId) == &e);
        assert(findR9ParityByCliCommand(e.cliCommand) == &e);
        assert(findR9ParityByGuiObject(e.guiObjectName) == &e);
    }

    assert(domains.size() == 13u);
    const char *const expectedDomains[13] = {
        "D01", "D02", "D03", "D04", "D05", "D06", "D07",
        "D08", "D09", "D10", "D11", "D12", "D13"
    };
    for (int i = 0; i < 13; ++i) {
        assert(domains.count(expectedDomains[i]) == 1u);
        assert(!listR9ParityByDomain(expectedDomains[i]).empty());
    }

    // H01 Flash EC entry invariant
    const R9ParityEntry *flashEc = findR9ParityByCliCommand("r9-flashec");
    assert(flashEc != nullptr);
    assert(flashEc->domain == "D05");
    assert(!flashEc->supportsLive);
    assert(flashEc->supportsOffline);
    assert(flashEc->safety == R9WriteSafety::HardBlocked);
}

void testAll27CommandsWiredAndZeroFactoryHelp() {
    unsigned factoryCalls = 0u;
    const BackendFactory countingFactory = [&factoryCalls]() -> std::unique_ptr<HardwareBackend> {
        ++factoryCalls;
        return std::unique_ptr<HardwareBackend>();
    };

    const char *appendixCstr = r8HelpAppendix();
    assert(appendixCstr != nullptr);
    const std::string appendix(appendixCstr);
    assert(appendix.find("r8-actions") != std::string::npos);
    assert(appendix.find("r9-parity") != std::string::npos);

    assert(isR8Command("r8-actions"));
    assert(isR8Command("r9-parity"));
    assert(!isR8Command("nonexistent-r9-cmd"));

    // Verify r8-actions and r9-parity execute offline with 0 factory calls
    {
        std::ostringstream out;
        const int rc = runR8Command({"r8-actions", "--json"}, out, countingFactory);
        assert(rc == 0);
        assert(out.str().find("\"ok\":true") != std::string::npos);
        assert(out.str().find("\"hardware_accessed\":false") != std::string::npos);
    }
    {
        std::ostringstream out;
        const int rc = runR8Command({"r9-parity", "--json"}, out, countingFactory);
        assert(rc == 0);
        assert(out.str().find("\"total_entries\":27") != std::string::npos);
        assert(out.str().find("\"matched_entries\":27") != std::string::npos);
        assert(out.str().find("\"hardware_accessed\":false") != std::string::npos);
    }
    {
        std::ostringstream out;
        assert(runR8Command({"r8-actions", "--help"}, out, countingFactory) == 0);
        assert(out.str().find("r8-actions") != std::string::npos);
    }
    {
        std::ostringstream out;
        assert(runR8Command({"r9-parity", "--help"}, out, countingFactory) == 0);
        assert(out.str().find("r9-parity") != std::string::npos);
    }

    const std::vector<R9ParityEntry> &entries = listR9ParityEntries();
    for (std::size_t i = 0u; i < entries.size(); ++i) {
        const std::string &cmd = entries[i].cliCommand;
        assert(isR8Command(cmd));
        assert(appendix.find(cmd) != std::string::npos);

        std::ostringstream out;
        const int rc = runR8Command({cmd, "--help"}, out, countingFactory);
        assert(rc == 0);
        assert(!out.str().empty());
        assert(out.str().find(cmd) != std::string::npos);
    }
    assert(factoryCalls == 0u);
}

void testH01FlashEcHardBlockZeroFactoryCalls() {
    unsigned factoryCalls = 0u;
    const BackendFactory countingFactory = [&factoryCalls]() -> std::unique_ptr<HardwareBackend> {
        ++factoryCalls;
        return std::unique_ptr<HardwareBackend>();
    };

    const std::string expectedEperm = "\"error\":" + std::to_string(-EPERM);
    const std::vector<std::vector<std::string> > blockedCases = {
        {"r9-flashec", "--apply"},
        {"r9-flashec", "flash"},
        {"r9-flashec", "write"},
        {"r9-flashec", "program"},
        {"r9-flashec", "status", "--apply"},
        {"r9-flashec", "--apply", "--help"}
    };

    for (std::size_t i = 0u; i < blockedCases.size(); ++i) {
        std::ostringstream out;
        const int rc = runR8Command(blockedCases[i], out, countingFactory);
        assert(rc == 3);
        assert(out.str().find("\"ok\":false") != std::string::npos);
        assert(out.str().find(expectedEperm) != std::string::npos);
        assert(out.str().find("\"hard_blocked\":true") != std::string::npos);
    }
    assert(factoryCalls == 0u);
}

#ifdef __linux__
void testTopLevelCliHelpIncludesR9Appendix() {
    unsigned factoryCalls = 0u;
    const BackendFactory countingFactory = [&factoryCalls]() -> std::unique_ptr<HardwareBackend> {
        ++factoryCalls;
        return std::unique_ptr<HardwareBackend>();
    };

    std::ostringstream out;
    const int rc = octool::cli::run({"--help"}, out, countingFactory);
    assert(rc == 0);
    assert(factoryCalls == 0u);
    const std::string help = out.str();
    assert(help.find("r8-actions") != std::string::npos);
    assert(help.find("r9-parity") != std::string::npos);
    const std::vector<R9ParityEntry> &entries = listR9ParityEntries();
    for (std::size_t i = 0u; i < entries.size(); ++i) {
        assert(help.find(entries[i].cliCommand) != std::string::npos);
    }
}
#endif

} // namespace

int main() {
    testCatalogIntegrity();
    testAll27CommandsWiredAndZeroFactoryHelp();
    testH01FlashEcHardBlockZeroFactoryCalls();
#ifdef __linux__
    testTopLevelCliHelpIncludesR9Appendix();
#endif
    std::cout << "r9_parity_gate_test: PASS (13 domains, 27 commands, H01 hard-block, 0 factory calls)\n";
    return 0;
}
