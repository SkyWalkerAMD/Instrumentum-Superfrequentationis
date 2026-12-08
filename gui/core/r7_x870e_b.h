// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <string>

namespace octool { namespace core {
struct AmdPmField;
struct AmdPmSnapshot;

extern const char GranitePmPolicyPublicationGroup[];
// Called after the exact-version Granite decoder has populated graniteRaw.
// The named fields use the same stored bits, binary32 values and per-word errors.
void appendGranitePmPolicyPublications(AmdPmSnapshot &snapshot);
std::string granitePmPolicyPublicationMetadataJson(const AmdPmField &field);
const char *granitePmPolicyPublicationStatus(const AmdPmField &field);
} }
