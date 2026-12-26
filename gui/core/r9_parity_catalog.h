// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <string>
#include <vector>

namespace octool { namespace core {

enum class R9WriteSafety {
    ReadOnly,
    ExplicitApplyConfirm,
    HardBlocked
};

struct R9ParityEntry {
    std::string featureId;
    std::string domain;
    std::string title;
    std::string guiTabGroup;
    std::string guiObjectName;
    std::string cliCommand;
    std::vector<std::string> cliSubcommands;
    bool supportsLive = true;
    bool supportsOffline = true;
    R9WriteSafety safety = R9WriteSafety::ReadOnly;
};

const char *r9WriteSafetyName(R9WriteSafety safety);

// Authoritative GUI <-> CLI 1:1 parity catalog covering all 13 R9 domains
// (D01..D13: every R8.3 panel and every R8.4 S01..S10 domain).
const std::vector<R9ParityEntry> &listR9ParityEntries();

const R9ParityEntry *findR9ParityByFeatureId(const std::string &featureId);
const R9ParityEntry *findR9ParityByCliCommand(const std::string &cliCommand);
const R9ParityEntry *findR9ParityByGuiObject(const std::string &guiObjectName);
std::vector<const R9ParityEntry *> listR9ParityByDomain(const std::string &domain);

} } // namespace octool::core
