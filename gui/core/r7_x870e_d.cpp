// SPDX-License-Identifier: GPL-2.0-only
#include "r7_x870e_d.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {

// GUIDs as stored in the two PEI producer HOBs (IA32 TE RVAs 0x7e8 and 0x1257).
const std::array<std::uint8_t, 16> coreGuid{{
    0xda, 0xa7, 0xdf, 0x0c, 0x0b, 0x0d, 0xf0, 0x41, 0xb9, 0x8b, 0x0f, 0x63, 0x59, 0xc0, 0x85, 0x7f
}};
const std::array<std::uint8_t, 16> descriptorGuid{{
    0xf3, 0x74, 0xb1, 0x30, 0x12, 0x77, 0xca, 0x4c, 0xbd, 0x13, 0xd0, 0xb8, 0xa8, 0x80, 0x19, 0x97
}};

unsigned le16(const std::uint8_t *p) {
    return unsigned(p[0]) | (unsigned(p[1]) << 8);
}

std::uint32_t le32(const std::uint8_t *p) {
    return le16(p) | (std::uint32_t(le16(p + 2)) << 16);
}

GraniteHobLookups failure(std::size_t size, int error, const char *detail) {
    GraniteHobLookups result;
    result.capturedBytes = size;
    result.error = error;
    result.detail = detail;
    return result;
}

// The two consumers stop independently. Only the selected records supply payload data.
const char *compareGuids(const std::uint8_t *record, std::size_t at, std::size_t length,
                         GraniteHobLookups &out) {
    if (!out.coreStatus.valid) {
        out.coreGuidOffsets.push_back(at);
        if (std::equal(coreGuid.begin(), coreGuid.end(), record + 8)) {
            if (length != 528) return "The first core-status HOB must be 528 bytes.";
            out.coreStatus = decodeAmdGraniteCoreStatus({record, record + length});
            if (!out.coreStatus.valid) return "The first core-status HOB has an inconsistent target layout.";
            out.coreOffset = at;
        }
    }
    if (!out.descriptor.capturedBytes) {
        out.descriptorGuidOffsets.push_back(at);
        if (std::equal(descriptorGuid.begin(), descriptorGuid.end(), record + 8)) {
            if (length < 40) return "The first APOB descriptor HOB is shorter than its recorded fields.";
            auto &descriptor = out.descriptor;
            descriptor.offset = at;
            descriptor.hobLength = descriptor.capturedBytes = length;
            descriptor.support = record[24];
            // DXE A 0x2c11/0x2c1a and B 0x2b81/0x2b8a gate the address load
            // on support. The size at +28 and recorded address are file metadata.
            descriptor.declaredBytes = le32(record + 28);
            descriptor.pointer = le32(record + 32) | (std::uint64_t(le32(record + 36)) << 32);
        }
    }
    return nullptr;
}

std::string address(std::uint64_t value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "0x" << std::hex << value;
    return out.str();
}

template<class Numbers>
void writeNumbers(std::ostream &out, const Numbers &numbers, bool abbreviate = false) {
    const auto count = abbreviate ? std::min<std::size_t>(8, numbers.size()) : numbers.size();
    out << '[';
    for (std::size_t i = 0; i < count; ++i) {
        if (i) out << ',';
        out << numbers[i];
    }
    if (count < numbers.size()) out << ", ... (" << numbers.size() << " total)";
    out << ']';
}

void writeTargetRows(std::ostream &out, const AmdGraniteCoreStatus &status) {
    if (!status.valid) {
        out << "null";
        return;
    }
    out << '[';
    for (const auto &target : status.targets) {
        if (target.index != 0) out << ',';
        if (target.present) writeNumbers(out, target.states);
        else out << "null"; // PEI leaves the cells of an absent target untouched.
    }
    out << ']';
}

} // namespace

GraniteHobLookups inspectGraniteHobLookups(const std::vector<std::uint8_t> &list) {
    if (list.size() > GraniteHobListMaxBytes)
        return failure(list.size(), -EFBIG, "The HOB list exceeds the 1 MiB import limit.");
    if (list.size() < 56 || le16(list.data()) != 1 || le16(list.data() + 2) != 56)
        return failure(list.size(), -EINVAL, "A complete HOB list must start with a 56-byte handoff table.");

    GraniteHobLookups result;
    result.capturedBytes = list.size();
    std::size_t at = 0;
    while (list.size() - at >= 8) {
        const auto *record = list.data() + at;
        const unsigned type = le16(record), length = le16(record + 2);
        if (length < 8 || length % 8 || length > list.size() - at || le32(record + 4))
            return failure(list.size(), -EINVAL, "Invalid HOB header, alignment or declared record length.");
        if (type == 0xffff) {
            if (length != 8 || list.size() - at != 8)
                return failure(list.size(), -EINVAL, "The 8-byte end HOB must be the final record.");
            result.endOffset = at;
            return result;
        }
        if (type == 4) {
            if (length < 24) return failure(list.size(), -EINVAL, "A GUID HOB requires a complete GUID.");
            const auto *error = compareGuids(record, at, length, result);
            if (error) return failure(list.size(), -EINVAL, error);
        }
        at += length;
    }
    return failure(list.size(), -EINVAL, "The complete list is missing its final end HOB.");
}

std::string graniteHobLookupsJson(const GraniteHobLookups &r) {
    if (r.error) return "null";
    std::ostringstream out;
    out.imbue(std::locale::classic());
    const bool core = r.coreStatus.valid;
    const auto &descriptor = r.descriptor;
    const bool found = descriptor.capturedBytes != 0;
    const auto pointer = found ? '"' + address(descriptor.pointer) + '"' : std::string("null");
    out << "{\"captured_bytes\":" << r.capturedBytes << ",\"end_offset\":" << r.endOffset
        << ",\"core_status\":{\"found\":" << (core ? "true" : "false")
        << ",\"record_offset\":" << (core ? std::to_string(r.coreOffset) : "null")
        << ",\"guid_comparisons\":";
    writeNumbers(out, r.coreGuidOffsets);
    out << ",\"presence_mask\":" << (core ? std::to_string(r.coreStatus.presenceMask) : "null")
        << ",\"target_local_states\":";
    writeTargetRows(out, r.coreStatus);
    out << "},\"apob_descriptor\":{\"found\":" << (found ? "true" : "false")
        << ",\"record_offset\":" << (found ? std::to_string(descriptor.offset) : "null")
        << ",\"guid_comparisons\":";
    writeNumbers(out, r.descriptorGuidOffsets);
    out << ",\"support_byte\":" << (found ? std::to_string(descriptor.support) : "null")
        << ",\"declared_bytes\":" << (found ? std::to_string(descriptor.declaredBytes) : "null")
        << ",\"recorded_address\":" << pointer << ",\"loaded_address\":" << (descriptor.support ? pointer : "null")
        << "},\"same_boot_verified\":false,\"mp5_commit_verified\":false,\"physical_core_binding_verified\":false"
        << ",\"installed_dxe_provider_verified\":false,\"pointer_dereferenced\":false,\"hardware_accessed\":false}";
    return out.str();
}

std::string graniteHobLookupsSummary(const GraniteHobLookups &r) {
    if (r.error) return r.detail;
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "Core-status GUID comparison offsets ";
    writeNumbers(out, r.coreGuidOffsets, true);
    if (r.coreStatus.valid) out << ". First match at byte " << r.coreOffset << ", target mask " << r.coreStatus.presenceMask;
    else out << ". No core-status match";
    out << ".\nAPOB descriptor GUID comparison offsets ";
    writeNumbers(out, r.descriptorGuidOffsets, true);
    const auto &d = r.descriptor;
    if (d.capturedBytes) {
        out << ". First match at byte " << d.offset << ", support byte " << unsigned(d.support)
            << ", declared size " << d.declaredBytes << " bytes, recorded address " << address(d.pointer);
        out << (d.support ? ". DXE loads the recorded address" : ". The zero support byte skips the DXE address load");
    } else out << ". No APOB descriptor match";
    out << ".\nSame-boot pairing, MP5 commit and physical core identities remain unverified.";
    return out.str();
}

} }
