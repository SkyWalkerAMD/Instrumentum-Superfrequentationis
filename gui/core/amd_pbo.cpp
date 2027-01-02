// SPDX-License-Identifier: GPL-2.0-only
#include "amd_pbo.h"
#include "amd_rsmu.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace octool { namespace core {
namespace {
std::uint32_t littleWord(const std::vector<std::uint8_t> &bytes, std::size_t at) {
    return std::uint32_t(bytes[at]) | (std::uint32_t(bytes[at + 1]) << 8) |
        (std::uint32_t(bytes[at + 2]) << 16) | (std::uint32_t(bytes[at + 3]) << 24);
}
int checkTarget(HardwareSession &s, const SmuTarget &target) {
    if (target.profile != SmuProfile::Shimada || target.bus || target.device || target.function) return -ENOTSUP;
    const int error = s.checkpoint(); if (error) return error;
    const auto probe = probeSmu(s, target);
    if (probe.error) return probe.error;
    return probe.identity.model == 0x08 ? 0 : -ENOTSUP;
}
int checkFmaxTarget(HardwareSession &s, const SmuTarget &t) {
    if (t.profile != SmuProfile::GraniteRidge) return checkTarget(s,t);
    if (t.bus || t.device || t.function) return -ENOTSUP;
    if (const int error = s.checkpoint()) return error;
    const auto cpu = identifyCpu(s,t.cpu);
    if (cpu.error) return cpu.error;
    if (!cpu.amd || cpu.family != 0x1a || cpu.model != 0x44) return -ENOTSUP;
    const auto features = s.cpuid(t.cpu,1);
    if (features.error) return features.error;
    if (features.words[2] & 0x80000000u) return -ENOTSUP;
    Request request; request.space = Space::Pci; request.width = 4;
    const auto pci = s.execute(request);
    if (pci.error) return pci.error;
    if (pci.value != 0x14d81022u) return -ENODEV;
    return s.checkpoint();
}
detail::AmdRsmuReply fmaxExchange(HardwareSession &s, const SmuTarget &t,
                                 unsigned command, unsigned argument = 0) {
    return t.profile == SmuProfile::GraniteRidge ? detail::exchangeGraniteFmax(s,command,argument) :
        detail::exchangeShimadaRsmu(s,command,argument,command != 0x70,true);
}
std::uint32_t fmaxVersion(const SmuTarget &t) {
    return t.profile == SmuProfile::GraniteRidge ? amdGraniteWriteSmuVersion : 0x00732e00u;
}
bool graniteVersionAllowed(std::uint32_t v, bool allowReadOnlyVersions) {
    return allowReadOnlyVersions ? isSupportedGraniteReadSmuVersion(v) : isSupportedGraniteWriteSmuVersion(v);
}
AmdPboCapabilities fmaxCapabilities(HardwareSession &s, const SmuTarget &t) {
    AmdPboCapabilities out;
    if ((out.error = checkFmaxTarget(s,t))) return out;
    const auto reply = fmaxExchange(s,t,0x6f);
    out.error = reply.error; out.response = reply.response;
    out.messageAttempted = reply.messageAttempted; out.raw = reply.raw; out.valid = reply.valid;
    return out;
}
std::uint32_t floatBits(unsigned multiplier) {
    const float value = float(multiplier); std::uint32_t raw = 0;
    std::memcpy(&raw, &value, sizeof(raw)); return raw;
}
}
const std::vector<std::uint32_t> &amdGraniteReadSmuVersions() {
    static const std::vector<std::uint32_t> versions = {0x00625400u, 0x00625700u};
    return versions;
}
bool isSupportedGraniteReadSmuVersion(std::uint32_t v) {
    // 98.84.0 (offline capsule baseline) and 98.87.0 (ProArt X870E BIOS 2604 live read-only).
    for (std::uint32_t supported : amdGraniteReadSmuVersions())
        if (v == supported) return true;
    return false;
}
bool isSupportedGraniteWriteSmuVersion(std::uint32_t v) {
    return v == amdGraniteWriteSmuVersion;
}
bool decodeAmdPboScalar(std::uint32_t raw, double &multiplier) {
    static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559, "Requires binary32");
    multiplier = 0;
    // Reject negative zero, negative values and all non-finite encodings before
    // floating-point arithmetic (including signaling NaN).
    if ((raw & 0x80000000u) || (raw & 0x7f800000u) == 0x7f800000u) return false;
    float value = 0; std::memcpy(&value, &raw, sizeof(raw));
    if (value > 10) return false;
    multiplier = value; return true;
}
const char *amdPboPhaseName(AmdPboPhase phase) {
    switch (phase) {
    case AmdPboPhase::Validate: return "validate";
    case AmdPboPhase::Compare: return "compare";
    case AmdPboPhase::Write: return "write";
    case AmdPboPhase::Verify: return "verify";
    case AmdPboPhase::Complete: return "complete";
    }
    return "invalid";
}
AmdPboScalar readShimadaPboScalar(HardwareSession &s, const SmuTarget &target) {
    AmdPboScalar out;
    if ((out.error = checkTarget(s, target))) return out;
    const auto reply = detail::exchangeShimadaRsmu(s, 0x6d, 0, true, true);
    out.error = reply.error; out.response = reply.response; out.messageAttempted = reply.messageAttempted;
    if (out.error) return out;
    out.raw = reply.raw; out.rawValid = true;
    if (!decodeAmdPboScalar(out.raw, out.multiplier)) { out.error = -ERANGE; return out; }
    out.valid = true; return out;
}
AmdPboScalarUpdate setShimadaPboScalar(HardwareSession &s, const SmuTarget &target,
                                     std::uint32_t expectedRaw, unsigned multiplier) {
    AmdPboScalarUpdate out; double previous = 0;
    if (multiplier < 1 || multiplier > 10 || !decodeAmdPboScalar(expectedRaw, previous)) {
        out.error = -ERANGE; return out;
    }
    out.argument = multiplier * 100;
    out.phase = AmdPboPhase::Compare;
    out.before = readShimadaPboScalar(s, target);
    if ((out.error = out.before.error)) return out;
    if (out.before.raw != expectedRaw) { out.error = -EAGAIN; return out; }
    const auto requested = floatBits(multiplier);
    if (out.before.raw == requested) {
        if ((out.error = s.checkpoint())) return out;
        out.after = out.before; out.verified = out.unchanged = true;
        out.phase = AmdPboPhase::Complete; return out;
    }
    // Revalidate identity immediately before mutating the shared setting.
    if ((out.error = checkTarget(s, target))) return out;
    out.phase = AmdPboPhase::Write;
    const auto sent = detail::exchangeShimadaRsmu(s, 0x5b, out.argument, false, true);
    out.writeAttempted = sent.messageAttempted; out.response = sent.response;
    out.accepted = sent.response == 1;
    if ((out.error = sent.error)) return out;
    out.phase = AmdPboPhase::Verify;
    out.after = readShimadaPboScalar(s, target);
    if ((out.error = out.after.error)) return out;
    if (out.after.raw != requested) { out.error = -EIO; return out; }
    if ((out.error = s.checkpoint())) return out;
    out.verified = true; out.phase = AmdPboPhase::Complete; return out;
}
AmdPboCapabilities readShimadaPboCapabilities(HardwareSession &s, const SmuTarget &target) {
    AmdPboCapabilities out;
    if ((out.error = checkTarget(s, target))) return out;
    const auto reply = detail::exchangeShimadaRsmu(s, 0x6f, 0, true, true);
    out.error = reply.error; out.response = reply.response; out.messageAttempted = reply.messageAttempted;
    if (out.error) return out;
    out.raw = reply.raw; out.valid = true; return out;
}
namespace {
AmdPboScalar readAmdPboScalarImpl(HardwareSession &s, const SmuTarget &target,
                                  bool allowReadOnlyVersions) {
    if (target.profile != SmuProfile::GraniteRidge) return readShimadaPboScalar(s,target);
    AmdPboScalar out;
    if ((out.error = checkFmaxTarget(s,target))) return out;
    const auto version = detail::exchangeGraniteScalar(s,2);
    out.firmwareResponse = version.response;
    if ((out.error = version.error)) return out;
    if ((out.error = checkFmaxTarget(s,target))) return out;
    out.firmwareVersion = version.raw; out.firmwareValid = true;
    if (!graniteVersionAllowed(version.raw,allowReadOnlyVersions)) { out.error = -ENOTSUP; return out; }
    out.capabilities = fmaxCapabilities(s,target);
    if ((out.error = out.capabilities.error)) return out;
    if ((out.error = checkFmaxTarget(s,target))) return out;
    const auto value = detail::exchangeGraniteScalar(s,0x6d);
    out.response = value.response; out.messageAttempted = value.messageAttempted;
    if ((out.error = value.error)) return out;
    const auto caps = fmaxCapabilities(s,target);
    if ((out.error = caps.error)) return out;
    if (caps.raw != out.capabilities.raw) { out.error = -EAGAIN; return out; }
    if ((out.error = checkFmaxTarget(s,target))) return out;
    const auto recheck = detail::exchangeGraniteScalar(s,2);
    if ((out.error = recheck.error)) return out;
    if (recheck.raw != version.raw) { out.error = -EAGAIN; return out; }
    if ((out.error = checkFmaxTarget(s,target))) return out;
    out.raw = value.raw; out.rawValid = true;
    if (!decodeAmdPboScalar(out.raw,out.multiplier)) { out.error = -ERANGE; return out; }
    out.valid = true; return out;
}
AmdPboCapabilities readAmdPboCapabilitiesImpl(HardwareSession &s, const SmuTarget &target,
                                              bool allowReadOnlyVersions) {
    if(target.profile != SmuProfile::GraniteRidge) return readShimadaPboCapabilities(s,target);
    AmdPboCapabilities out;
    if((out.error=checkFmaxTarget(s,target))) return out;
    const auto version=fmaxExchange(s,target,2);
    if((out.error=version.error)) return out;
    if((out.error=checkFmaxTarget(s,target))) return out;
    out.firmwareVersion=version.raw;out.firmwareValid=true;
    if(!graniteVersionAllowed(version.raw,allowReadOnlyVersions)) {out.error=-ENOTSUP;return out;}
    const auto caps=fmaxCapabilities(s,target);
    out.messageAttempted=caps.messageAttempted;out.response=caps.response;
    if((out.error=caps.error)) return out;
    if((out.error=checkFmaxTarget(s,target))) return out;
    const auto recheck=fmaxExchange(s,target,2);
    if((out.error=recheck.error)) return out;
    if(recheck.raw!=version.raw) {out.error=-EAGAIN;return out;}
    if((out.error=checkFmaxTarget(s,target))) return out;
    out.raw=caps.raw;out.valid=true;return out;
}
}
AmdPboScalar readAmdPboScalar(HardwareSession &s, const SmuTarget &target) {
    return readAmdPboScalarImpl(s,target,true);
}
AmdPboCapabilities readAmdPboCapabilities(HardwareSession &s, const SmuTarget &target) {
    return readAmdPboCapabilitiesImpl(s,target,true);
}
AmdPboScalarUpdate setAmdPboScalar(HardwareSession &s, const SmuTarget &target,
    std::uint32_t expectedCapabilities, std::uint32_t expectedRaw, unsigned multiplier) {
    if (target.profile != SmuProfile::GraniteRidge)
        return setShimadaPboScalar(s,target,expectedRaw,multiplier);
    AmdPboScalarUpdate out; double previous = 0;
    if (multiplier < 1 || multiplier > 10 || !decodeAmdPboScalar(expectedRaw,previous)) {
        out.error = -ERANGE; return out;
    }
    if (!amdPboFmaxAvailable(expectedCapabilities)) { out.error = -ENOTSUP; return out; }
    out.argument = multiplier * 100; out.phase = AmdPboPhase::Compare;
    out.before = readAmdPboScalarImpl(s,target,false);
    if ((out.error = out.before.error)) return out;
    if (out.before.capabilities.raw != expectedCapabilities || out.before.raw != expectedRaw) {
        out.error = -EAGAIN; return out;
    }
    const auto requested = floatBits(multiplier);
    if (out.before.raw == requested) {
        if ((out.error = s.checkpoint())) return out;
        out.after = out.before; out.verified = out.unchanged = true;
        out.phase = AmdPboPhase::Complete; return out;
    }
    if ((out.error = checkFmaxTarget(s,target))) return out;
    const auto version = detail::exchangeGraniteScalar(s,2);
    if ((out.error = version.error)) return out;
    if (version.raw != 0x00625400u) { out.error = -EAGAIN; return out; }
    const auto caps = fmaxCapabilities(s,target);
    if ((out.error = caps.error)) return out;
    if (caps.raw != expectedCapabilities) { out.error = -EAGAIN; return out; }
    if ((out.error = checkFmaxTarget(s,target))) return out;
    out.phase = AmdPboPhase::Write;
    const auto sent = detail::exchangeGraniteScalar(s,0x5b,out.argument);
    out.writeAttempted = sent.messageAttempted; out.response = sent.response;
    out.accepted = sent.response == 1;
    if ((out.error = sent.error)) return out;
    out.phase = AmdPboPhase::Verify;
    out.after = readAmdPboScalarImpl(s,target,false);
    if ((out.error = out.after.error)) return out;
    if (out.after.capabilities.raw != expectedCapabilities) { out.error = -EAGAIN; return out; }
    if (out.after.raw != requested) { out.error = -EIO; return out; }
    if ((out.error = s.checkpoint())) return out;
    out.verified = true; out.phase = AmdPboPhase::Complete; return out;
}
AmdPboQueryResult readShimadaPboQuery(HardwareSession &s, const SmuTarget &target,
                                     AmdPboQuery query, unsigned firmwareIndex) {
    AmdPboQueryResult out; out.query = query; out.firmwareIndex = firmwareIndex;
    if (query != AmdPboQuery::Ln2Mode && query != AmdPboQuery::CorePerformance) { out.error = -EINVAL; return out; }
    if (firmwareIndex > 127 || (query == AmdPboQuery::Ln2Mode && firmwareIndex)) { out.error = -ERANGE; return out; }
    out.command = query == AmdPboQuery::Ln2Mode ? 0xa6 : 0x5c;
    if ((out.error = checkTarget(s, target))) return out;
    const auto reply = detail::exchangeShimadaRsmu(s, out.command, firmwareIndex, true, true);
    out.response = reply.response; out.messageAttempted = reply.messageAttempted;
    if ((out.error = reply.error)) return out;
    if ((out.error = checkTarget(s, target))) return out;
    if ((out.error = s.checkpoint())) return out;
    out.raw = reply.raw; out.rawValid = true;
    if (query == AmdPboQuery::Ln2Mode && out.raw > 1) { out.error = -ERANGE; return out; }
    out.ln2Enabled = query == AmdPboQuery::Ln2Mode && out.raw == 1;
    out.valid = true; return out;
}
bool amdManualOcAvailable(std::uint32_t caps) { return (caps & 1u) != 0; }
bool amdManualOcEnabled(std::uint32_t caps) { return (caps & 0x10000u) != 0; }
bool amdPboFmaxAvailable(std::uint32_t caps) { return (caps & 4u) && !amdManualOcEnabled(caps); }
bool decodeAmdPowerAdjustment(std::uint32_t raw, int &counts) {
    counts = 0;
    if (raw <= 127) { counts = int(raw); return true; }
    if (raw >= 0xffffff80u) { counts = -int(~raw + 1u); return true; }
    return false;
}
AmdPowerAdjustment readShimadaPowerAdjustment(HardwareSession &s, const SmuTarget &target) {
    AmdPowerAdjustment out;
    if ((out.error = checkTarget(s, target))) return out;
    const auto version = detail::exchangeShimadaRsmu(s, 2, 0, true, true);
    out.firmwareResponse = version.response;
    if ((out.error = version.error)) return out;
    if ((out.error = checkTarget(s, target))) return out;
    out.firmwareVersion = version.raw; out.firmwareValid = true;
    if (version.raw != 0x00732e00u) { out.error = -ENOTSUP; return out; }
    out.capabilities = readShimadaPboCapabilities(s, target);
    if ((out.error = out.capabilities.error)) return out;
    if ((out.error = checkTarget(s, target))) return out;
    const auto reply = detail::exchangeShimadaRsmu(s, 0xa8, 0, true, true);
    out.response = reply.response; out.messageAttempted = reply.messageAttempted;
    if ((out.error = reply.error)) return out;
    if ((out.error = checkTarget(s, target))) return out;
    if ((out.error = s.checkpoint())) return out;
    out.raw = reply.raw; out.rawValid = true;
    if (!decodeAmdPowerAdjustment(out.raw, out.counts)) { out.error = -ERANGE; return out; }
    out.valid = true; return out;
}
AmdPowerAdjustmentUpdate setShimadaPowerAdjustment(HardwareSession &s, const SmuTarget &target,
    std::uint32_t expectedCapabilities, std::uint32_t expectedRaw, int counts) {
    AmdPowerAdjustmentUpdate out; out.requestedCounts = counts; int previous = 0;
    if (counts < -10 || counts > 5 || !decodeAmdPowerAdjustment(expectedRaw, previous)) {
        out.error = -ERANGE; return out;
    }
    if (!amdPboFmaxAvailable(expectedCapabilities)) { out.error = -ENOTSUP; return out; }
    out.argument = std::uint32_t(counts);
    out.phase = AmdPboPhase::Compare;
    out.before = readShimadaPowerAdjustment(s, target);
    if ((out.error = out.before.error)) return out;
    if (out.before.raw != expectedRaw || out.before.capabilities.raw != expectedCapabilities) {
        out.error = -EAGAIN; return out;
    }
    if (out.before.raw == out.argument) {
        if ((out.error = s.checkpoint())) return out;
        out.after = out.before; out.verified = out.unchanged = true;
        out.phase = AmdPboPhase::Complete; return out;
    }
    const auto caps = readShimadaPboCapabilities(s, target);
    if ((out.error = caps.error)) return out;
    if (caps.raw != expectedCapabilities) { out.error = -EAGAIN; return out; }
    if ((out.error = checkTarget(s, target))) return out;
    out.phase = AmdPboPhase::Write;
    const auto reply = detail::exchangeShimadaRsmu(s, 0xa7, out.argument, false, true);
    out.writeAttempted = reply.messageAttempted; out.response = reply.response;
    out.accepted = reply.response == 1;
    if ((out.error = reply.error)) return out;
    out.phase = AmdPboPhase::Verify;
    out.after = readShimadaPowerAdjustment(s, target);
    if ((out.error = out.after.error)) return out;
    if (out.after.capabilities.raw != expectedCapabilities) { out.error = -EAGAIN; return out; }
    if (out.after.raw != out.argument) { out.error = -EIO; return out; }
    if ((out.error = s.checkpoint())) return out;
    out.verified = true; out.phase = AmdPboPhase::Complete; return out;
}
namespace {
AmdPboFmax readAmdPboFmaxImpl(HardwareSession &s, const SmuTarget &target,
                              bool allowReadOnlyVersions) {
    AmdPboFmax out;
    if ((out.error = checkFmaxTarget(s, target))) return out;
    const auto version = fmaxExchange(s,target,2);
    out.firmwareResponse = version.response;
    if ((out.error = version.error)) return out;
    if ((out.error = checkFmaxTarget(s, target))) return out;
    out.firmwareVersion = version.raw; out.firmwareValid = true;
    const bool versionOk = target.profile == SmuProfile::GraniteRidge
        ? graniteVersionAllowed(version.raw,allowReadOnlyVersions)
        : version.raw == fmaxVersion(target);
    if (!versionOk) { out.error = -ENOTSUP; return out; }
    out.capabilities = fmaxCapabilities(s,target);
    if ((out.error = out.capabilities.error)) return out;
    if ((out.error = checkFmaxTarget(s, target))) return out;
    const auto reply = fmaxExchange(s,target,0x6e);
    out.response = reply.response; out.messageAttempted = reply.messageAttempted;
    if ((out.error = reply.error)) return out;
    if ((out.error = checkFmaxTarget(s, target))) return out;
    if (target.profile == SmuProfile::GraniteRidge) {
        const auto recheck = fmaxExchange(s,target,2);
        if ((out.error = recheck.error)) return out;
        if (recheck.raw != version.raw) { out.error = -EAGAIN; return out; }
        if ((out.error = checkFmaxTarget(s,target))) return out;
    }
    if ((out.error = s.checkpoint())) return out;
    out.raw = reply.raw; out.rawValid = true;
    // Preserve zero, but reject negative/saturated conversion words and values
    // outside the application's established 20-bit frequency encoding.
    if (out.raw > 0xfffffu) { out.error = -ERANGE; return out; }
    out.valid = true; return out;
}
}
AmdPboFmax readAmdPboFmax(HardwareSession &s, const SmuTarget &target) {
    return readAmdPboFmaxImpl(s, target, true);
}
AmdPboFmaxUpdate setAmdPboFmax(HardwareSession &s, const SmuTarget &target,
                                 std::uint32_t expectedCapabilities, unsigned mhz, unsigned expectedMHz) {
    AmdPboFmaxUpdate out; out.requestedMHz = mhz;
    if (!mhz || mhz > 0xfffffu || expectedMHz > 0xfffffu) { out.error = -ERANGE; return out; }
    if (!amdPboFmaxAvailable(expectedCapabilities)) { out.error = -ENOTSUP; return out; }
    out.phase = AmdPboPhase::Compare;
    out.previous = readAmdPboFmaxImpl(s, target, false);
    out.before = out.previous.capabilities;
    if ((out.error = out.previous.error)) return out;
    if (out.before.raw != expectedCapabilities || out.previous.raw != expectedMHz) { out.error = -EAGAIN; return out; }
    if (out.previous.raw == mhz) {
        if ((out.error = s.checkpoint())) return out;
        out.after = out.previous; out.verified = out.unchanged = true;
        out.phase = AmdPboPhase::Complete; return out;
    }
    if (target.profile == SmuProfile::GraniteRidge) {
        if ((out.error = checkFmaxTarget(s,target))) return out;
        const auto version = fmaxExchange(s,target,2);
        if ((out.error = version.error)) return out;
        if (version.raw != fmaxVersion(target)) { out.error = -EAGAIN; return out; }
    }
    const auto caps = fmaxCapabilities(s,target);
    if ((out.error = caps.error)) return out;
    if (caps.raw != expectedCapabilities) { out.error = -EAGAIN; return out; }
    if ((out.error = checkFmaxTarget(s, target))) return out;
    out.phase = AmdPboPhase::Write;
    const auto reply = fmaxExchange(s,target,0x70,mhz);
    out.writeAttempted = reply.messageAttempted; out.response = reply.response;
    out.accepted = reply.response == 1;
    if ((out.error = reply.error)) return out;
    out.phase = AmdPboPhase::Verify;
    out.after = readAmdPboFmaxImpl(s, target, false);
    if ((out.error = out.after.error)) return out;
    if (out.after.capabilities.raw != expectedCapabilities) { out.error = -EAGAIN; return out; }
    if (out.after.raw != mhz) { out.error = -EIO; return out; }
    if ((out.error = s.checkpoint())) return out;
    out.verified = true; out.phase = AmdPboPhase::Complete; return out;
}
AmdPboFmax readShimadaPboFmax(HardwareSession &s, const SmuTarget &target) {
    if (target.profile != SmuProfile::Shimada) { AmdPboFmax out; out.error = -ENOTSUP; return out; }
    return readAmdPboFmax(s,target);
}
AmdPboFmaxUpdate setShimadaPboFmax(HardwareSession &s, const SmuTarget &target,
    std::uint32_t capabilities, unsigned mhz, unsigned expectedMHz) {
    if (target.profile != SmuProfile::Shimada) { AmdPboFmaxUpdate out; out.error = -ENOTSUP; return out; }
    return setAmdPboFmax(s,target,capabilities,mhz,expectedMHz);
}
const char *amdPboLimitName(AmdPboLimit limit) {
    switch (limit) {
    case AmdPboLimit::Ppt: return "ppt";
    case AmdPboLimit::Tdc: return "tdc";
    case AmdPboLimit::Edc: return "edc";
    case AmdPboLimit::Temperature: return "temperature";
    }
    return "invalid";
}
const char *amdPboLimitUnit(AmdPboLimit limit) {
    switch (limit) {
    case AmdPboLimit::Ppt: return "W";
    case AmdPboLimit::Tdc: case AmdPboLimit::Edc: return "A";
    case AmdPboLimit::Temperature: return "C";
    }
    return "";
}
unsigned amdPboLimitMaximum(AmdPboLimit limit) {
    switch (limit) {
    case AmdPboLimit::Ppt: case AmdPboLimit::Tdc: case AmdPboLimit::Edc: return 2000;
    case AmdPboLimit::Temperature: return 100;
    }
    return 0;
}
int encodeAmdPboLimit(AmdPboLimit limit, unsigned value, std::uint32_t &command, std::uint32_t &argument) {
    command = argument = 0;
    if (!amdPboLimitMaximum(limit)) return -EINVAL;
    if (!value || value > amdPboLimitMaximum(limit)) return -ERANGE;
    switch (limit) {
    case AmdPboLimit::Ppt: command = 0x56; break;
    case AmdPboLimit::Tdc: command = 0x57; break;
    case AmdPboLimit::Edc: command = 0x58; break;
    case AmdPboLimit::Temperature: command = 0x59; break;
    }
    argument = limit == AmdPboLimit::Temperature ? value : value * 1000u;
    return 0;
}
bool amdPboLimitsAvailable(std::uint32_t caps) { return (caps & 2u) && !amdManualOcEnabled(caps); }
AmdPboLimitUpdate setShimadaPboLimit(HardwareSession &s, const SmuTarget &target,
                                    std::uint32_t expectedCapabilities, AmdPboLimit limit, unsigned value) {
    AmdPboLimitUpdate out; out.limit = limit; out.requested = value;
    if ((out.error = encodeAmdPboLimit(limit, value, out.command, out.argument))) return out;
    if (!amdPboLimitsAvailable(expectedCapabilities)) { out.error = -ENOTSUP; return out; }
    out.phase = AmdPboPhase::Compare;
    out.before = readShimadaPboCapabilities(s, target);
    if ((out.error = out.before.error)) return out;
    if (out.before.raw != expectedCapabilities) { out.error = -EAGAIN; return out; }
    if ((out.error = checkTarget(s, target))) return out;
    out.phase = AmdPboPhase::Write;
    const auto reply = detail::exchangeShimadaRsmu(s, out.command, out.argument, false, true);
    out.writeAttempted = reply.messageAttempted; out.response = reply.response;
    out.accepted = reply.response == 1;
    if ((out.error = reply.error)) return out;
    // Acknowledged only. Neither command completion nor a successful capability
    // comparison establishes the current setting or its effect on the package.
    out.phase = AmdPboPhase::Complete; return out;
}
AmdOcModeUpdate setShimadaOcMode(HardwareSession &s, const SmuTarget &target,
                                 std::uint32_t expectedCapabilities, bool enabled) {
    AmdOcModeUpdate out; out.requestedEnabled = enabled; out.command = enabled ? 0x5d : 0x5e;
    out.phase = AmdPboPhase::Compare;
    out.before = readShimadaPboCapabilities(s, target);
    if ((out.error = out.before.error)) return out;
    if (out.before.raw != expectedCapabilities) { out.error = -EAGAIN; return out; }
    if (amdManualOcEnabled(out.before.raw) == enabled) {
        if ((out.error = s.checkpoint())) return out;
        out.after = out.before; out.verified = out.unchanged = true;
        out.phase = AmdPboPhase::Complete; return out;
    }
    if (enabled && !amdManualOcAvailable(out.before.raw)) { out.error = -ENOTSUP; return out; }
    if ((out.error = checkTarget(s, target))) return out;
    out.phase = AmdPboPhase::Write;
    const auto reply = detail::exchangeShimadaRsmu(s, out.command, 0, false, true);
    out.writeAttempted = reply.messageAttempted; out.response = reply.response;
    out.accepted = reply.response == 1;
    if ((out.error = reply.error)) return out;
    out.phase = AmdPboPhase::Verify;
    out.after = readShimadaPboCapabilities(s, target);
    if ((out.error = out.after.error)) return out;
    // Other capability bits may legitimately change when switching OC mode.
    // Keep both complete words; verify only the requested mode bit.
    if (amdManualOcEnabled(out.after.raw) != enabled) { out.error = -EIO; return out; }
    if ((out.error = s.checkpoint())) return out;
    out.verified = true; out.phase = AmdPboPhase::Complete; return out;
}
AmdPboLimitUpdate setAmdPboLimit(HardwareSession &s,const SmuTarget &target,
    std::uint32_t expectedCapabilities,AmdPboLimit limit,unsigned value) {
    if(target.profile!=SmuProfile::GraniteRidge) return setShimadaPboLimit(s,target,expectedCapabilities,limit,value);
    AmdPboLimitUpdate out;out.limit=limit;out.requested=value;
    if((out.error=encodeAmdPboLimit(limit,value,out.command,out.argument))) return out;
    if(!amdPboLimitsAvailable(expectedCapabilities)) {out.error=-ENOTSUP;return out;}
    out.phase=AmdPboPhase::Compare;out.before=readAmdPboCapabilitiesImpl(s,target,false);
    if((out.error=out.before.error)) return out;
    if(out.before.raw!=expectedCapabilities) {out.error=-EAGAIN;return out;}
    const auto current=readAmdPboCapabilitiesImpl(s,target,false);
    if((out.error=current.error)) return out;
    if(current.raw!=expectedCapabilities) {out.error=-EAGAIN;return out;}
    if((out.error=checkFmaxTarget(s,target))) return out;
    out.phase=AmdPboPhase::Write;
    const auto reply=detail::exchangeGraniteLimits(s,out.command,out.argument);
    out.writeAttempted=reply.messageAttempted;out.response=reply.response;out.accepted=reply.response==1;
    if((out.error=reply.error)) return out;
    out.phase=AmdPboPhase::Complete;return out;
}
AmdOcModeUpdate setAmdOcMode(HardwareSession &s,const SmuTarget &target,
    std::uint32_t expectedCapabilities,bool enabled) {
    if(target.profile!=SmuProfile::GraniteRidge) return setShimadaOcMode(s,target,expectedCapabilities,enabled);
    AmdOcModeUpdate out;out.requestedEnabled=enabled;out.command=enabled?0x5d:0x5e;
    out.phase=AmdPboPhase::Compare;out.before=readAmdPboCapabilitiesImpl(s,target,false);
    if((out.error=out.before.error)) return out;
    if(out.before.raw!=expectedCapabilities) {out.error=-EAGAIN;return out;}
    if(amdManualOcEnabled(out.before.raw)==enabled) {
        if((out.error=s.checkpoint())) return out;
        out.after=out.before;out.verified=out.unchanged=true;out.phase=AmdPboPhase::Complete;return out;
    }
    if(enabled && !amdManualOcAvailable(out.before.raw)) {out.error=-ENOTSUP;return out;}
    const auto current=readAmdPboCapabilitiesImpl(s,target,false);
    if((out.error=current.error)) return out;
    if(current.raw!=expectedCapabilities) {out.error=-EAGAIN;return out;}
    if((out.error=checkFmaxTarget(s,target))) return out;
    out.phase=AmdPboPhase::Write;
    const auto reply=detail::exchangeGraniteMode(s,out.command);
    out.writeAttempted=reply.messageAttempted;out.response=reply.response;out.accepted=reply.response==1;
    if((out.error=reply.error)) return out;
    out.phase=AmdPboPhase::Verify;out.after=readAmdPboCapabilitiesImpl(s,target,false);
    if((out.error=out.after.error)) return out;
    if(amdManualOcEnabled(out.after.raw)!=enabled) {out.error=-EIO;return out;}
    if((out.error=s.checkpoint())) return out;
    out.verified=true;out.phase=AmdPboPhase::Complete;return out;
}
const char *amdOcFrequencyScopeName(AmdOcFrequencyScope scope) {
    switch (scope) {
    case AmdOcFrequencyScope::AllCores: return "all-cores";
    case AmdOcFrequencyScope::Core: return "core";
    case AmdOcFrequencyScope::Cores: return "cores";
    }
    return "invalid";
}
int encodeShimadaOcFrequency(AmdOcFrequencyScope scope, unsigned ccd, unsigned core, unsigned mhz,
                            std::uint32_t &command, std::uint32_t &argument) {
    command = argument = 0;
    if (scope != AmdOcFrequencyScope::AllCores && scope != AmdOcFrequencyScope::Core) return -EINVAL;
    if (scope == AmdOcFrequencyScope::AllCores && (ccd || core)) return -EINVAL;
    std::uint32_t encoded = 0;
    const int error = encodeShimadaCoreFrequency(ccd, core, mhz, encoded);
    if (error) return error;
    command = scope == AmdOcFrequencyScope::AllCores ? 0x5f : 0x60;
    argument = encoded; return 0;
}
AmdOcFrequencyUpdate setShimadaOcFrequency(HardwareSession &s, const SmuTarget &target,
    std::uint32_t expectedCapabilities, AmdOcFrequencyScope scope, unsigned ccd, unsigned core, unsigned mhz) {
    AmdOcFrequencyUpdate out; out.scope = scope; out.ccd = ccd; out.core = core; out.requestedMHz = mhz;
    if ((out.error = encodeShimadaOcFrequency(scope, ccd, core, mhz, out.command, out.argument))) return out;
    if (!amdManualOcEnabled(expectedCapabilities)) { out.error = -ENOTSUP; return out; }
    out.phase = AmdPboPhase::Compare;
    out.before = readShimadaPboCapabilities(s, target);
    if ((out.error = out.before.error)) return out;
    if (out.before.raw != expectedCapabilities) { out.error = -EAGAIN; return out; }
    if ((out.error = checkTarget(s, target))) return out;
    out.phase = AmdPboPhase::Write;
    const auto reply = detail::exchangeShimadaRsmu(s, out.command, out.argument, false, true);
    out.writeAttempted = reply.messageAttempted; out.response = reply.response;
    out.accepted = reply.response == 1;
    if ((out.error = reply.error)) return out;
    out.phase = AmdPboPhase::Complete; return out;
}
AmdOcCoreFrequenciesUpdate setShimadaOcCoreFrequencies(HardwareSession &s, const SmuTarget &target,
    std::uint32_t expectedCapabilities, unsigned ccd, unsigned coreMask, unsigned mhz) {
    AmdOcCoreFrequenciesUpdate out; out.ccd = ccd; out.coreMask = coreMask; out.requestedMHz = mhz;
    if (!coreMask || (coreMask & ~0xffu)) { out.error = -EINVAL; return out; }
    std::uint32_t command = 0, argument = 0;
    if ((out.error = encodeShimadaOcFrequency(AmdOcFrequencyScope::Core, ccd, 0, mhz, command, argument))) return out;
    if (!amdManualOcEnabled(expectedCapabilities)) { out.error = -ENOTSUP; return out; }
    for (unsigned core = 0; core < 8; ++core) {
        const unsigned bit = 1u << core;
        if (!(coreMask & bit)) continue;
        out.visitedMask |= bit;
        auto &result = out.cores[core];
        result = setShimadaOcFrequency(s, target, expectedCapabilities, AmdOcFrequencyScope::Core, ccd, core, mhz);
        out.phase = result.phase;
        if (result.writeAttempted) out.attemptedMask |= bit;
        if (result.accepted) out.acceptedMask |= bit;
        if ((out.error = result.error)) { out.failedCore = core; return out; }
    }
    out.phase = AmdPboPhase::Complete; return out;
}
bool amdAllCoreCurveAvailable(std::uint32_t caps) { return (caps & 4u) && !amdManualOcEnabled(caps); }
int encodeShimadaAllCoreCurve(int margin, std::uint32_t &argument) {
    argument = 0;
    if (margin < -50 || margin > 50) return -ERANGE;
    argument = std::uint32_t(margin) & 0xffffu;
    return 0;
}
int encodeGraniteAllCoreCurve(int margin, std::uint32_t &argument) {
    argument = 0;
    if (margin < -50 || margin > 30) return -ERANGE;
    argument = std::uint32_t(margin) & 0xffffu;
    return 0;
}
AmdCurveAllUpdate setShimadaAllCoreCurve(HardwareSession &s, const SmuTarget &target,
    std::uint32_t expectedCapabilities, int margin) {
    AmdCurveAllUpdate out; out.requestedMargin = margin;
    if ((out.error = encodeShimadaAllCoreCurve(margin, out.argument))) return out;
    if (!amdAllCoreCurveAvailable(expectedCapabilities)) { out.error = -ENOTSUP; return out; }
    out.phase = AmdPboPhase::Compare;
    out.before = readShimadaPboCapabilities(s, target);
    if ((out.error = out.before.error)) return out;
    if (out.before.raw != expectedCapabilities) { out.error = -EAGAIN; return out; }
    if ((out.error = checkTarget(s, target))) return out;
    out.phase = AmdPboPhase::Write;
    const auto reply = detail::exchangeShimadaRsmu(s, 7, out.argument, false, true);
    out.writeAttempted = reply.messageAttempted; out.response = reply.response;
    out.accepted = reply.response == 1;
    if ((out.error = reply.error)) return out;
    out.phase = AmdPboPhase::Complete; return out;
}
AmdCurveAllUpdate setAmdAllCoreCurve(HardwareSession &s, const SmuTarget &target,
    std::uint32_t expectedCapabilities, int margin) {
    if (target.profile != SmuProfile::GraniteRidge)
        return setShimadaAllCoreCurve(s,target,expectedCapabilities,margin);
    AmdCurveAllUpdate out; out.requestedMargin = margin;
    if ((out.error = encodeGraniteAllCoreCurve(margin,out.argument))) return out;
    if (!amdAllCoreCurveAvailable(expectedCapabilities)) { out.error = -ENOTSUP; return out; }
    out.phase = AmdPboPhase::Compare;
    out.before = readAmdPboCapabilitiesImpl(s,target,false);
    if ((out.error = out.before.error)) return out;
    if (out.before.raw != expectedCapabilities) { out.error = -EAGAIN; return out; }
    const auto current = readAmdPboCapabilitiesImpl(s,target,false);
    if ((out.error = current.error)) return out;
    if (current.raw != expectedCapabilities) { out.error = -EAGAIN; return out; }
    if ((out.error = checkFmaxTarget(s,target))) return out;
    out.phase = AmdPboPhase::Write;
    const auto reply = detail::exchangeGraniteCurve(s,7,out.argument);
    out.writeAttempted = reply.messageAttempted; out.response = reply.response;
    out.accepted = reply.response == 1;
    if ((out.error = reply.error)) return out;
    // The host reply is only an acknowledgement: the internal broadcast waits
    // for nonzero target completions without checking that each returned 1.
    out.phase = AmdPboPhase::Complete; return out;
}
bool decodeAmdCurveShaper(const std::array<std::uint32_t, 5> &raw,
                         std::array<std::array<int, 3>, 5> &counts) {
    counts = {};
    for (unsigned tier = 0; tier < raw.size(); ++tier)
        if ((raw[tier] & 0xffu) != tier) return false;
    for (unsigned tier = 0; tier < raw.size(); ++tier) {
        for (unsigned point = 0; point < counts[tier].size(); ++point) {
            const unsigned byte = (raw[tier] >> (8 + 8*point)) & 0xffu;
            counts[tier][point] = byte & 0x80u ? int(byte) - 256 : int(byte);
        }
    }
    return true;
}
namespace {
AmdCurveShaperPreview previewShaperConfiguration(const std::uint8_t *payload) {
    AmdCurveShaperPreview out;
    const auto signedByte = [](unsigned byte) { return byte < 128 ? int(byte) : int(byte) - 256; };
    std::size_t cell = 0;
    for (auto &tier : out.tiers) {
        for (auto &point : tier) {
            point.baseline = signedByte(payload[GraniteShaperBaselineOffset + cell]);
            point.saved = signedByte(payload[GraniteShaperSavedOffset + cell]);
            point.normalized = std::max(-50, std::min(30, point.saved));
            const int sum = point.baseline + point.normalized;
            point.forwarded = signedByte(unsigned(sum) & 0xffu); // legacy_quirk x870e_curve_shaper_forwarded_signed_byte_wrap: the firmware forwards the low byte of the sum as signed.
            point.wrapped = sum != point.forwarded;
            ++cell;
        }
    }
    return out;
}
}
AmdCurveShaperPreview previewAmdCurveShaper(const std::vector<std::uint8_t> &payload) {
    if (payload.size() == GraniteShaperConfigurationBytes) return previewShaperConfiguration(payload.data());
    AmdCurveShaperPreview invalid;
    invalid.error = -EINVAL;
    return invalid;
}
const char *graniteShaperBaselineReference() {
    return "Both DXE templates in ASUS ProArt X870E-CREATOR WIFI BIOS 2503 initialize the 15 baseline bytes to zero. "
           "During upload, SMU 98.84.0 receives them at the same configuration offset (0x4c0). "
           "The preview shows the supplied values, which can differ with another configuration or a later restore.";
}
AmdCurveShaperPreview previewAmdCurveShaperLocal(const std::vector<std::uint8_t> &image) {
    if (image.size() < GraniteShaperLocalMinimumBytes || image.size() > GraniteShaperCaptureMaxBytes) {
        AmdCurveShaperPreview invalid;
        invalid.error = -EINVAL;
        return invalid;
    }
    auto out = previewShaperConfiguration(image.data() + GraniteShaperLocalConfigOffset);
    out.callbackGate = image[GraniteShaperLocalGateOffset];
    out.callbackGateValid = true;
    return out;
}
AmdCurveShaperHostComparison compareAmdCurveShaperHost(const std::vector<std::uint8_t> &host,
                                                       const std::vector<std::uint8_t> &smuLocal) {
    AmdCurveShaperHostComparison result;
    const auto local = previewAmdCurveShaperLocal(smuLocal);
    if (local.error || (host.size() != GraniteShaperConfigurationBytes &&
                        host.size() != 0x598 && host.size() != GraniteShaperHostMaxBytes)) {
        result.error = -EINVAL;
        return result;
    }
    const auto uploaded = previewShaperConfiguration(host.data());
    result.uploadPrefixMatches = std::equal(host.begin(), host.begin() + GraniteShaperConfigurationBytes,
                                           smuLocal.begin() + GraniteShaperLocalConfigOffset);
    for (std::size_t tier = 0; tier < result.tiers.size(); ++tier) {
        for (std::size_t point = 0; point < result.tiers[tier].size(); ++point) {
            auto &pair = result.tiers[tier][point];
            pair.hostBaseline = uploaded.tiers[tier][point].baseline;
            pair.hostSaved = uploaded.tiers[tier][point].saved;
            pair.smuBaseline = local.tiers[tier][point].baseline;
            pair.smuSaved = local.tiers[tier][point].saved;
            result.matchingBaselines += pair.hostBaseline == pair.smuBaseline;
            result.matchingSavedOffsets += pair.hostSaved == pair.smuSaved;
        }
    }
    return result;
}
AmdCurveShaperPreview previewAmdCurveShaperSaveArea(const std::vector<std::uint8_t> &area) {
    constexpr std::size_t directory = 0x80220;
    constexpr std::size_t slotEntry = directory + 4 * GraniteShaperSaveAreaSlot;
    constexpr std::size_t featureEntry = directory + 4 * 2;
    constexpr std::size_t featureBlockBytes = 0xc4;
    constexpr std::size_t cursorEntry = GraniteShaperSaveAreaFirstBlock - 4;
    AmdCurveShaperPreview invalid;
    invalid.error = -EINVAL;
    if (area.size() < GraniteShaperSaveAreaFirstBlock || area.size() > GraniteShaperSaveAreaMaxBytes) return invalid;
    const std::uint32_t offset = littleWord(area, slotEntry);
    const std::uint32_t cursor = littleWord(area, cursorEntry);
    if (cursor > area.size()) return invalid;
    const auto containsBlock = [cursor](std::uint32_t start, std::size_t size) {
        return start >= GraniteShaperSaveAreaFirstBlock && start <= cursor && size <= cursor - start;
    };
    if (!containsBlock(offset, GraniteShaperConfigurationBytes)) return invalid;
    auto out = previewShaperConfiguration(area.data() + offset);
    out.saveAreaOffset = offset;
    const std::uint32_t feature = littleWord(area, featureEntry);
    if (containsBlock(feature, featureBlockBytes) &&
        (feature + featureBlockBytes <= offset || offset + GraniteShaperConfigurationBytes <= feature)) {
        out.savedFeatureMaskOffset = feature;
        out.savedFeatureMask = littleWord(area, feature) | (std::uint64_t(littleWord(area, feature + 4)) << 32);
    }
    return out;
}
AmdCurveShaperComparison compareAmdCurveShaper(const AmdCurveShaperPreview &preview,
                                               const std::vector<std::uint8_t> &table) {
    AmdCurveShaperComparison invalid;
    invalid.error = preview.error ? preview.error : -EINVAL;
    if (preview.error || table.size() != GraniteShaperMp5TableBytes) return invalid;
    AmdCurveShaperComparison result;
    for (std::size_t tier = 0; tier < result.mp5Counts.size(); ++tier) {
        for (std::size_t point = 0; point < result.mp5Counts[tier].size(); ++point) {
            const std::size_t at = 4 * (5 * point + tier);
            const std::uint32_t bits = littleWord(table, at);
            // The receiver converts signed bytes into canonical binary32 values.
            if ((bits & 0x7f800000u) == 0x7f800000u) return invalid;
            float value = 0;
            std::memcpy(&value, &bits, sizeof(bits));
            if (value < -128 || value > 127) return invalid;
            const int count = int(value);
            const float encoded = float(count);
            std::uint32_t encodedBits = 0;
            std::memcpy(&encodedBits, &encoded, sizeof(encodedBits));
            if (encodedBits != bits) return invalid;
            result.mp5Counts[tier][point] = count;
            if (count == preview.tiers[tier][point].forwarded) {
                ++result.matchingPoints;
                result.tierMatchMasks[tier] |= 1u << point;
            }
        }
        if (result.maxCompletedPrefix == tier && result.tierMatchMasks[tier] == 7u)
            ++result.maxCompletedPrefix;
    }
    // legacy_quirk x870e_mp5_shaper_commit_ignores_tier_history: the MP5
    // receiver calls both rebuilds on bit 7 alone (0x2a052..0x2a058).
    // Equal cells therefore provide no evidence that a commit occurred.
    return result;
}
namespace {
AmdCurveShaper readAmdCurveShaperImpl(HardwareSession &s, const SmuTarget &target,
                                      bool allowReadOnlyVersions) {
    AmdCurveShaper out;
    if (target.profile != SmuProfile::GraniteRidge) { out.error = -ENOTSUP; return out; }
    if ((out.error = checkFmaxTarget(s,target))) return out;
    const auto version = fmaxExchange(s,target,2);
    out.firmwareResponse = version.response;
    if ((out.error = version.error)) return out;
    if ((out.error = checkFmaxTarget(s,target))) return out;
    out.firmwareVersion = version.raw; out.firmwareValid = true;
    if (!graniteVersionAllowed(version.raw,allowReadOnlyVersions)) { out.error = -ENOTSUP; return out; }
    out.capabilities = fmaxCapabilities(s,target);
    if ((out.error = out.capabilities.error)) return out;
    if ((out.error = checkFmaxTarget(s,target))) return out;
    const auto reply = detail::exchangeGraniteShaper(s);
    out.response = reply.response; out.messageAttempted = reply.messageAttempted;
    out.wordsRead = reply.wordsRead;
    if ((out.error = reply.error)) return out;
    out.capabilitiesAfter = fmaxCapabilities(s,target);
    if ((out.error = out.capabilitiesAfter.error)) return out;
    if (out.capabilitiesAfter.raw != out.capabilities.raw) { out.error = -EAGAIN; return out; }
    if ((out.error = checkFmaxTarget(s,target))) return out;
    const auto recheck = fmaxExchange(s,target,2);
    if ((out.error = recheck.error)) return out;
    if (recheck.raw != version.raw) { out.error = -EAGAIN; return out; }
    if ((out.error = checkFmaxTarget(s,target))) return out;
    std::array<std::array<int, 3>, 5> counts{};
    if (!decodeAmdCurveShaper(reply.raw,counts)) { out.error = -EPROTO; return out; }
    if ((out.error = s.checkpoint())) return out;
    out.raw = reply.raw; out.counts = counts; out.rawValid = out.valid = true;
    return out;
}
}
AmdCurveShaper readAmdCurveShaper(HardwareSession &s, const SmuTarget &target) {
    return readAmdCurveShaperImpl(s,target,true);
}
int encodeAmdCurveShaper(unsigned tier, const std::array<int, 3> &counts,
                        std::uint32_t &argument) {
    argument = 0;
    if (tier >= 5) return -ERANGE;
    for (int count : counts) if (count < -50 || count > 30) return -ERANGE;
    argument = tier;
    for (unsigned point = 0; point < counts.size(); ++point)
        argument |= (std::uint32_t(counts[point]) & 0xffu) << (8 + 8*point);
    return 0;
}
AmdCurveShaperUpdate setAmdCurveShaper(HardwareSession &s, const SmuTarget &target,
    std::uint32_t expectedCapabilities, const std::array<std::uint32_t, 5> &expectedWords,
    unsigned tier, const std::array<int, 3> &counts) {
    AmdCurveShaperUpdate out; out.tier = tier; out.requestedCounts = counts;
    if ((out.error = encodeAmdCurveShaper(tier,counts,out.argument))) return out;
    std::array<std::array<int, 3>, 5> previous{};
    if (!decodeAmdCurveShaper(expectedWords,previous)) { out.error = -EINVAL; return out; }
    // The firmware normalizes the entire saved table, including unselected
    // tiers. Refuse a transaction that would silently alter those values.
    for (const auto &row : previous) for (int count : row)
        if (count < -50 || count > 30) { out.error = -ERANGE; return out; }
    if (!amdAllCoreCurveAvailable(expectedCapabilities)) { out.error = -ENOTSUP; return out; }
    out.requestedRaw = expectedWords; out.requestedRaw[tier] = out.argument;
    out.phase = AmdPboPhase::Compare;
    out.before = readAmdCurveShaperImpl(s,target,false);
    if ((out.error = out.before.error)) return out;
    if (out.before.capabilities.raw != expectedCapabilities || out.before.raw != expectedWords) {
        out.error = -EAGAIN; return out;
    }
    if (out.before.raw == out.requestedRaw) {
        if ((out.error = s.checkpoint())) return out;
        out.after = out.before; out.verified = out.unchanged = true;
        out.phase = AmdPboPhase::Complete; return out;
    }
    const auto current = readAmdCurveShaperImpl(s,target,false);
    if ((out.error = current.error)) return out;
    if (current.capabilities.raw != expectedCapabilities || current.raw != expectedWords) {
        out.error = -EAGAIN; return out;
    }
    if ((out.error = checkFmaxTarget(s,target))) return out;
    out.phase = AmdPboPhase::Write;
    const auto sent = detail::exchangeGraniteShaperWrite(s,0xa6,out.argument);
    out.writeAttempted = sent.messageAttempted; out.response = sent.response;
    out.accepted = sent.response == 1;
    if ((out.error = sent.error)) return out;
    out.phase = AmdPboPhase::Verify;
    out.after = readAmdCurveShaperImpl(s,target,false);
    if ((out.error = out.after.error)) return out;
    if (out.after.capabilities.raw != expectedCapabilities) { out.error = -EAGAIN; return out; }
    if (out.after.raw != out.requestedRaw) { out.error = -EIO; return out; }
    if ((out.error = s.checkpoint())) return out;
    out.verified = true; out.phase = AmdPboPhase::Complete; return out;
}
AmdPboRailsEncoding encodeLegacyAmdPboRails(unsigned a, unsigned b) {
    AmdPboRailsEncoding out;
    const auto valid = [](unsigned v) { return !v || (v >= 250 && v <= 2800 && v % 5 == 0); };
    if (!valid(a) || !valid(b)) { out.error = -ERANGE; return out; }
    if (!a && !b) { out.empty = true; return out; }
    out.mirrored = !a || !b;
    if (!a) a = b;
    if (!b) b = a;
    out.rail0Millivolts = a; out.rail1Millivolts = b;
    out.argument = ((a - 245) / 5) | (((b - 245) / 5) << 17);
    return out;
}
} }
