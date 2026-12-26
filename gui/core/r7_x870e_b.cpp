// SPDX-License-Identifier: GPL-2.0-only
#include "r7_x870e_b.h"
#include "amd_pm.h"
#include <utility>

namespace octool { namespace core {
const char GranitePmPolicyPublicationGroup[] = "granite_policy_publication";

namespace {
enum class Publication { Direct, Mean, Maximum };
struct PublicWord {
    unsigned index, source;
    Publication publication;
    const char *name, *unit, *note;
};

// SMU 98.84.0: 0x2cc68 samples the subrecords and peaks. The 301-entry
// pointer copy at 0x2d13a interleaves direct values with formatted samples.
// legacy_quirk granite_pm_policy_direct_word_can_postdate_companion_samples
const char scaledLimit[] = "The firmware multiplies the selected PPT limit by its common coefficient. The publication copies the current consumer record. A policy update can follow the last sample of its adjacent subrecord.";
const char directLimit[] = "The publication copies the current policy record. A policy update can follow the last sample of its adjacent subrecord.";
const char meanSubrecord[] = "The firmware averages samples of the consumer subrecord at record + 12. The checked consumer takes the lesser of its previous subrecord value and its input. A later update to the direct policy word can follow this sampling window.";
const char unknownPeak[] = "The firmware tracks this source's maximum over the sampling window, starting from zero. Its physical source and unit are unverified.";
const PublicWord words[] = {
    {2, 0x9e58, Publication::Direct, "PPT scaled consumer limit", "unverified", scaledLimit},
    {3, 0x9e64, Publication::Mean, "PPT consumer subrecord (sample mean)", "unverified", meanSubrecord},
    {4, 0x9e98, Publication::Direct, "Slow PPT scaled consumer limit", "unverified", scaledLimit},
    {5, 0x9ea4, Publication::Mean, "Slow PPT consumer subrecord (sample mean)", "unverified", meanSubrecord},
    {6, 0x9ed8, Publication::Direct, "Slow PPT APU-only scaled consumer limit", "unverified", scaledLimit},
    {7, 0x9ee4, Publication::Mean, "Slow PPT APU-only consumer subrecord (sample mean)", "unverified", meanSubrecord},
    {8, 0x9f20, Publication::Direct, "TDC stored policy limit", "unverified", directLimit},
    {9, 0x9f2c, Publication::Mean, "TDC consumer subrecord (sample mean)", "unverified", meanSubrecord},
    {10, 0x9f84, Publication::Direct, "TjMax stored policy limit", "unverified", directLimit},
    {11, 0x9f90, Publication::Mean, "TjMax consumer subrecord (sample mean)", "unverified", meanSubrecord},
    {63, 0xa13c, Publication::Direct, "EDC stored policy limit", "unverified",
     "The publication copies the current EDC policy record. Adjacent word 64 samples a separate current source."},
    {64, 0xa628, Publication::Maximum, "SVI channel 0 current (sample maximum)", "A",
     "The firmware tracks a maximum from zero using the same converted channel 0 current that supplies mean word 50. The physical rail and freshness are unverified."},
    {270, 0xa3b4, Publication::Maximum, "SMU 0xa3b4 sample maximum", "unverified", unknownPeak},
    {271, 0x8c34, Publication::Maximum, "Shared voltage request mirror (sample maximum)", "V",
     "The firmware tracks a maximum from zero using the same software voltage request that supplies mean word 19. The request gives no independent voltage readback."},
    {272, 0xaedc, Publication::Maximum, "SMU 0xaedc sample maximum", "unverified", unknownPeak}
};
}

void appendGranitePmPolicyPublications(AmdPmSnapshot &snapshot) {
    const auto size = amdPmTableSize(snapshot.version);
    if (!isGranitePm(snapshot.version) || snapshot.options.hasBclk || snapshot.raw.size() != size ||
        snapshot.graniteRaw.size() != size / 4) return;

    for (const auto &word : words) {
        AmdPmField field = snapshot.graniteRaw[word.index];
        field.name = word.name;
        field.unit = word.unit;
        field.group = GranitePmPolicyPublicationGroup;
        field.producerEvidence = "granite-smu-98.84.0-replay";
        field.producerKind = word.publication == Publication::Direct ? "direct" :
                             word.publication == Publication::Mean ? "sample_mean" : "sample_maximum";
        field.producerNote = word.note;
        field.producerSourceAddress = word.source;
        if (field.unit != "unverified") field.unitEvidence = "granite-smu-98.84.0-static";
        snapshot.fields.push_back(std::move(field));
    }
}

std::string granitePmPolicyPublicationMetadataJson(const AmdPmField &field) {
    if (field.group != GranitePmPolicyPublicationGroup) return {};
    std::string json = ",\"same_boot_verified\":false,\"mp5_commit_verified\":false,"
        "\"acquisition_status_verified\":false,\"physical_rail_verified\":false,\"runtime_write_enabled\":false";
    const unsigned index = field.offset / 4;
    if (index >= 2 && index <= 11)
        json += ",\"legacy_quirk\":\"granite_pm_policy_direct_word_can_postdate_companion_samples\"";
    if (index == 64) json += ",\"firmware_channel\":0,\"mean_word\":50";
    if (index == 271) json += ",\"software_request_mirror\":true,\"measurement\":false,\"mean_word\":19";
    return json;
}

const char *granitePmPolicyPublicationStatus(const AmdPmField &field) {
    if (field.group != GranitePmPolicyPublicationGroup) return "";
    if (field.producerKind == "direct") return "Direct firmware policy";
    if (field.producerKind == "sample_mean") return "Consumer subrecord sample mean";
    if (field.producerKind == "sample_maximum") return "Sample maximum from zero";
    return "";
}
} }
