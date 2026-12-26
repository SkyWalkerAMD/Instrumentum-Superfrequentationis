// SPDX-License-Identifier: GPL-2.0-only
#include "r4_x870e_b.h"
#include "amd_granite_guid_hob.h"
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
const std::array<std::uint8_t, 16> apobDescriptorGuid{{
    0xf3, 0x74, 0xb1, 0x30, 0x12, 0x77, 0xca, 0x4c,
    0xbd, 0x13, 0xd0, 0xb8, 0xa8, 0x80, 0x19, 0x97
}};

std::uint32_t le32(const std::vector<std::uint8_t> &bytes, std::size_t at) {
    return std::uint32_t(bytes[at]) | (std::uint32_t(bytes[at + 1]) << 8) |
        (std::uint32_t(bytes[at + 2]) << 16) | (std::uint32_t(bytes[at + 3]) << 24);
}
}

const char *AmdGraniteApobDescriptorPrefix::providerSupportGate() const {
    if (!hasSupport()) return "not_observed";
    if (!support) return "disabled";
    return hasPointer() ? "pointer_available" : "pointer_missing";
}

AmdGraniteApobPair compareAmdGraniteApobDescriptor(const std::vector<std::uint8_t> &hobList,
                                                   const std::vector<std::uint8_t> &apobContainer,
                                                   const std::uint32_t *instance) {
    AmdGraniteApobPair pair;
    pair.capturedBytes = apobContainer.size();
    const auto fail = [&](int error, const char *detail) {
        pair.error = pair.topology.error = error;
        pair.detail = pair.topology.detail = detail;
        return pair;
    };

    const auto hob = findGraniteGuidHob(hobList, apobDescriptorGuid);
    if (hob.error == -EFBIG) return fail(hob.error, "The HOB list exceeds the 1 MiB import limit.");
    if (hob.error == -ENOENT) return fail(hob.error, "No APOB descriptor before the end HOB.");
    if (!hob.capturedLength)
        return fail(-EINVAL, "Incomplete HOB list or truncated first matching APOB descriptor.");

    AmdGraniteApobDescriptorPrefix descriptor;
    descriptor.offset = hob.offset;
    descriptor.hobLength = hob.length;
    descriptor.capturedBytes = hob.capturedLength;
    if (descriptor.hasSupport()) descriptor.support = hobList[hob.offset + 24];
    if (descriptor.hasDeclaredBytes()) descriptor.declaredBytes = le32(hobList, hob.offset + 28);
    if (descriptor.hasPointer()) descriptor.pointer = le32(hobList, hob.offset + 32) |
        (std::uint64_t(le32(hobList, hob.offset + 36)) << 32);
    if (hob.error || hob.length < 40) {
        // DXE A 0x2c11/0x2c1a and B 0x2b81/0x2b8a read support first;
        // only a nonzero support byte leads to a single 64-bit pointer read.
        pair.descriptorPrefix = descriptor;
        return fail(-EINVAL, "Incomplete HOB list or truncated first matching APOB descriptor.");
    }
    pair.descriptorFound = true;
    pair.descriptorOffset = hob.offset;
    pair.support = descriptor.support;
    pair.declaredBytes = descriptor.declaredBytes;
    pair.pointer = descriptor.pointer;
    // Both DXE providers return EFI_NOT_FOUND for support byte zero.
    if (!pair.support) return fail(-ENOENT, "The first APOB descriptor has a zero support byte.");
    if (!pair.pointer) return fail(-EINVAL, "The descriptor contains a null APOB pointer.");
    if (apobContainer.size() > GraniteHobListMaxBytes)
        return fail(-EFBIG, "The APOB container exceeds the 1 MiB import limit.");
    if (apobContainer.size() < 4 || le32(apobContainer, 0) != 0x424f5041)
        return fail(-EINVAL, "The supplied file requires an APOB container signature.");

    // legacy_quirk: x870e_apob_descriptor_size_ignored. Providers A/B bound
    // selection with the container's own length, independently of descriptor +4.
    pair.topology = decodeAmdApobTopology(apobContainer, instance);
    pair.error = pair.topology.error;
    pair.detail = pair.error ? pair.topology.detail : "Compared the descriptor with the supplied APOB container.";
    return pair;
}

std::string amdGraniteApobPairJson(const AmdGraniteApobPair &pair) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "{\"error\":" << pair.error << ",\"descriptor_found\":" << (pair.descriptorFound ? "true" : "false")
        << ",\"captured_bytes\":" << pair.capturedBytes
        << ",\"same_boot_verified\":false,\"pointer_dereferenced\":false";
    if (pair.descriptorFound) {
        out << ",\"descriptor_offset\":" << pair.descriptorOffset
            << ",\"support_byte\":" << unsigned(pair.support) << ",\"declared_bytes\":" << pair.declaredBytes
            << ",\"size_matches\":" << (pair.declaredBytes == pair.capturedBytes ? "true" : "false")
            << ",\"pointer\":\"0x" << std::hex << std::setw(16) << std::setfill('0') << pair.pointer << '"';
    } else if (pair.descriptorPrefix.capturedBytes) {
        const auto &prefix = pair.descriptorPrefix;
        out << ",\"descriptor_prefix\":{\"offset\":" << prefix.offset
            << ",\"hob_length\":" << prefix.hobLength << ",\"captured_bytes\":" << prefix.capturedBytes
            << ",\"guid\":\"30b174f3-7712-4cca-bd13-d0b8a8801997\""
            << ",\"support_byte\":" << (prefix.hasSupport() ? std::to_string(prefix.support) : "null")
            << ",\"declared_bytes\":" << (prefix.hasDeclaredBytes() ? std::to_string(prefix.declaredBytes) : "null")
            << ",\"pointer\":";
        if (prefix.hasPointer())
            out << "\"0x" << std::hex << std::setw(16) << std::setfill('0') << prefix.pointer << '"';
        else out << "null";
        out << ",\"provider_support_gate\":\"" << prefix.providerSupportGate() << "\"}";
    }
    out << '}';
    return out.str();
}
} }
