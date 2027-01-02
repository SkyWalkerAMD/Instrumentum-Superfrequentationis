// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d04_cmd.h"

#include "json.h"
#include "r9_cli_common.h"
#include "core/board_panel.h"
#include "core/r84_s02a_board_vrm.h"
#include "core/r8_bus_vrm.h"
#include "core/r9_live_transport.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace cli {

namespace {

namespace s02a = core::s02a;

std::string trimCopy(const std::string &s) {
    const std::size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    const std::size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1u);
}

bool parseCsvStrings(const std::string &text,
                     std::vector<std::string> &out,
                     std::string &errorOut) {
    out.clear();
    errorOut.clear();
    if (text.empty()) {
        errorOut = "Expected non-empty comma-separated list";
        return false;
    }
    std::size_t pos = 0u;
    while (pos <= text.size()) {
        const std::size_t comma = text.find(',', pos);
        const std::string tok = trimCopy(
            (comma == std::string::npos) ? text.substr(pos) : text.substr(pos, comma - pos));
        if (tok.empty()) {
            errorOut = "Empty item in comma-separated list: " + text;
            out.clear();
            return false;
        }
        out.push_back(tok);
        if (comma == std::string::npos) break;
        pos = comma + 1u;
    }
    return !out.empty();
}

bool parseCsvUInt8List(const std::string &text,
                       std::uint8_t maxVal,
                       std::vector<std::uint8_t> &out,
                       std::string &errorOut) {
    out.clear();
    std::vector<std::string> toks;
    if (!parseCsvStrings(text, toks, errorOut)) return false;
    out.reserve(toks.size());
    for (std::size_t i = 0; i < toks.size(); ++i) {
        std::uint64_t v = 0;
        if (!R9CliOptions::parseUInt64(toks[i], v, maxVal)) {
            errorOut = "Invalid byte value in list: " + toks[i];
            out.clear();
            return false;
        }
        out.push_back(static_cast<std::uint8_t>(v));
    }
    return true;
}

bool parseCsvUInt16List(const std::string &text,
                        std::vector<std::uint16_t> &out,
                        std::string &errorOut) {
    out.clear();
    std::vector<std::string> toks;
    if (!parseCsvStrings(text, toks, errorOut)) return false;
    out.reserve(toks.size());
    for (std::size_t i = 0; i < toks.size(); ++i) {
        std::uint64_t v = 0;
        if (!R9CliOptions::parseUInt64(toks[i], v, 0xffffu)) {
            errorOut = "Invalid uint16 value in list: " + toks[i];
            out.clear();
            return false;
        }
        out.push_back(static_cast<std::uint16_t>(v));
    }
    return true;
}

bool isValidVrmTypeName(const std::string &t) {
    return t == "auto" || t == "vrm1356" ||
           t == "vrm152c" || t == "xdpe152c4" ||
           t == "vrm1528" || t == "xdpe15284" ||
           t == "vrm2206" || t == "asp2206" ||
           t == "vrm2308" || t == "vrm2825" || t == "vrm2901" ||
           t == "vrm3701" || t == "vrm3701-nvl";
}

bool isIntelOnlyVrmType(const std::string &t) {
    return t == "vrm3701" || t == "vrm3701-nvl";
}

bool isIntelOnlyVrmModel(std::uint16_t modelId) {
    return modelId == core::R8VrmFactory::TypeVrm3701Ec ||
           modelId == core::R8VrmFactory::TypeVrm3701NvlI2c;
}

bool parseExecutionMode(const std::string &modeStr,
                        core::R8ExecutionMode &r8Out,
                        s02a::S02aExecMode &s02aOut) {
    if (modeStr == "safe") {
        r8Out = core::R8ExecutionMode::SafeHardwareWrite;
        s02aOut = s02a::S02aExecMode::SafeHardwareWrite;
        return true;
    }
    if (modeStr == "replay") {
        r8Out = core::R8ExecutionMode::FaithfulElfReplay;
        s02aOut = s02a::S02aExecMode::FaithfulElfReplay;
        return true;
    }
    return false;
}

const char *executionModeName(core::R8ExecutionMode mode) {
    return (mode == core::R8ExecutionMode::FaithfulElfReplay) ? "replay" : "safe";
}

int checkIntelLiveHostOrEmit(const core::R9LiveTransportBundle &bundle,
                             std::ostream &out,
                             const std::string &cmd,
                             const std::string &sub,
                             const std::string &contextLabel) {
    std::string vendor;
    const int rc = core::r9RequireIntelLiveHost(bundle, &vendor);
    if (rc != 0) {
        const std::string vendorLabel = vendor.empty() ? std::string("unknown") : vendor;
        return r9EmitEnvelope(
            out, cmd, 3, -ENODEV,
            "Intel-only " + contextLabel + " refused on non-Intel host (" + vendorLabel + ")",
            {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)},
                {"cpu_vendor", quote(vendorLabel)}
            });
    }
    return 0;
}

int checkAmdLiveHostOrEmit(const core::R9LiveTransportBundle &bundle,
                           std::ostream &out,
                           const std::string &cmd,
                           const std::string &sub,
                           const std::string &contextLabel) {
    std::string vendor;
    const int rc = core::r9RequireAmdLiveHost(bundle, &vendor);
    if (rc != 0) {
        const std::string vendorLabel = vendor.empty() ? std::string("unknown") : vendor;
        return r9EmitEnvelope(
            out, cmd, 3, -ENODEV,
            "AMD-only " + contextLabel + " refused on non-AMD host (" + vendorLabel + ")",
            {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)},
                {"cpu_vendor", quote(vendorLabel)}
            });
    }
    return 0;
}

int checkIntelLiveGenOrEmit(const core::R9LiveTransportBundle &bundle,
                            std::uint32_t allowedMask,
                            std::ostream &out,
                            const std::string &cmd,
                            const std::string &sub,
                            const std::string &contextLabel) {
    const int vendorRc = checkIntelLiveHostOrEmit(bundle, out, cmd, sub, contextLabel);
    if (vendorRc != 0) return vendorRc;

    std::string detail;
    const int rc = core::r9RequireIntelLiveGen(bundle, allowedMask, &detail);
    if (rc != 0) {
        const std::string genLabel = detail.empty() ? std::string("unsupported Intel generation") : detail;
        return r9EmitEnvelope(
            out, cmd, 3, -ENODEV,
            "Generation-specific " + contextLabel + " refused on " + genLabel,
            {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)},
                {"cpu_vendor", quote("GenuineIntel")},
                {"cpu_generation", quote(genLabel)}
            });
    }
    return 0;
}

std::uint16_t vrmTypeIdFromName(const std::string &name, int fallbackCode) {
    if (name == "vrm1356") return core::R8VrmFactory::TypeVrm1356;
    if (name == "vrm152c" || name == "xdpe152c4") return core::R8VrmFactory::TypeVrm152c;
    if (name == "vrm1528" || name == "xdpe15284") return core::R8VrmFactory::TypeVrm1528;
    if (name == "vrm2206" || name == "asp2206") return core::R8VrmFactory::TypeVrm2206;
    if (name == "vrm2308") return core::R8VrmFactory::TypeVrm2308;
    if (name == "vrm2825") return core::R8VrmFactory::TypeVrm2825;
    if (name == "vrm2901") return core::R8VrmFactory::TypeVrm2901;
    if (name == "vrm3701") return core::R8VrmFactory::TypeVrm3701Ec;
    if (name == "vrm3701-nvl") return core::R8VrmFactory::TypeVrm3701NvlI2c;

    switch (fallbackCode) {
    case 0x0e:
    case core::R8VrmFactory::TypeVrm2206:
        return core::R8VrmFactory::TypeVrm2206;
    case 0x0f:
    case core::R8VrmFactory::TypeVrm152c:
        return core::R8VrmFactory::TypeVrm152c;
    case 0x10:
    case core::R8VrmFactory::TypeVrm1528:
        return core::R8VrmFactory::TypeVrm1528;
    case 0x15: return core::R8VrmFactory::TypeVrm1356;
    case 0x16: return core::R8VrmFactory::TypeVrm2901;
    case 0x17: return core::R8VrmFactory::TypeVrm3701Ec;
    case 0x18: return core::R8VrmFactory::TypeVrm2825;
    case 0x0904: return core::R8VrmFactory::TypeVrm2308;
    default: return core::R8VrmFactory::TypeVrm2308;
    }
}

int defaultVrmCodeForTypeName(const std::string &name) {
    if (name == "vrm2206" || name == "asp2206") return 0x0e;
    if (name == "vrm152c" || name == "xdpe152c4") return 0x0f;
    if (name == "vrm1528" || name == "xdpe15284") return 0x10;
    if (name == "vrm1356") return 0x15;
    if (name == "vrm2901") return 0x16;
    if (name == "vrm3701" || name == "vrm3701-nvl") return 0x17;
    if (name == "vrm2825") return 0x18;
    if (name == "vrm2308") return 0x0904;
    return 0;
}

bool isAmdPciHost(core::R8LowLevelBus *lowLevel) {
    if (!lowLevel) return false;
    std::uint32_t idReg = 0u;
    if (lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, idReg) != 0) return false;
    const std::uint16_t vendor = static_cast<std::uint16_t>(idReg & 0xffffu);
    return vendor == 0x1022u || vendor == 0x1002u;
}

// Lightweight read-only probe for ASP2206 (MPS MP2857 @ EC-SMBus 0x86, MFR_ID=0x02)
// on AMD hosts so vrmread-ecram can enable SafeHardwareWrite Bank 4 pout_w modular unwrap.
// Never masks EC arbitration resumeError; cleanly returns false on Miss/BusError.
bool detectAsp2206ForEcram(const core::R9LiveTransportBundle &bundle,
                           int *resumeErrorOut = nullptr) {
    if (resumeErrorOut) *resumeErrorOut = 0;
    if (!bundle.ec || !bundle.ecSmbus || !isAmdPciHost(bundle.lowLevel.get())) {
        return false;
    }
    int resumeErr = 0;
    core::R8EcArbitrationGuard guard(bundle.ec.get(), &resumeErr);
    if (guard.acquireError() != 0) {
        return false;
    }
    bool detected = false;
    if (bundle.ecSmbus->probeAddress(0x86u) == core::R8BusProbeStatus::Hit) {
        std::uint8_t b99[1] = {0u};
        const std::uint8_t cmd99 = 0x99u;
        if (bundle.ecSmbus->writeByte(0x86u, 0x00u, 0x00u) == 0 &&
            bundle.ecSmbus->readBlock(0x86u, &cmd99, 1u, b99, 1u) == 0 &&
            b99[0] == 0x02u) {
            detected = true;
        }
    }
    const int relRc = guard.release();
    if (resumeErr == 0 && relRc != 0) resumeErr = relRc;
    if (resumeErrorOut) *resumeErrorOut = resumeErr;
    return detected;
}

// Read-only probe for W790 Infineon XDPE152C4 (@ EC-SMBus 0xbe, IC_DEVICE_ID 0xad = [0x03,0x8c]
// or [0x8c]) on Intel hosts so vrmread-ecram can disambiguate Bank 4 8-bit wrapping on BOTH
// iout_a and pout_w using direct PMBus Page 0 READ_IOUT (0x8c) & READ_POUT (0x96).
// Never masks EC arbitration resumeError; returns false cleanly on Miss/BusError.
bool detectW790Vrm152cForEcram(const core::R9LiveTransportBundle &bundle,
                               s02a::W790EcramWrapHint &hintOut,
                               int *resumeErrorOut = nullptr) {
    hintOut = s02a::W790EcramWrapHint();
    if (resumeErrorOut) *resumeErrorOut = 0;
    if (!bundle.ec || !bundle.ecSmbus || isAmdPciHost(bundle.lowLevel.get()) ||
        core::r9RequireIntelLiveHost(bundle) != 0) {
        return false;
    }
    int resumeErr = 0;
    core::R8EcArbitrationGuard guard(bundle.ec.get(), &resumeErr);
    if (guard.acquireError() != 0) {
        return false;
    }
    if (bundle.ecSmbus->probeAddress(0xbeu) == core::R8BusProbeStatus::Hit) {
        std::uint8_t adBuf[2] = {0u, 0u};
        const std::uint8_t cmdAd = 0xadu;
        int rc = bundle.ecSmbus->writeByte(0xbeu, 0x00u, 0x00u);
        if (rc == 0) {
            rc = bundle.ecSmbusConcrete
                     ? bundle.ecSmbusConcrete->readSmbusBlock(0xbeu, cmdAd, adBuf, 2u)
                     : bundle.ecSmbus->readBlock(0xbeu, &cmdAd, 1u, adBuf, 2u);
        }
        if (rc == 0 &&
            (adBuf[0] == 0x8cu ||
             (adBuf[0] >= 0x01u && adBuf[0] <= 0x04u && adBuf[1] == 0x8cu))) {
            std::uint16_t rawIout = 0u;
            std::uint16_t rawPout = 0u;
            if (bundle.ecSmbus->readWord(0xbeu, 0x8cu, rawIout) == 0 &&
                bundle.ecSmbus->readWord(0xbeu, 0x96u, rawPout) == 0) {
                hintOut.active = true;
                hintOut.pmbusIoutA = core::r8DecodeLinear11(
                    rawIout, core::R8ExecutionMode::SafeHardwareWrite);
                hintOut.pmbusPoutW = core::r8DecodeLinear11(
                    rawPout, core::R8ExecutionMode::SafeHardwareWrite);
            }
        }
    }
    const int relRc = guard.release();
    if (resumeErr == 0 && relRc != 0) resumeErr = relRc;
    if (resumeErrorOut) *resumeErrorOut = resumeErr;
    return hintOut.active;
}

// Selects the AM5 FCH-SMB transport for optional VDDIO 0x60 without ever
// touching Intel PCH SMBus (0xefa0). Prefers Linux /dev/i2c-N (SMBus PIIX4)
// to avoid kernel i2c-piix4 port races, falls back to R8AmdFchSmbTransport,
// and returns nullptr on miss or BusError so primary VCore/VSOC never aborts.
core::R8SmbusI2cTransport *resolveAm5FchSmb(core::R9LiveTransportBundle &bundle) {
    if (bundle.i2cDev) {
        const core::R8BusProbeStatus st = bundle.i2cDev->probeAddress(0x60u);
        if (st == core::R8BusProbeStatus::Hit) {
            return bundle.i2cDev.get();
        }
        if (st == core::R8BusProbeStatus::Miss) {
            return nullptr;
        }
    }
    if (core::ensureAmdFchSmb(bundle) && bundle.amdFchSmb) {
        const core::R8BusProbeStatus st = bundle.amdFchSmb->probeAddress(0x60u);
        if (st == core::R8BusProbeStatus::Hit) {
            return bundle.amdFchSmb.get();
        }
    }
    return nullptr;
}

const char *adlBoardKindName(s02a::AdlBoardKind k) {
    switch (k) {
    case s02a::AdlBoardKind::Maximus: return "maximus";
    case s02a::AdlBoardKind::Strix:   return "strix";
    case s02a::AdlBoardKind::Prime:   return "prime";
    case s02a::AdlBoardKind::Pro:     return "pro";
    case s02a::AdlBoardKind::Unknown: return "unknown";
    }
    return "unknown";
}

// Bridges the s02a::VrmReg virtual register contract onto live R8VrmController
// implementations created by R8VrmFactory over R9LiveTransportBundle.
class D04LiveVrmAdapter final : public core::R8VrmController {
public:
    D04LiveVrmAdapter(std::unique_ptr<core::R8VrmController> inner,
                      core::R8EcTransport *ec,
                      core::R8SmbusI2cTransport *bus,
                      core::R8EcSmbusTransport *ecSmbus,
                      bool usesEcArb)
        : inner_(std::move(inner)),
          ec_(ec),
          bus_(bus),
          ecSmbus_(ecSmbus),
          usesEcArb_(usesEcArb),
          loop_(0u) {}

    core::R8VrmFamily family() const override {
        return inner_ ? inner_->family() : core::R8VrmFamily::Unknown;
    }

    std::uint8_t address() const override {
        return inner_ ? inner_->address() : 0u;
    }

    int setLoopOrPage(std::uint8_t pageOrLoop) override {
        if (!inner_) return -ENODEV;
        loop_ = pageOrLoop;
        const core::R8VrmFamily fam = inner_->family();
        if (fam == core::R8VrmFamily::Vrm3701 || fam == core::R8VrmFamily::Vrm2825) {
            return (pageOrLoop <= 3u) ? 0 : -EINVAL;
        }
        return inner_->setLoopOrPage(pageOrLoop);
    }

    core::R8VrmTransferResult readWord(std::uint16_t reg) override {
        core::R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        const core::R8VrmFamily fam = inner_->family();
        const unsigned rail = static_cast<unsigned>(loop_) + 1u;

        if (fam == core::R8VrmFamily::Vrm3701) {
            auto *v = static_cast<core::R8Vrm3701 *>(inner_.get());
            switch (reg) {
            case s02a::VrmReg::kTelemetryVout: return v->getVout(rail);
            case s02a::VrmReg::kTelemetryIout: return v->getIout(rail);
            case s02a::VrmReg::kTelemetryPout: return v->getPout(rail);
            case s02a::VrmReg::kTelemetryTemp: return v->getTemp(rail);
            case s02a::VrmReg::kTelemetryVin:  return v->getVin(rail);
            case s02a::VrmReg::kTelemetryIin:  return v->getIin(rail);
            case s02a::VrmReg::kTelemetryPin:  return v->getPin(rail);
            case s02a::VrmReg::kTargetVcore: {
                res = v->readVcore(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            case s02a::VrmReg::kVOffset: return v->readOffset(rail);
            case s02a::VrmReg::kLoadline: {
                res = v->readLoadline(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            case s02a::VrmReg::kOcpLimit: {
                res = v->readOcp(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            default:
                break;
            }
        } else if (fam == core::R8VrmFamily::Vrm2825) {
            auto *v = static_cast<core::R8Vrm2825 *>(inner_.get());
            switch (reg) {
            case s02a::VrmReg::kTelemetryVout: return v->getVout(rail);
            case s02a::VrmReg::kTelemetryIout: return v->getIout(rail);
            case s02a::VrmReg::kTelemetryPout: return v->getPout(rail);
            case s02a::VrmReg::kTelemetryTemp: return v->getTemp(rail);
            case s02a::VrmReg::kTelemetryVin:  return v->getVin(rail);
            case s02a::VrmReg::kTelemetryIin:  return v->getIin(rail);
            case s02a::VrmReg::kTelemetryPin:  return v->getPin(rail);
            case s02a::VrmReg::kTargetVcore: {
                res = v->readVcore(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            case s02a::VrmReg::kVOffset: return v->readOffset(rail);
            case s02a::VrmReg::kLoadline: {
                res = v->readLoadline(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            case s02a::VrmReg::kOcpLimit: {
                res = v->readOcp(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            case s02a::VrmReg::kVMin: {
                res = v->readVmin();
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            case s02a::VrmReg::kVMax: {
                res = v->readVmax();
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            default:
                break;
            }
        } else if (fam == core::R8VrmFamily::Vrm2901) {
            auto *v = static_cast<core::R8Vrm2901 *>(inner_.get());
            if (reg == s02a::VrmReg::kTargetVcore) {
                res = v->readVcore(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
        } else if (fam == core::R8VrmFamily::Vrm2206) {
            auto *v = static_cast<core::R8Vrm2206 *>(inner_.get());
            if (reg == s02a::VrmReg::kTargetVcore && rail >= 1u && rail <= 2u) {
                res = v->readVcore(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            if (reg == s02a::VrmReg::kOcpLimit && rail >= 1u && rail <= 2u) {
                res = v->readOcp(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            // Delegate PMBus telemetry & raw words directly to R8Vrm2206 (it
            // already performs EC arbitration and exact PMBus scaling).
            return inner_->readWord(reg);
        } else if (fam == core::R8VrmFamily::Vrm152c || fam == core::R8VrmFamily::Vrm1528) {
            auto *v = static_cast<core::R8Vrm152c *>(inner_.get());
            if (rail >= 1u && rail <= 2u) {
                switch (reg) {
                case s02a::VrmReg::kTargetVcore: {
                    res = v->readVcore(rail);
                    if (res.error == 0) {
                        res.rawValue = static_cast<std::uint32_t>(
                            res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                    }
                    return res;
                }
                case s02a::VrmReg::kVOffset: return v->readOffset(rail);
                case s02a::VrmReg::kLoadline: {
                    res = v->readLoadline(rail);
                    if (res.error == 0) {
                        res.rawValue = static_cast<std::uint32_t>(
                            res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                    }
                    return res;
                }
                case s02a::VrmReg::kOcpLimit: {
                    res = v->readOcp(rail);
                    if (res.error == 0) {
                        res.rawValue = static_cast<std::uint32_t>(
                            res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                    }
                    return res;
                }
                case s02a::VrmReg::kVMin: {
                    res = v->readVmin(rail);
                    if (res.error == 0) {
                        res.rawValue = static_cast<std::uint32_t>(
                            res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                    }
                    return res;
                }
                case s02a::VrmReg::kVMax: {
                    res = v->readVmax(rail);
                    if (res.error == 0) {
                        res.rawValue = static_cast<std::uint32_t>(
                            res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                    }
                    return res;
                }
                default:
                    break;
                }
            }
            // Delegate PMBus telemetry & raw words directly to R8Vrm152c/R8Vrm1528
            // (already performs EC arbitration and exact Linear16/Linear11 scaling).
            return inner_->readWord(reg);
        }

        core::R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &res.resumeError);
        if (guard.acquireError() != 0) {
            res.error = guard.acquireError();
            return res;
        }
        res = inner_->readWord(reg);
        const int relRc = guard.release();
        if (res.resumeError == 0 && relRc != 0) res.resumeError = relRc;
        if (res.error == 0 && res.resumeError != 0) res.error = res.resumeError;
        if (res.error == 0 && res.scaledValue == 0.0) {
            res.scaledValue = static_cast<double>(res.rawValue);
        }
        return res;
    }

    core::R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override {
        core::R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        const core::R8VrmFamily fam = inner_->family();
        const unsigned rail = static_cast<unsigned>(loop_) + 1u;

        if (fam == core::R8VrmFamily::Vrm3701) {
            auto *v = static_cast<core::R8Vrm3701 *>(inner_.get());
            switch (reg) {
            case s02a::VrmReg::kTargetVcore: return v->writeVcore(rail, static_cast<int>(value));
            case s02a::VrmReg::kVOffset:     return v->writeOffset(rail, static_cast<int>(static_cast<std::int16_t>(value)));
            case s02a::VrmReg::kLoadline:    return v->writeLoadline(rail, static_cast<int>(value));
            case s02a::VrmReg::kOcpLimit:    return v->writeOcp(rail, static_cast<double>(value));
            default: break;
            }
        } else if (fam == core::R8VrmFamily::Vrm2825) {
            auto *v = static_cast<core::R8Vrm2825 *>(inner_.get());
            switch (reg) {
            case s02a::VrmReg::kTargetVcore: return v->writeVcore(rail, static_cast<int>(value));
            case s02a::VrmReg::kVOffset:     return v->writeOffset(rail, static_cast<int>(static_cast<std::int16_t>(value)));
            case s02a::VrmReg::kLoadline:    return v->writeLoadline(rail, static_cast<int>(value));
            case s02a::VrmReg::kOcpLimit:    return v->writeOcp(rail, static_cast<double>(value));
            case s02a::VrmReg::kVMin:        return v->writeVmin(static_cast<int>(value));
            case s02a::VrmReg::kVMax:        return v->writeVmax(static_cast<int>(value));
            default: break;
            }
        } else if (fam == core::R8VrmFamily::Vrm2901) {
            auto *v = static_cast<core::R8Vrm2901 *>(inner_.get());
            if (reg == s02a::VrmReg::kTargetVcore) {
                return v->writeVcore(rail, static_cast<int>(value));
            }
        } else if (fam == core::R8VrmFamily::Vrm2206) {
            return inner_->writeWord(reg, value);
        } else if (fam == core::R8VrmFamily::Vrm152c || fam == core::R8VrmFamily::Vrm1528) {
            auto *v = static_cast<core::R8Vrm152c *>(inner_.get());
            if (rail >= 1u && rail <= 2u) {
                switch (reg) {
                case s02a::VrmReg::kTargetVcore: return v->writeVcore(rail, static_cast<int>(value));
                case s02a::VrmReg::kVOffset:     return v->writeOffset(rail, static_cast<int>(static_cast<std::int16_t>(value)));
                case s02a::VrmReg::kLoadline:    return v->writeLoadline(rail, static_cast<int>(value));
                case s02a::VrmReg::kOcpLimit:    return v->writeOcp(rail, static_cast<double>(value));
                case s02a::VrmReg::kVMin:        return v->writeVmin(rail, static_cast<int>(value));
                case s02a::VrmReg::kVMax:        return v->writeVmax(rail, static_cast<int>(value));
                default: break;
                }
            }
            return inner_->writeWord(reg, value);
        }

        core::R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &res.resumeError);
        if (guard.acquireError() != 0) {
            res.error = guard.acquireError();
            return res;
        }
        res = inner_->writeWord(reg, value);
        const int relRc = guard.release();
        if (res.resumeError == 0 && relRc != 0) res.resumeError = relRc;
        if (res.error == 0 && res.resumeError != 0) res.error = res.resumeError;
        return res;
    }

    core::R8VrmTransferResult readDword(std::uint16_t reg) override {
        core::R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        if (reg > 0xffu && bus_ && inner_->family() == core::R8VrmFamily::Vrm1356) {
            core::R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &res.resumeError);
            if (guard.acquireError() != 0) {
                res.error = guard.acquireError();
                return res;
            }
            const std::uint8_t addr = inner_->address();
            int rc = bus_->writeWord(addr, 0xcdu, reg);
            std::uint8_t buf[4] = {0u, 0u, 0u, 0u};
            if (rc == 0) {
                const std::uint8_t cmdCe = 0xceu;
                rc = ecSmbus_ ? ecSmbus_->readSmbusBlock(addr, cmdCe, buf, 4u)
                              : bus_->readBlock(addr, &cmdCe, 1u, buf, 4u);
            }
            const int relRc = guard.release();
            res.error = (rc != 0) ? rc : relRc;
            if (res.error == 0) {
                res.rawValue = static_cast<std::uint32_t>(buf[0]) |
                               (static_cast<std::uint32_t>(buf[1]) << 8) |
                               (static_cast<std::uint32_t>(buf[2]) << 16) |
                               (static_cast<std::uint32_t>(buf[3]) << 24);
                res.scaledValue = static_cast<double>(res.rawValue);
            }
            return res;
        }
        return inner_->readDword(reg);
    }

    core::R8VrmTransferResult writeDword(std::uint16_t reg, std::uint32_t value) override {
        core::R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        if (reg > 0xffu && bus_ && inner_->family() == core::R8VrmFamily::Vrm1356) {
            core::R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &res.resumeError);
            if (guard.acquireError() != 0) {
                res.error = guard.acquireError();
                return res;
            }
            res.writeAttempted = true;
            const std::uint8_t addr = inner_->address();
            const std::uint8_t buf[4] = {
                static_cast<std::uint8_t>(value & 0xffu),
                static_cast<std::uint8_t>((value >> 8) & 0xffu),
                static_cast<std::uint8_t>((value >> 16) & 0xffu),
                static_cast<std::uint8_t>((value >> 24) & 0xffu)
            };
            int rc = bus_->writeWord(addr, 0xcdu, reg);
            if (rc == 0) {
                const std::uint8_t cmdCe = 0xceu;
                rc = ecSmbus_ ? ecSmbus_->writeSmbusBlock(addr, cmdCe, buf, 4u)
                              : bus_->writeBlock(addr, &cmdCe, 1u, buf, 4u);
            }
            const int relRc = guard.release();
            res.error = (rc != 0) ? rc : relRc;
            if (res.error == 0) res.rawValue = value;
            return res;
        }
        return inner_->writeDword(reg, value);
    }

    core::R8VrmTransferResult disableOcp(unsigned channel) override {
        core::R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        return inner_->disableOcp(channel);
    }

    core::R8VrmTransferResult writeSvidCmd(std::uint8_t page,
                                           std::uint8_t cmd,
                                           std::uint32_t data) override {
        core::R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        return inner_->writeSvidCmd(page, cmd, data);
    }

private:
    std::unique_ptr<core::R8VrmController> inner_;
    core::R8EcTransport *ec_;
    core::R8SmbusI2cTransport *bus_;
    core::R8EcSmbusTransport *ecSmbus_;
    bool usesEcArb_;
    std::uint8_t loop_;
};

std::unique_ptr<core::R8VrmController> createLiveVrm(
    core::R9LiveTransportBundle &bundle,
    std::uint16_t typeId,
    bool hasAddrOverride,
    std::uint8_t addrOverride,
    bool isStrixHalo,
    bool useMbSmb = false,
    core::R8ExecutionMode execMode = core::R8ExecutionMode::SafeHardwareWrite) {
    if (useMbSmb) {
        (void)core::ensureMbSmb(bundle);
    }
    const core::R8VrmFactoryDeps deps =
        bundle.makeVrmFactoryDeps(isStrixHalo, execMode);

    std::unique_ptr<core::R8VrmController> raw;
    core::R8SmbusI2cTransport *activeBus = bundle.ecSmbus.get();
    core::R8EcSmbusTransport *activeEcSmb = bundle.ecSmbusConcrete.get();
    bool usesEcArb = true;

    if (useMbSmb && bundle.mbSmb) {
        const std::uint8_t addr = hasAddrOverride ? addrOverride : 0x40u;
        raw.reset(new core::R8Vrm2308(
            core::R8Vrm2308BusMode::MbSmb, bundle.mbSmb.get(), nullptr, addr,
            execMode));
        activeBus = bundle.mbSmb.get();
        activeEcSmb = nullptr;
        usesEcArb = false;
    } else {
        raw = core::R8VrmFactory::createByTypeId(typeId, deps);
        if (!raw) {
            raw = core::R8VrmFactory::createByTypeId(core::R8VrmFactory::TypeVrm2308, deps);
        }
        if (typeId == core::R8VrmFactory::TypeVrm3701NvlI2c) {
            activeBus = bundle.nvlI2c.get();
            activeEcSmb = nullptr;
            usesEcArb = false;
        }
        if (raw && hasAddrOverride) {
            switch (raw->family()) {
            case core::R8VrmFamily::Vrm2308:
            case core::R8VrmFamily::Vrm3701:
                static_cast<core::R8Vrm2308 *>(raw.get())->setAddress(addrOverride);
                break;
            case core::R8VrmFamily::Vrm2825:
                static_cast<core::R8Vrm2825 *>(raw.get())->setAddress(addrOverride);
                break;
            case core::R8VrmFamily::Vrm2901:
                static_cast<core::R8Vrm2901 *>(raw.get())->setAddress(addrOverride);
                break;
            case core::R8VrmFamily::Vrm1356:
                static_cast<core::R8Vrm1356Svid *>(raw.get())->setAddress(addrOverride);
                break;
            case core::R8VrmFamily::Vrm152c:
            case core::R8VrmFamily::Vrm1528:
                static_cast<core::R8Vrm152c *>(raw.get())->setAddress(addrOverride);
                break;
            case core::R8VrmFamily::Vrm2206:
                static_cast<core::R8Vrm2206 *>(raw.get())->setAddress(addrOverride);
                break;
            default:
                break;
            }
        }
    }

    if (!raw) return std::unique_ptr<core::R8VrmController>();
    return std::unique_ptr<core::R8VrmController>(
        new D04LiveVrmAdapter(std::move(raw), bundle.ec.get(), activeBus, activeEcSmb, usesEcArb));
}

std::unique_ptr<core::R8VrmController> createLiveVrmOnAmdFchSmb(
    core::R8SmbusI2cTransport *fchSmb,
    std::uint8_t addr,
    core::R8ExecutionMode execMode = core::R8ExecutionMode::SafeHardwareWrite) {
    if (!fchSmb) return std::unique_ptr<core::R8VrmController>();
    std::unique_ptr<core::R8VrmController> raw(new core::R8Vrm2308(
        core::R8Vrm2308BusMode::MmioAmd, fchSmb, nullptr, addr,
        execMode));
    return std::unique_ptr<core::R8VrmController>(
        new D04LiveVrmAdapter(std::move(raw), nullptr, fchSmb, nullptr, false));
}

// ---------------------------------------------------------------------------
// JSON Serialization Helpers
// ---------------------------------------------------------------------------

std::string jsonStringArray(const std::vector<std::string> &items) {
    std::vector<std::string> encoded;
    encoded.reserve(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        encoded.push_back(quote(items[i]));
    }
    return array(encoded);
}

std::string serializeVrmSample(const s02a::VrmTelemetrySample &s,
                               s02a::S02aExecMode mode = s02a::S02aExecMode::SafeHardwareWrite) {
    const std::vector<std::string> disp = s02a::formatVrmTelemetryDisplay(s, mode);
    return object({
        {"name", quote(s.name)},
        {"vout_mv", number(s.voutMv)},
        {"iout_a", number(s.ioutA)},
        {"pout_w", number(s.poutW)},
        {"temp_c", number(s.tempC)},
        {"vin_mv", number(s.vinMv)},
        {"iin_a", number(s.iinA)},
        {"pin_w", number(s.pinW)},
        {"has_input_metrics", boolean(s.hasInputMetrics)},
        {"synthetic_input", boolean(s.syntheticInput)},
        {"display", jsonStringArray(disp)}
    });
}

std::string serializeFanSettings(const s02a::FanChannelSettings &c) {
    std::vector<std::string> tempSrc;
    tempSrc.reserve(3u);
    for (std::size_t i = 0; i < 3u; ++i) tempSrc.push_back(number(c.tempSrc[i]));
    std::vector<std::string> pwm;
    std::vector<std::string> temp;
    pwm.reserve(4u);
    temp.reserve(4u);
    for (std::size_t i = 0; i < 4u; ++i) {
        pwm.push_back(number(c.pwm[i]));
        temp.push_back(number(c.temp[i]));
    }
    return object({
        {"mode", number(c.mode)},
        {"manual_duty", number(c.manualDuty)},
        {"manual_duty_percent", number(s02a::fanSliderPercent(c.manualDuty, 255))},
        {"temp_src", array(tempSrc)},
        {"temp_comp_enable", boolean(c.tempCompEnable)},
        {"pwm", array(pwm)},
        {"temp", array(temp)},
        {"temp_tol", number(c.tempTol)},
        {"crit_tol", number(c.critTol)},
        {"crit_temp", number(c.critTemp)},
        {"step_up_time", number(c.stepUpTime)},
        {"step_up_speed_percent", number(s02a::fanStepSpeedPercent(c.stepUpTime))},
        {"step_up_val", number(c.stepUpVal)},
        {"step_down_time", number(c.stepDownTime)},
        {"step_down_speed_percent", number(s02a::fanStepSpeedPercent(c.stepDownTime))},
        {"step_down_val", number(c.stepDownVal)},
        {"crit_duty", number(c.critDuty)},
        {"crit_duty_enable", boolean(c.critDutyEnable)},
        {"smart_fan4_enable", boolean(c.smartFan4Enable)}
    });
}

std::string serializeFanTelemetry(const s02a::FanLiveTelemetry &t) {
    return object({
        {"duty_percent", number(t.dutyPercent)},
        {"rpm", number(t.rpm)},
        {"source_temp_c", number(t.sourceTempC)}
    });
}

std::string serializeFanCurve(const std::vector<s02a::FanCurvePoint> &pts) {
    std::vector<std::string> items;
    items.reserve(pts.size());
    for (std::size_t i = 0; i < pts.size(); ++i) {
        items.push_back(object({
            {"temp_c", number(pts[i].tempC)},
            {"duty_percent", number(pts[i].dutyPercent)}
        }));
    }
    return array(items);
}

int emitS02aFailure(std::ostream &out,
                    const std::string &command,
                    const std::string &subcommand,
                    const s02a::S02aStatus &st,
                    bool hardwareAccessed) {
    const int err = (st.error != 0) ? st.error : -EIO;
    const std::string msg = !st.detail.empty() ? st.detail : r9ErrnoMessage(err);
    Fields data;
    data.push_back(std::make_pair(std::string("subcommand"), quote(subcommand)));
    data.push_back(std::make_pair(std::string("hardware_accessed"), boolean(hardwareAccessed)));
    data.push_back(std::make_pair(std::string("resume_error"), number(st.resumeError)));
    if (!st.quirksTriggered.empty()) {
        data.push_back(std::make_pair(std::string("quirks"), jsonStringArray(st.quirksTriggered)));
    }
    return r9EmitEnvelope(out, command, 3, err, msg, data);
}

int runOfflineCapture(std::ostream &out,
                      const std::string &command,
                      const std::string &subcommand,
                      const std::string &capturePath,
                      const std::vector<std::string> &allowedActions,
                      bool readOnly) {
    std::string text;
    std::string errMsg;
    const int readRc = r9ReadCaptureFileText(capturePath, text, errMsg);
    if (readRc != 0) {
        return r9EmitEnvelope(out, command, 3, readRc, errMsg, {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    const core::BoardPanelResult res = core::decodeBoardPanelCapture(text);
    if (res.error != 0) {
        const std::string detail = !res.detail.empty() ? res.detail : r9ErrnoMessage(res.error);
        return r9EmitEnvelope(out, command, 3, res.error, detail, {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    bool actionMatched = allowedActions.empty();
    for (std::size_t i = 0; i < allowedActions.size(); ++i) {
        if (res.action == allowedActions[i]) {
            actionMatched = true;
            break;
        }
    }
    if (!actionMatched) {
        return r9EmitEnvelope(out, command, 3, -EINVAL,
                              "Capture action '" + res.action + "' does not match subcommand '" +
                                  subcommand + "'",
                              {
                                  {"subcommand", quote(subcommand)},
                                  {"offline", boolean(true)},
                                  {"hardware_accessed", boolean(false)},
                                  {"capture_action", quote(res.action)}
                              });
    }

    std::vector<std::string> fieldItems;
    fieldItems.reserve(res.fields.size());
    for (std::size_t i = 0; i < res.fields.size(); ++i) {
        const core::BoardPanelField &f = res.fields[i];
        fieldItems.push_back(object({
            {"control", quote(f.control)},
            {"label", quote(f.label)},
            {"raw", quote(f.raw)},
            {"display", quote(f.display)},
            {"visible", boolean(f.visible)}
        }));
    }

    return r9EmitEnvelope(out, command, 0, 0, "", {
        {"subcommand", quote(subcommand)},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"read_only", boolean(readOnly)},
        {"board", quote(res.board)},
        {"panel", quote(res.panel)},
        {"action", quote(res.action)},
        {"pci_vendor", quote(r9HexString(res.pciVendor, 2u))},
        {"detail", quote(res.detail)},
        {"fields", array(fieldItems)}
    });
}

// ===========================================================================
// Command 1: r9-vrm-monitor (Strictly ReadOnly)
// Subcommands: vrmread, vrmread-am5, vrmread-free, vrmread-ecram, vrmzenith
// ===========================================================================

int runVrmMonitor(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    const std::string cmd = args[0];
    if (args.size() < 2u) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Missing subcommand for r9-vrm-monitor (expected: vrmread, vrmread-am5, vrmread-free, vrmread-ecram, vrmzenith)",
                              {});
    }
    const std::string sub = args[1];

    // -----------------------------------------------------------------------
    // 1.1 vrmread
    // -----------------------------------------------------------------------
    if (sub == "vrmread") {
        R9CliOptions opts;
        std::string parseErr;
        const std::vector<std::string> flags = {
            "--json", "--adl", "--nvl", "--strix-halo", "--ecram", "--apply"
        };
        const std::vector<std::string> keys = {
            "--capture", "--vrm-code", "--vrm-type", "--vrm-addr", "--mobo", "--mode"
        };
        if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
        }
        if (!opts.positionals().empty()) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Unexpected positional argument: " + opts.positionals().front(),
                                  {{"subcommand", quote(sub)}});
        }
        if (opts.hasFlag("--apply")) {
            const s02a::S02aStatus rej = s02a::rejectReadOnlyVrmWrite("vrmread");
            return r9EmitEnvelope(out, cmd, 2, rej.error, rej.detail, {
                {"subcommand", quote(sub)},
                {"read_only", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        const std::string vrmType = opts.getString("--vrm-type", "auto");
        if (!isValidVrmTypeName(vrmType)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Invalid --vrm-type: " + vrmType,
                                  {{"subcommand", quote(sub)}});
        }
        const std::string modeStr = opts.getString("--mode", "safe");
        core::R8ExecutionMode r8Mode = core::R8ExecutionMode::SafeHardwareWrite;
        s02a::S02aExecMode s02aMode = s02a::S02aExecMode::SafeHardwareWrite;
        if (!parseExecutionMode(modeStr, r8Mode, s02aMode)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid --mode: " + modeStr + " (expected: safe or replay)",
                                  {{"subcommand", quote(sub)}});
        }
        std::uint64_t vrmCodeVal = 0;
        std::uint64_t vrmAddrVal = 0;
        if (!opts.getUInt64("--vrm-code", vrmCodeVal, parseErr, 0xffffu, false, 0u) ||
            !opts.getUInt64("--vrm-addr", vrmAddrVal, parseErr, 0xffu, false, 0u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
        }

        if (opts.hasValue("--capture")) {
            const std::vector<std::string> actions = {"vrmread"};
            return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, true);
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        std::string hwErr;
        const int acqRc = hw.acquire(bundle, &hwErr);
        if (acqRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
        if (isIntelOnlyVrmType(vrmType)) {
            const int guardRc = checkIntelLiveHostOrEmit(bundle, out, cmd, sub, "--vrm-type " + vrmType);
            if (guardRc != 0) return guardRc;
        }
        if (opts.hasFlag("--strix-halo")) {
            const int guardRc = checkAmdLiveHostOrEmit(bundle, out, cmd, sub, "flag '--strix-halo'");
            if (guardRc != 0) return guardRc;
        }

        bool isAdl = opts.hasFlag("--adl");
        int vrmCode = 0;
        if (opts.hasFlag("--ecram")) {
            vrmCode = 3;
            isAdl = true;
        } else if (opts.hasValue("--vrm-code")) {
            vrmCode = static_cast<int>(vrmCodeVal);
        } else if (vrmType != "auto") {
            vrmCode = defaultVrmCodeForTypeName(vrmType);
        } else {
            const bool amdHost = isAmdPciHost(bundle.lowLevel.get());
            core::R8VrmProbeContext pctx;
            pctx.isStrixHalo = opts.hasFlag("--strix-halo");
            pctx.isAmd = !opts.hasFlag("--nvl") && (amdHost || pctx.isStrixHalo);
            pctx.isNvl = opts.hasFlag("--nvl") || (!pctx.isStrixHalo && !amdHost);
            pctx.motherboardProduct = opts.getString("--mobo");
            const core::R8VrmCheckResult chk = core::checkVrm(
                *bundle.ec, *bundle.ecSmbus, pctx, bundle.ecPort.get());
            if (chk.error != 0) {
                return r9EmitEnvelope(out, cmd, 3, chk.error, r9ErrnoMessage(chk.error), {
                    {"subcommand", quote(sub)},
                    {"hardware_accessed", boolean(true)}
                });
            }
            vrmCode = static_cast<int>(chk.vrmCode);
        }

        s02a::VrmReadView view;
        s02a::S02aStatus st = view.init(vrmCode, isAdl, s02a::S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) {
            return emitS02aFailure(out, cmd, sub, st, true);
        }

        std::unique_ptr<core::R8VrmController> vrm;
        if (!view.usesAdlEcram()) {
            const std::uint16_t typeId = vrmTypeIdFromName(vrmType, vrmCode);
            vrm = createLiveVrm(bundle, typeId, opts.hasValue("--vrm-addr"),
                                static_cast<std::uint8_t>(vrmAddrVal),
                                opts.hasFlag("--strix-halo"), false, r8Mode);
            if (!vrm) {
                return r9EmitEnvelope(out, cmd, 3, -ENODEV, "Failed to instantiate VRM controller", {
                    {"subcommand", quote(sub)},
                    {"hardware_accessed", boolean(true)}
                });
            }
        }

        s02a::VrmTelemetrySample sample;
        st = view.poll(bundle.ec.get(), vrm.get(), sample);
        if (st.error != 0) {
            return emitS02aFailure(out, cmd, sub, st, true);
        }

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"read_only", boolean(true)},
            {"execution_mode", quote(executionModeName(r8Mode))},
            {"vrm_code", quote(r9HexString(static_cast<std::uint64_t>(vrmCode), 1u))},
            {"uses_adl_ecram", boolean(view.usesAdlEcram())},
            {"poll_interval_ms", number(s02a::VrmReadView::kPollIntervalMs)},
            {"sample", serializeVrmSample(sample, s02aMode)}
        });
    }

    // -----------------------------------------------------------------------
    // 1.2 vrmread-am5
    // -----------------------------------------------------------------------
    if (sub == "vrmread-am5") {
        R9CliOptions opts;
        std::string parseErr;
        const std::vector<std::string> flags = {"--json", "--apply"};
        const std::vector<std::string> keys = {
            "--capture", "--vrm-code", "--vrm-type", "--vrm-addr", "--vmisc-addr", "--vddio-addr", "--mode"
        };
        if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
        }
        if (!opts.positionals().empty()) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Unexpected positional argument: " + opts.positionals().front(),
                                  {{"subcommand", quote(sub)}});
        }
        if (opts.hasFlag("--apply")) {
            const s02a::S02aStatus rej = s02a::rejectReadOnlyVrmWrite("vrmread_am5");
            return r9EmitEnvelope(out, cmd, 2, rej.error, rej.detail, {
                {"subcommand", quote(sub)},
                {"read_only", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        const std::string vrmType = opts.getString("--vrm-type", "auto");
        if (!isValidVrmTypeName(vrmType)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Invalid --vrm-type: " + vrmType,
                                  {{"subcommand", quote(sub)}});
        }
        const std::string modeStr = opts.getString("--mode", "safe");
        core::R8ExecutionMode r8Mode = core::R8ExecutionMode::SafeHardwareWrite;
        s02a::S02aExecMode s02aMode = s02a::S02aExecMode::SafeHardwareWrite;
        if (!parseExecutionMode(modeStr, r8Mode, s02aMode)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid --mode: " + modeStr + " (expected: safe or replay)",
                                  {{"subcommand", quote(sub)}});
        }
        std::uint64_t vrmCodeVal = 0;
        std::uint64_t vrmAddrVal = 0;
        std::uint64_t vmiscAddrVal = 0;
        std::uint64_t vddioAddrVal = 0;
        if (!opts.getUInt64("--vrm-code", vrmCodeVal, parseErr, 0xffffu, false, 0u) ||
            !opts.getUInt64("--vrm-addr", vrmAddrVal, parseErr, 0xffu, false, 0u) ||
            !opts.getUInt64("--vmisc-addr", vmiscAddrVal, parseErr, 0xffu, false, 0u) ||
            !opts.getUInt64("--vddio-addr", vddioAddrVal, parseErr, 0xffu, false, 0u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
        }

        if (opts.hasValue("--capture")) {
            const std::vector<std::string> actions = {"vrmread-am5"};
            return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, true);
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        std::string hwErr;
        const int acqRc = hw.acquire(bundle, &hwErr);
        if (acqRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
        {
            const int guardRc = checkAmdLiveHostOrEmit(bundle, out, cmd, sub, "command 'vrmread-am5'");
            if (guardRc != 0) return guardRc;
        }
        if (isIntelOnlyVrmType(vrmType)) {
            const int guardRc = checkIntelLiveHostOrEmit(bundle, out, cmd, sub, "--vrm-type " + vrmType);
            if (guardRc != 0) return guardRc;
        }

        int vrmCode = 0;
        if (opts.hasValue("--vrm-code")) {
            vrmCode = static_cast<int>(vrmCodeVal);
        } else if (vrmType != "auto") {
            vrmCode = defaultVrmCodeForTypeName(vrmType);
        } else if (opts.hasValue("--vrm-addr")) {
            vrmCode = 0x0904;
        } else {
            core::R8VrmProbeContext pctx;
            pctx.isAmd = true;
            pctx.isNvl = false;
            const core::R8VrmCheckResult chk = core::checkVrm(
                *bundle.ec, *bundle.ecSmbus, pctx, bundle.ecPort.get());
            if (chk.error != 0) {
                return r9EmitEnvelope(out, cmd, 3, chk.error, r9ErrnoMessage(chk.error), {
                    {"subcommand", quote(sub)},
                    {"hardware_accessed", boolean(true)}
                });
            }
            if (chk.vrmCode != 0u) {
                vrmCode = static_cast<int>(chk.vrmCode);
            } else {
                const core::R8BusProbeStatus p80 = bundle.ecSmbus->probeAddress(0x80u);
                if (p80 == core::R8BusProbeStatus::BusError) {
                    return r9EmitEnvelope(out, cmd, 3, -EIO, "EC-SMB bus error probing AM5 primary VRM 0x80", {
                        {"subcommand", quote(sub)},
                        {"hardware_accessed", boolean(true)}
                    });
                }
                if (p80 == core::R8BusProbeStatus::Hit) vrmCode = 0x0904;
            }
        }

        core::R8SmbusI2cTransport *fchSmb = resolveAm5FchSmb(bundle);
        s02a::VrmReadAm5View view;
        s02a::S02aStatus st = view.init(vrmCode, bundle.ecSmbus.get(),
                                        fchSmb, bundle.ecSmbus.get(),
                                        s02a::S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) {
            return emitS02aFailure(out, cmd, sub, st, true);
        }

        const std::uint16_t primaryType = vrmTypeIdFromName(vrmType, vrmCode);
        std::unique_ptr<core::R8VrmController> primaryVrm = createLiveVrm(
            bundle, primaryType, opts.hasValue("--vrm-addr"),
            static_cast<std::uint8_t>(vrmAddrVal), false, false, r8Mode);

        std::unique_ptr<core::R8VrmController> vmiscVrm;
        if (opts.hasValue("--vmisc-addr") || view.vmiscModel() != 0u) {
            const std::uint8_t addr = opts.hasValue("--vmisc-addr")
                ? static_cast<std::uint8_t>(vmiscAddrVal)
                : ((view.vmiscModel() == 0x08f8u) ? 0xc2u : 0x1cu);
            vmiscVrm = createLiveVrm(bundle, core::R8VrmFactory::TypeVrm2308, true, addr, false, false, r8Mode);
        }

        std::unique_ptr<core::R8VrmController> vddioVrm;
        if (opts.hasValue("--vddio-addr") || view.vddioModel() != 0u) {
            const bool onFchSmb = !opts.hasValue("--vddio-addr") && (view.vddioModel() == 0x0788u);
            if (onFchSmb) {
                vddioVrm = createLiveVrmOnAmdFchSmb(fchSmb, 0x60u, r8Mode);
            } else {
                const std::uint8_t addr = opts.hasValue("--vddio-addr")
                    ? static_cast<std::uint8_t>(vddioAddrVal)
                    : 0xc0u;
                vddioVrm = createLiveVrm(bundle, core::R8VrmFactory::TypeVrm2308, true, addr, false, false, r8Mode);
            }
        }

        std::array<s02a::VrmTelemetrySample, 4> samples;
        st = view.poll(primaryVrm.get(), vmiscVrm.get(), vddioVrm.get(), samples);
        (void)view.close(s02a::S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) {
            return emitS02aFailure(out, cmd, sub, st, true);
        }

        std::vector<std::string> sampleJson;
        sampleJson.reserve(4u);
        for (std::size_t i = 0; i < 4u; ++i) {
            sampleJson.push_back(serializeVrmSample(samples[i], s02aMode));
        }

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"read_only", boolean(true)},
            {"execution_mode", quote(executionModeName(r8Mode))},
            {"vrm_code", quote(r9HexString(static_cast<std::uint64_t>(vrmCode), 1u))},
            {"vmisc_model", quote(r9HexString(view.vmiscModel(), 2u))},
            {"vddio_model", quote(r9HexString(view.vddioModel(), 2u))},
            {"poll_interval_ms", number(s02a::VrmReadAm5View::kPollIntervalMs)},
            {"samples", array(sampleJson)}
        });
    }

    // -----------------------------------------------------------------------
    // 1.3 vrmread-free
    // -----------------------------------------------------------------------
    if (sub == "vrmread-free") {
        R9CliOptions opts;
        std::string parseErr;
        const std::vector<std::string> flags = {
            "--json", "--four-loop", "--strix-halo", "--nvl", "--apply"
        };
        const std::vector<std::string> keys = {
            "--capture", "--vrm-code", "--vrm-type", "--vrm-addr", "--mobo", "--mode",
            "--channels", "--loops", "--names", "--models", "--addrs"
        };
        if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
        }
        if (!opts.positionals().empty()) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Unexpected positional argument: " + opts.positionals().front(),
                                  {{"subcommand", quote(sub)}});
        }
        if (opts.hasFlag("--apply")) {
            const s02a::S02aStatus rej = s02a::rejectReadOnlyVrmWrite("vrmread_free");
            return r9EmitEnvelope(out, cmd, 2, rej.error, rej.detail, {
                {"subcommand", quote(sub)},
                {"read_only", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        const std::string vrmType = opts.getString("--vrm-type", "auto");
        if (!isValidVrmTypeName(vrmType)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Invalid --vrm-type: " + vrmType,
                                  {{"subcommand", quote(sub)}});
        }
        const std::string modeStr = opts.getString("--mode", "safe");
        core::R8ExecutionMode r8Mode = core::R8ExecutionMode::SafeHardwareWrite;
        s02a::S02aExecMode s02aMode = s02a::S02aExecMode::SafeHardwareWrite;
        if (!parseExecutionMode(modeStr, r8Mode, s02aMode)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid --mode: " + modeStr + " (expected: safe or replay)",
                                  {{"subcommand", quote(sub)}});
        }
        std::uint64_t vrmCodeVal = 0;
        std::uint64_t vrmAddrVal = 0;
        std::uint64_t channelCountVal = 2u;
        if (!opts.getUInt64("--vrm-code", vrmCodeVal, parseErr, 0xffffu, false, 0u) ||
            !opts.getUInt64("--vrm-addr", vrmAddrVal, parseErr, 0xffu, false, 0u) ||
            !opts.getUInt64("--channels", channelCountVal, parseErr, 8u, false, 2u)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
        }
        if (opts.hasValue("--channels") && channelCountVal == 0u) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, "--channels must be between 1 and 8",
                                  {{"subcommand", quote(sub)}});
        }

        std::vector<std::uint8_t> loops;
        if (opts.hasValue("--loops")) {
            if (!parseCsvUInt8List(opts.getString("--loops"), 3u, loops, parseErr)) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
            }
        } else {
            for (std::size_t i = 0; i < static_cast<std::size_t>(channelCountVal); ++i) {
                loops.push_back(static_cast<std::uint8_t>(i % 4u));
            }
        }
        if (loops.empty() || loops.size() > 8u) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Channel count must be 1..8",
                                  {{"subcommand", quote(sub)}});
        }

        std::vector<std::string> names;
        if (opts.hasValue("--names")) {
            if (!parseCsvStrings(opts.getString("--names"), names, parseErr)) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
            }
            if (names.size() != loops.size()) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                      "--names count must match channel/loop count",
                                      {{"subcommand", quote(sub)}});
            }
        } else {
            names.reserve(loops.size());
            for (std::size_t i = 0; i < loops.size(); ++i) {
                names.push_back("Loop" + std::to_string(loops[i]));
            }
        }

        std::vector<std::uint16_t> models;
        if (opts.hasValue("--models")) {
            if (!parseCsvUInt16List(opts.getString("--models"), models, parseErr)) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
            }
            if (models.size() != loops.size()) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                      "--models count must match channel/loop count",
                                      {{"subcommand", quote(sub)}});
            }
        }

        std::vector<std::uint8_t> addrs;
        if (opts.hasValue("--addrs")) {
            if (!parseCsvUInt8List(opts.getString("--addrs"), 0xffu, addrs, parseErr)) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
            }
            if (addrs.size() != loops.size()) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                      "--addrs count must match channel/loop count",
                                      {{"subcommand", quote(sub)}});
            }
        }

        if (opts.hasValue("--capture")) {
            const std::vector<std::string> actions = {"vrmread-free"};
            return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, true);
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        std::string hwErr;
        const int acqRc = hw.acquire(bundle, &hwErr);
        if (acqRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }

        if (isIntelOnlyVrmType(vrmType)) {
            const int guardRc = checkIntelLiveHostOrEmit(bundle, out, cmd, sub, "--vrm-type " + vrmType);
            if (guardRc != 0) return guardRc;
        } else if (!models.empty()) {
            for (std::size_t i = 0; i < models.size(); ++i) {
                if (isIntelOnlyVrmModel(models[i])) {
                    const int guardRc = checkIntelLiveHostOrEmit(
                        bundle, out, cmd, sub, "--models " + r9HexString(models[i], 2u));
                    if (guardRc != 0) return guardRc;
                    break;
                }
            }
        }
        if (opts.hasFlag("--strix-halo")) {
            const int guardRc = checkAmdLiveHostOrEmit(bundle, out, cmd, sub, "flag '--strix-halo'");
            if (guardRc != 0) return guardRc;
        }

        int resolvedVrmCode = 0;
        bool hasResolvedVrmCode = false;
        if (models.empty()) {
            if (vrmType != "auto") {
                const std::uint16_t explicitModel = vrmTypeIdFromName(vrmType, 0x17);
                models.assign(loops.size(), explicitModel);
                resolvedVrmCode = opts.hasValue("--vrm-code")
                    ? static_cast<int>(vrmCodeVal)
                    : defaultVrmCodeForTypeName(vrmType);
                hasResolvedVrmCode = (resolvedVrmCode != 0);
            } else if (opts.hasValue("--vrm-code")) {
                resolvedVrmCode = static_cast<int>(vrmCodeVal);
                hasResolvedVrmCode = true;
                if (resolvedVrmCode == 0) {
                    if (opts.hasValue("--vrm-addr") || !addrs.empty()) {
                        models.assign(loops.size(), core::R8VrmFactory::TypeVrm2308);
                    } else {
                        return r9EmitEnvelope(
                            out, cmd, 3, -ENODEV,
                            "vrmread-free auto-probe missed (checkvrm()==0); specify --vrm-type or --models explicitly",
                            {
                                {"subcommand", quote(sub)},
                                {"hardware_accessed", boolean(true)},
                                {"vrm_code", quote("0x00")}
                            });
                    }
                } else {
                    models.assign(loops.size(), vrmTypeIdFromName("auto", resolvedVrmCode));
                }
            } else {
                const bool amdHost = isAmdPciHost(bundle.lowLevel.get());
                core::R8VrmProbeContext pctx;
                pctx.isStrixHalo = opts.hasFlag("--strix-halo");
                pctx.isAmd = !opts.hasFlag("--nvl") && (amdHost || pctx.isStrixHalo);
                pctx.isNvl = opts.hasFlag("--nvl") || (!pctx.isStrixHalo && !amdHost);
                pctx.motherboardProduct = opts.getString("--mobo");
                const core::R8VrmCheckResult chk = core::checkVrm(
                    *bundle.ec, *bundle.ecSmbus, pctx, bundle.ecPort.get());
                if (chk.error != 0) {
                    return r9EmitEnvelope(out, cmd, 3, chk.error, r9ErrnoMessage(chk.error), {
                        {"subcommand", quote(sub)},
                        {"hardware_accessed", boolean(true)}
                    });
                }
                resolvedVrmCode = static_cast<int>(chk.vrmCode);
                hasResolvedVrmCode = true;
                if (chk.vrmCode == 0x0fu &&
                    !opts.hasValue("--channels") && !opts.hasValue("--loops") &&
                    !opts.hasValue("--names") && !opts.hasValue("--models") &&
                    !opts.hasValue("--addrs") && !opts.hasValue("--vrm-addr")) {
                    // W790 auto-layout: probe secondary XDPE15284 @ 0xbc -> 4-rail
                    // {0x5f0,0x5f0,0x5f8,0x5f8} skipping absent 0xc4, else 2-rail {0x5f0,0x5f0}.
                    int bcResumeErr = 0;
                    core::R8EcArbitrationGuard bcGuard(bundle.ec.get(), &bcResumeErr);
                    if (bcGuard.acquireError() != 0) {
                        return r9EmitEnvelope(out, cmd, 3, bcGuard.acquireError(),
                                              r9ErrnoMessage(bcGuard.acquireError()), {
                            {"subcommand", quote(sub)},
                            {"hardware_accessed", boolean(true)}
                        });
                    }
                    core::R8BusStatus bcDiag;
                    const core::R8BusProbeStatus bcSt =
                        bundle.ecSmbus->probeAddress(0xbcu, &bcDiag);
                    const int bcRelRc = bcGuard.release();
                    if (bcResumeErr == 0 && bcRelRc != 0) bcResumeErr = bcRelRc;
                    if (bcSt == core::R8BusProbeStatus::BusError || bcResumeErr != 0) {
                        const int err = (bcSt == core::R8BusProbeStatus::BusError)
                                            ? (bcDiag.error != 0 ? bcDiag.error : -EIO)
                                            : bcResumeErr;
                        return r9EmitEnvelope(out, cmd, 3, err, r9ErrnoMessage(err), {
                            {"subcommand", quote(sub)},
                            {"hardware_accessed", boolean(true)}
                        });
                    }
                    if (bcSt == core::R8BusProbeStatus::Hit) {
                        models = {
                            core::R8VrmFactory::TypeVrm152c,
                            core::R8VrmFactory::TypeVrm152c,
                            core::R8VrmFactory::TypeVrm1528,
                            core::R8VrmFactory::TypeVrm1528
                        };
                        loops = {0u, 1u, 0u, 1u};
                        names = {"VCore_1.8V", "FIVRA_1.8V", "FAON_1.0v", "EHV_1.8v"};
                    } else {
                        models = {
                            core::R8VrmFactory::TypeVrm152c,
                            core::R8VrmFactory::TypeVrm152c
                        };
                        loops = {0u, 1u};
                        names = {"VCore_1.8V", "FIVRA_1.8V"};
                    }
                } else if (chk.vrmCode != 0u) {
                    const std::uint16_t detectedModel =
                        (chk.typeId == core::R8VrmFactory::TypeVrm2902)
                            ? core::R8VrmFactory::TypeVrm2901
                            : (chk.typeId != 0u ? chk.typeId
                                                : vrmTypeIdFromName("auto", resolvedVrmCode));
                    models.assign(loops.size(), detectedModel);
                } else if (opts.hasValue("--vrm-addr") || !addrs.empty()) {
                    models.assign(loops.size(), core::R8VrmFactory::TypeVrm2308);
                } else {
                    return r9EmitEnvelope(
                        out, cmd, 3, -ENODEV,
                        "vrmread-free auto-probe missed (checkvrm()==0); specify --vrm-type or --models explicitly",
                        {
                            {"subcommand", quote(sub)},
                            {"hardware_accessed", boolean(true)},
                            {"vrm_code", quote("0x00")}
                        });
                }
            }
        }

        bool use4Loop = opts.hasFlag("--four-loop");
        for (std::size_t i = 0; i < loops.size(); ++i) {
            if (loops[i] > 1u) use4Loop = true;
        }

        s02a::VrmReadFreeView view;
        if (use4Loop) {
            const std::vector<std::array<double, 7> > noRatios;
            view = s02a::VrmReadFreeView::fromRatios4Loop(models, names, loops, noRatios);
        } else {
            std::vector<bool> isLoop2;
            isLoop2.reserve(loops.size());
            for (std::size_t i = 0; i < loops.size(); ++i) isLoop2.push_back(loops[i] != 0u);
            if (!addrs.empty()) {
                const std::vector<std::array<double, 7> > noRatios;
                view = s02a::VrmReadFreeView::fromAddrs(models, names, isLoop2, addrs, noRatios);
            } else {
                view = s02a::VrmReadFreeView::fromDefaultRatios(models, names, isLoop2);
            }
        }

        std::vector<std::unique_ptr<core::R8VrmController> > owned;
        std::vector<core::R8VrmController *> ptrs;
        owned.reserve(loops.size());
        ptrs.reserve(loops.size());
        for (std::size_t i = 0; i < loops.size(); ++i) {
            const bool hasAddr = !addrs.empty() || opts.hasValue("--vrm-addr");
            const std::uint8_t addr = !addrs.empty() ? addrs[i] : static_cast<std::uint8_t>(vrmAddrVal);
            std::unique_ptr<core::R8VrmController> c = createLiveVrm(
                bundle, models[i], hasAddr, addr, opts.hasFlag("--strix-halo"), false, r8Mode);
            if (!c) {
                return r9EmitEnvelope(out, cmd, 3, -ENODEV, "Failed to create VRM channel controller", {
                    {"subcommand", quote(sub)},
                    {"hardware_accessed", boolean(true)}
                });
            }
            owned.push_back(std::move(c));
            ptrs.push_back(owned.back().get());
        }

        std::vector<s02a::VrmTelemetrySample> samples;
        const s02a::S02aStatus st = view.poll(ptrs, samples);
        if (st.error != 0) {
            return emitS02aFailure(out, cmd, sub, st, true);
        }

        std::vector<std::string> sampleJson;
        sampleJson.reserve(samples.size());
        for (std::size_t i = 0; i < samples.size(); ++i) {
            sampleJson.push_back(serializeVrmSample(samples[i], s02aMode));
        }

        std::vector<std::string> modelHex;
        modelHex.reserve(models.size());
        for (std::size_t i = 0; i < models.size(); ++i) {
            modelHex.push_back(r9HexString(models[i], 2u));
        }

        Fields data;
        data.push_back(std::make_pair(std::string("subcommand"), quote(sub)));
        data.push_back(std::make_pair(std::string("offline"), boolean(false)));
        data.push_back(std::make_pair(std::string("hardware_accessed"), boolean(true)));
        data.push_back(std::make_pair(std::string("read_only"), boolean(true)));
        data.push_back(std::make_pair(std::string("execution_mode"), quote(executionModeName(r8Mode))));
        if (hasResolvedVrmCode) {
            data.push_back(std::make_pair(
                std::string("vrm_code"),
                quote(r9HexString(static_cast<std::uint64_t>(resolvedVrmCode), 1u))));
        }
        data.push_back(std::make_pair(std::string("models"), jsonStringArray(modelHex)));
        data.push_back(std::make_pair(std::string("uses_4loop"), boolean(view.uses4LoopThread())));
        data.push_back(std::make_pair(std::string("channel_count"), number(static_cast<double>(samples.size()))));
        data.push_back(std::make_pair(std::string("poll_interval_ms"), number(s02a::VrmReadFreeView::kPollIntervalMs)));
        data.push_back(std::make_pair(std::string("samples"), array(sampleJson)));
        return r9EmitEnvelope(out, cmd, 0, 0, "", data);
    }

    // -----------------------------------------------------------------------
    // 1.4 vrmread-ecram
    // -----------------------------------------------------------------------
    if (sub == "vrmread-ecram") {
        R9CliOptions opts;
        std::string parseErr;
        const std::vector<std::string> flags = {"--json", "--apply"};
        const std::vector<std::string> keys = {"--capture", "--rails", "--names", "--mode"};
        if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
        }
        if (!opts.positionals().empty()) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Unexpected positional argument: " + opts.positionals().front(),
                                  {{"subcommand", quote(sub)}});
        }
        if (opts.hasFlag("--apply")) {
            const s02a::S02aStatus rej = s02a::rejectReadOnlyVrmWrite("vrmread_free_ecram");
            return r9EmitEnvelope(out, cmd, 2, rej.error, rej.detail, {
                {"subcommand", quote(sub)},
                {"read_only", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        const std::string modeStr = opts.getString("--mode", "safe");
        core::R8ExecutionMode r8Mode = core::R8ExecutionMode::SafeHardwareWrite;
        s02a::S02aExecMode s02aMode = s02a::S02aExecMode::SafeHardwareWrite;
        if (!parseExecutionMode(modeStr, r8Mode, s02aMode)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid --mode: " + modeStr + " (expected: safe or replay)",
                                  {{"subcommand", quote(sub)}});
        }

        std::vector<std::uint8_t> rails;
        if (opts.hasValue("--rails")) {
            if (!parseCsvUInt8List(opts.getString("--rails"), 0xffu, rails, parseErr)) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
            }
        } else {
            rails.push_back(0u);
            rails.push_back(1u);
        }

        std::vector<std::string> names;
        if (opts.hasValue("--names")) {
            if (!parseCsvStrings(opts.getString("--names"), names, parseErr)) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
            }
            if (names.size() != rails.size()) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                      "--names count must match --rails count",
                                      {{"subcommand", quote(sub)}});
            }
        } else {
            names.reserve(rails.size());
            for (std::size_t i = 0; i < rails.size(); ++i) {
                names.push_back("Rail" + std::to_string(rails[i]));
            }
        }

        if (opts.hasValue("--capture")) {
            const std::vector<std::string> actions = {"vrmread-free-ecram"};
            return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, true);
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        std::string hwErr;
        const int acqRc = hw.acquire(bundle, &hwErr);
        if (acqRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }

        int probeResumeErr = 0;
        const bool asp2206Detected = detectAsp2206ForEcram(bundle, &probeResumeErr);
        if (probeResumeErr != 0) {
            s02a::S02aStatus resumeFail;
            resumeFail.error = probeResumeErr;
            resumeFail.resumeError = probeResumeErr;
            resumeFail.detail = "EC arbitration resume failed during ASP2206 EC-RAM detection";
            return emitS02aFailure(out, cmd, sub, resumeFail, true);
        }

        s02a::W790EcramWrapHint w790Hint;
        if (!asp2206Detected) {
            int w790ResumeErr = 0;
            (void)detectW790Vrm152cForEcram(bundle, w790Hint, &w790ResumeErr);
            if (w790ResumeErr != 0) {
                s02a::S02aStatus resumeFail;
                resumeFail.error = w790ResumeErr;
                resumeFail.resumeError = w790ResumeErr;
                resumeFail.detail = "EC arbitration resume failed during W790 EC-RAM PMBus probe";
                return emitS02aFailure(out, cmd, sub, resumeFail, true);
            }
        }

        s02a::VrmReadFreeEcramView view(rails, names);
        std::vector<s02a::VrmTelemetrySample> samples;
        const s02a::S02aStatus st = view.poll(*bundle.ec, samples, s02aMode, asp2206Detected, w790Hint);
        if (st.error != 0) {
            return emitS02aFailure(out, cmd, sub, st, true);
        }

        std::vector<std::string> sampleJson;
        sampleJson.reserve(samples.size());
        for (std::size_t i = 0; i < samples.size(); ++i) {
            sampleJson.push_back(serializeVrmSample(samples[i], s02aMode));
        }

        Fields data;
        data.push_back(std::make_pair(std::string("subcommand"), quote(sub)));
        data.push_back(std::make_pair(std::string("offline"), boolean(false)));
        data.push_back(std::make_pair(std::string("hardware_accessed"), boolean(true)));
        data.push_back(std::make_pair(std::string("read_only"), boolean(true)));
        data.push_back(std::make_pair(std::string("execution_mode"), quote(executionModeName(r8Mode))));
        data.push_back(std::make_pair(
            std::string("asp2206_ecram_pout_unwrap"),
            boolean(asp2206Detected && s02aMode == s02a::S02aExecMode::SafeHardwareWrite)));
        data.push_back(std::make_pair(
            std::string("w790_ecram_pmbus_unwrap"),
            boolean(w790Hint.active && s02aMode == s02a::S02aExecMode::SafeHardwareWrite)));
        if (!st.quirksTriggered.empty()) {
            data.push_back(std::make_pair(std::string("quirks"), jsonStringArray(st.quirksTriggered)));
        }
        data.push_back(std::make_pair(std::string("rail_count"), number(static_cast<double>(samples.size()))));
        data.push_back(std::make_pair(std::string("samples"), array(sampleJson)));
        return r9EmitEnvelope(out, cmd, 0, 0, "", data);
    }

    // -----------------------------------------------------------------------
    // 1.5 vrmzenith
    // -----------------------------------------------------------------------
    if (sub == "vrmzenith") {
        R9CliOptions opts;
        std::string parseErr;
        const std::vector<std::string> flags = {"--json", "--apply"};
        const std::vector<std::string> keys = {
            "--capture", "--vrm-type", "--core-addr", "--soc-addr"
        };
        if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
        }
        if (!opts.positionals().empty()) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Unexpected positional argument: " + opts.positionals().front(),
                                  {{"subcommand", quote(sub)}});
        }
        if (opts.hasFlag("--apply")) {
            const s02a::S02aStatus rej = s02a::rejectReadOnlyVrmWrite("vrmzenith");
            return r9EmitEnvelope(out, cmd, 2, rej.error, rej.detail, {
                {"subcommand", quote(sub)},
                {"read_only", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        const std::string vrmType = opts.getString("--vrm-type", "vrm2308");
        if (!isValidVrmTypeName(vrmType)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Invalid --vrm-type: " + vrmType,
                                  {{"subcommand", quote(sub)}});
        }
        std::uint64_t coreAddrVal = 0;
        std::uint64_t socAddrVal = s02a::VrmZenithView::kSocAddress;
        if (!opts.getUInt64("--core-addr", coreAddrVal, parseErr, 0xffu, false, 0u) ||
            !opts.getUInt64("--soc-addr", socAddrVal, parseErr, 0xffu, false, s02a::VrmZenithView::kSocAddress)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
        }

        if (opts.hasValue("--capture")) {
            const std::vector<std::string> actions = {"vrmzenith"};
            return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, true);
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        std::string hwErr;
        const int acqRc = hw.acquire(bundle, &hwErr);
        if (acqRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
        {
            const int guardRc = checkAmdLiveHostOrEmit(bundle, out, cmd, sub, "command 'vrmzenith'");
            if (guardRc != 0) return guardRc;
        }
        if (isIntelOnlyVrmType(vrmType)) {
            const int guardRc = checkIntelLiveHostOrEmit(bundle, out, cmd, sub, "--vrm-type " + vrmType);
            if (guardRc != 0) return guardRc;
        }

        const std::uint16_t typeId = vrmTypeIdFromName(vrmType, 0x0904);
        std::unique_ptr<core::R8VrmController> coreVrm = createLiveVrm(
            bundle, typeId, opts.hasValue("--core-addr"),
            static_cast<std::uint8_t>(coreAddrVal), false);
        std::unique_ptr<core::R8VrmController> socVrm = createLiveVrm(
            bundle, typeId, true, static_cast<std::uint8_t>(socAddrVal), false);
        if (!coreVrm || !socVrm) {
            return r9EmitEnvelope(out, cmd, 3, -ENODEV, "Failed to create Zenith VRM controllers", {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(true)}
            });
        }

        s02a::VrmZenithView view;
        std::array<s02a::VrmTelemetrySample, 2> samples;
        const s02a::S02aStatus st = view.poll(*coreVrm, *socVrm, samples);
        if (st.error != 0) {
            return emitS02aFailure(out, cmd, sub, st, true);
        }

        std::vector<std::string> sampleJson;
        sampleJson.push_back(serializeVrmSample(samples[0]));
        sampleJson.push_back(serializeVrmSample(samples[1]));

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"read_only", boolean(true)},
            {"soc_address", quote(r9HexString(socAddrVal, 1u))},
            {"poll_interval_ms", number(s02a::VrmZenithView::kPollIntervalMs)},
            {"samples", array(sampleJson)}
        });
    }

    return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                          "Unknown r9-vrm-monitor subcommand: " + sub,
                          {{"subcommand", quote(sub)}});
}

// ===========================================================================
// Command 2: r9-board-vrm (ExplicitApplyConfirm)
// Subcommands: asusvrm, vclamp, vlatch, dos, heavy-dos, ring-dos, dyn-edc,
//              fan-read, fan-apply, adl-mb, arl-mb, nvl-mb
// ===========================================================================

int runBoardVrmAsusVrm(const std::string &cmd,
                       const std::vector<std::string> &args,
                       std::ostream &out,
                       const BackendFactory &factory) {
    const std::string sub = "asusvrm";
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--amd", "--intel", "--ayw-oc", "--disable-ocp", "--max-zenith-ocp"
    };
    const std::vector<std::string> keys = {
        "--capture", "--vrm-code", "--vrm-type", "--vrm-addr", "--mobo",
        "--vcore-mv", "--loadline", "--dram-ab-mv", "--dram-cd-mv"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }
    if (opts.hasFlag("--amd") && opts.hasFlag("--intel")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Conflicting flags: --amd and --intel",
                              {{"subcommand", quote(sub)}});
    }

    const std::string vrmType = opts.getString("--vrm-type", "auto");
    if (!isValidVrmTypeName(vrmType)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Invalid --vrm-type: " + vrmType,
                              {{"subcommand", quote(sub)}});
    }
    std::uint64_t vrmCodeVal = 0;
    std::uint64_t vrmAddrVal = 0;
    double vcoreMv = 0.0;
    std::int64_t dramAbMv = 0;
    std::int64_t dramCdMv = 0;
    if (!opts.getUInt64("--vrm-code", vrmCodeVal, parseErr, 0xffffu, false, 0u) ||
        !opts.getUInt64("--vrm-addr", vrmAddrVal, parseErr, 0xffu, false, 0u) ||
        !opts.getDouble("--vcore-mv", vcoreMv, parseErr, 0.0, 65535.0, false, 0.0) ||
        !opts.getInt64("--dram-ab-mv", dramAbMv, parseErr, 245, 2220, false, 0) ||
        !opts.getInt64("--dram-cd-mv", dramCdMv, parseErr, 245, 2220, false, 0)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }

    const bool hasWrite = opts.hasValue("--vcore-mv") || opts.hasValue("--loadline") ||
                          opts.hasValue("--dram-ab-mv") || opts.hasValue("--dram-cd-mv") ||
                          opts.hasFlag("--disable-ocp") || opts.hasFlag("--max-zenith-ocp");

    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply") || hasWrite) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Cannot combine --capture with live write or --apply options",
                                  {{"subcommand", quote(sub)}});
        }
        const std::vector<std::string> actions = {"asusvrm"};
        return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, false);
    }

    if (hasWrite) {
        std::string gateErr;
        if (r9RequireApplyFlag(opts, "r9-board-vrm asusvrm write", gateErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, gateErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else if (opts.hasFlag("--apply")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "--apply requires at least one write option (--vcore-mv, --loadline, --disable-ocp, --dram-ab-mv, --dram-cd-mv, --max-zenith-ocp)",
                              {{"subcommand", quote(sub)}});
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int acqRc = hw.acquire(bundle, &hwErr);
    if (acqRc != 0) {
        return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(false)}
        });
    }
    if (isIntelOnlyVrmType(vrmType)) {
        const int guardRc = checkIntelLiveHostOrEmit(bundle, out, cmd, sub, "--vrm-type " + vrmType);
        if (guardRc != 0) return guardRc;
    }

    const bool isAmd = opts.hasFlag("--amd")
                           ? true
                           : (opts.hasFlag("--intel")
                                  ? false
                                  : isAmdPciHost(bundle.lowLevel.get()));

    const std::string mobo = opts.getString("--mobo");
    int vrmCode = 0;
    if (opts.hasValue("--vrm-code")) {
        vrmCode = static_cast<int>(vrmCodeVal);
    } else if (vrmType != "auto") {
        vrmCode = defaultVrmCodeForTypeName(vrmType);
    } else {
        core::R8VrmProbeContext pctx;
        pctx.isAmd = isAmd;
        pctx.isNvl = !isAmd;
        pctx.motherboardProduct = mobo;
        const core::R8VrmCheckResult chk = core::checkVrm(
            *bundle.ec, *bundle.ecSmbus, pctx, bundle.ecPort.get());
        if (chk.error != 0) {
            return r9EmitEnvelope(out, cmd, 3, chk.error, r9ErrnoMessage(chk.error), {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(true)}
            });
        }
        vrmCode = static_cast<int>(chk.vrmCode);
    }

    s02a::AsusVrmController ctrl;
    s02a::S02aStatus st = ctrl.init(vrmCode, mobo, isAmd, opts.hasFlag("--ayw-oc"),
                                    s02a::S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        return emitS02aFailure(out, cmd, sub, st, true);
    }

    const bool ecOnlyVcore = (ctrl.state().vrmCode == 1 && !ctrl.state().isMaximus) ||
                             (ctrl.state().vrmCode == 2);
    std::unique_ptr<core::R8VrmController> vrm;
    if (!ecOnlyVcore || opts.hasValue("--loadline") || opts.hasFlag("--disable-ocp")) {
        const std::uint16_t typeId = vrmTypeIdFromName(vrmType, ctrl.state().vrmCode);
        vrm = createLiveVrm(bundle, typeId, opts.hasValue("--vrm-addr"),
                            static_cast<std::uint8_t>(vrmAddrVal), false);
    }

    if (!hasWrite) {
        double readMv = 0.0;
        st = ctrl.readVcoreMv(bundle.ec.get(), vrm.get(), readMv);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        Fields data;
        data.push_back(std::make_pair(std::string("subcommand"), quote(sub)));
        data.push_back(std::make_pair(std::string("offline"), boolean(false)));
        data.push_back(std::make_pair(std::string("hardware_accessed"), boolean(true)));
        data.push_back(std::make_pair(std::string("applied"), boolean(false)));
        data.push_back(std::make_pair(std::string("vrm_code"), quote(r9HexString(static_cast<std::uint64_t>(ctrl.state().vrmCode), 1u))));
        data.push_back(std::make_pair(std::string("is_amd"), boolean(ctrl.state().isAmd)));
        data.push_back(std::make_pair(std::string("is_maximus"), boolean(ctrl.state().isMaximus)));
        data.push_back(std::make_pair(std::string("zenith_controls_visible"), boolean(ctrl.state().zenithControlsVisible)));
        data.push_back(std::make_pair(std::string("vcore_mv"), number(readMv)));

        if (ctrl.state().zenithControlsVisible) {
            int abMv = 0;
            int cdMv = 0;
            const s02a::S02aStatus sAb = s02a::Vrm1103::readVoltageMv(*bundle.ecSmbus, s02a::Vrm1103::kAddrDramAb, abMv);
            if (sAb.error != 0) return emitS02aFailure(out, cmd, sub, sAb, true);
            const s02a::S02aStatus sCd = s02a::Vrm1103::readVoltageMv(*bundle.ecSmbus, s02a::Vrm1103::kAddrDramCd, cdMv);
            if (sCd.error != 0) return emitS02aFailure(out, cmd, sub, sCd, true);
            data.push_back(std::make_pair(std::string("dram_ab_mv"), number(abMv)));
            data.push_back(std::make_pair(std::string("dram_cd_mv"), number(cdMv)));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", data);
    }

    std::vector<std::string> ops;
    if (opts.hasValue("--vcore-mv")) {
        st = ctrl.writeVcoreMv(bundle.ec.get(), vrm.get(), vcoreMv);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
        ops.push_back("vcore_mv");
    }
    if (opts.hasValue("--loadline")) {
        st = ctrl.applyLoadline(vrm.get(), opts.getString("--loadline"));
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
        ops.push_back("loadline");
    }
    if (opts.hasFlag("--disable-ocp")) {
        st = ctrl.disableOcp(vrm.get());
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
        ops.push_back("disable_ocp");
    }
    if (opts.hasValue("--dram-ab-mv")) {
        st = ctrl.applyZenithDramAb(*bundle.ecSmbus, static_cast<int>(dramAbMv),
                                    s02a::S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
        ops.push_back("dram_ab_mv");
    }
    if (opts.hasValue("--dram-cd-mv")) {
        st = ctrl.applyZenithDramCd(*bundle.ecSmbus, static_cast<int>(dramCdMv),
                                    s02a::S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
        ops.push_back("dram_cd_mv");
    }
    if (opts.hasFlag("--max-zenith-ocp")) {
        st = ctrl.maxZenithAbcdOcp(*bundle.ecSmbus);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
        ops.push_back("max_zenith_ocp");
    }

    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(true)},
        {"vrm_code", quote(r9HexString(static_cast<std::uint64_t>(ctrl.state().vrmCode), 1u))},
        {"operations", jsonStringArray(ops)}
    });
}

int runBoardVrmVClamp(const std::string &cmd,
                      const std::vector<std::string> &args,
                      std::ostream &out,
                      const BackendFactory &factory) {
    const std::string sub = "vclamp";
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--amd", "--intel", "--arl", "--dynamic"
    };
    const std::vector<std::string> keys = {
        "--capture", "--bank1-base", "--cpu", "--hwm-port",
        "--vmin-mv", "--vmax-mv", "--co-mitigator-mv", "--enable",
        "--ceil-low-mv", "--ceil-high-mv", "--ceil-cold-c", "--ceil-hot-c",
        "--floor-low-mv", "--floor-high-mv", "--floor-cold-c", "--floor-hot-c"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    const bool hasAmdFlag = opts.hasFlag("--amd");
    const bool hasIntelFlag = opts.hasFlag("--intel");
    const bool isArl = opts.hasFlag("--arl");
    if (hasAmdFlag && hasIntelFlag) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Conflicting flags: --amd and --intel",
                              {{"subcommand", quote(sub)}});
    }
    if (hasAmdFlag && isArl) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Conflicting flags: --amd and --arl",
                              {{"subcommand", quote(sub)}});
    }

    const double maxMv = isArl ? 16383.75 : (65535.0 * 6.25);
    const bool hasBank1Base = opts.hasValue("--bank1-base");
    std::uint64_t bank1BaseVal = isArl ? 0x00u : 0x12u;
    std::uint64_t cpuVal = 0u;
    std::uint64_t hwmPortVal = 0u;
    double vminMv = 0.0, vmaxMv = 0.0, coMv = 0.0;
    double ceilLowMv = 0.0, ceilHighMv = 0.0, floorLowMv = 0.0, floorHighMv = 0.0;
    std::uint64_t ceilColdC = 0u, ceilHotC = 0u, floorColdC = 0u, floorHotC = 0u;
    bool enableVal = false;

    if (!opts.getUInt64("--bank1-base", bank1BaseVal, parseErr, 0xffu, false, isArl ? 0x00u : 0x12u) ||
        !opts.getUInt64("--cpu", cpuVal, parseErr, 1023u, false, 0u) ||
        !opts.getUInt64("--hwm-port", hwmPortVal, parseErr, 0xffffu, false, 0u) ||
        !opts.getDouble("--vmin-mv", vminMv, parseErr, 0.0, maxMv, false, 0.0) ||
        !opts.getDouble("--vmax-mv", vmaxMv, parseErr, 0.0, maxMv, false, 0.0) ||
        !opts.getDouble("--co-mitigator-mv", coMv, parseErr, 0.0, maxMv, false, 0.0) ||
        !opts.getDouble("--ceil-low-mv", ceilLowMv, parseErr, 0.0, maxMv, false, 0.0) ||
        !opts.getDouble("--ceil-high-mv", ceilHighMv, parseErr, 0.0, maxMv, false, 0.0) ||
        !opts.getDouble("--floor-low-mv", floorLowMv, parseErr, 0.0, maxMv, false, 0.0) ||
        !opts.getDouble("--floor-high-mv", floorHighMv, parseErr, 0.0, maxMv, false, 0.0) ||
        !opts.getUInt64("--ceil-cold-c", ceilColdC, parseErr, 0xffu, false, 0u) ||
        !opts.getUInt64("--ceil-hot-c", ceilHotC, parseErr, 0xffu, false, 0u) ||
        !opts.getUInt64("--floor-cold-c", floorColdC, parseErr, 0xffu, false, 0u) ||
        !opts.getUInt64("--floor-hot-c", floorHotC, parseErr, 0xffu, false, 0u) ||
        !opts.getBool("--enable", enableVal, parseErr, false, false)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }

    const bool hasStaticOnlyWrite = opts.hasValue("--vmin-mv") || opts.hasValue("--vmax-mv");
    const bool hasCoMitigator = opts.hasValue("--co-mitigator-mv");
    if (hasCoMitigator && (hasIntelFlag || isArl)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "--co-mitigator-mv requires --amd (not supported with --intel or --arl)",
                              {{"subcommand", quote(sub)}});
    }
    const bool hasDynWrite = opts.hasValue("--ceil-low-mv") || opts.hasValue("--ceil-high-mv") ||
                             opts.hasValue("--ceil-cold-c") || opts.hasValue("--ceil-hot-c") ||
                             opts.hasValue("--floor-low-mv") || opts.hasValue("--floor-high-mv") ||
                             opts.hasValue("--floor-cold-c") || opts.hasValue("--floor-hot-c");
    if (hasStaticOnlyWrite && hasDynWrite) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Cannot combine static and dynamic VClamp write options in one call",
                              {{"subcommand", quote(sub)}});
    }
    const bool isDynamic = opts.hasFlag("--dynamic") || hasDynWrite;
    const bool hasWrite = hasStaticOnlyWrite || hasCoMitigator || hasDynWrite || opts.hasValue("--enable");

    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply") || hasWrite) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Cannot combine --capture with live write or --apply options",
                                  {{"subcommand", quote(sub)}});
        }
        const std::vector<std::string> actions = {"v-clamp2", "v-clamp3"};
        return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, false);
    }

    if (hasWrite) {
        std::string gateErr;
        if (r9RequireApplyFlag(opts, "r9-board-vrm vclamp write", gateErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, gateErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else if (opts.hasFlag("--apply")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "--apply requires at least one VClamp write option",
                              {{"subcommand", quote(sub)}});
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int acqRc = hw.acquire(bundle, &hwErr);
    if (acqRc != 0) {
        return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(false)}
        });
    }

    const bool isAmd = hasAmdFlag
                           ? true
                           : ((hasIntelFlag || isArl)
                                  ? false
                                  : isAmdPciHost(bundle.lowLevel.get()));
    const bool isAmdAutoDetected = !hasAmdFlag && !hasIntelFlag && !isArl && isAmd;
    if (hasCoMitigator && !isAmd) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "--co-mitigator-mv requires --amd",
                              {
                                  {"subcommand", quote(sub)},
                                  {"hardware_accessed", boolean(false)}
                              });
    }
    if (isDynamic && !hasBank1Base) {
        bank1BaseVal = isAmd ? 0x12u : 0x00u;
    }

    if (!hasWrite) {
        if (isDynamic) {
            s02a::VClampDynamicConfig cfg;
            const s02a::S02aStatus st = s02a::readVClampDynamic(
                *bundle.ec, isArl, static_cast<std::uint8_t>(bank1BaseVal), cfg);
            if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

            return r9EmitEnvelope(out, cmd, 0, 0, "", {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"applied", boolean(false)},
                {"mode", quote("dynamic")},
                {"is_amd", boolean(isAmd)},
                {"is_amd_auto_detected", boolean(isAmdAutoDetected)},
                {"is_arl_vclamp3", boolean(cfg.isArlVClamp3)},
                {"bank1_base", quote(r9HexString(cfg.bank1Base, 1u))},
                {"ceil_low_mv", number(cfg.ceilLowMv)},
                {"ceil_high_mv", number(cfg.ceilHighMv)},
                {"ceil_cold_c", number(cfg.ceilColdC)},
                {"ceil_hot_c", number(cfg.ceilHotC)},
                {"floor_low_mv", number(cfg.floorLowMv)},
                {"floor_high_mv", number(cfg.floorHighMv)},
                {"floor_cold_c", number(cfg.floorColdC)},
                {"floor_hot_c", number(cfg.floorHotC)},
                {"enable_dynamic", boolean(cfg.enableDynamic)}
            });
        }

        s02a::VClampStaticConfig cfg;
        const s02a::S02aStatus st = s02a::readVClampStatic(*bundle.ec, isAmd, isArl, cfg);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        Fields data;
        data.push_back(std::make_pair(std::string("subcommand"), quote(sub)));
        data.push_back(std::make_pair(std::string("offline"), boolean(false)));
        data.push_back(std::make_pair(std::string("hardware_accessed"), boolean(true)));
        data.push_back(std::make_pair(std::string("applied"), boolean(false)));
        data.push_back(std::make_pair(std::string("mode"), quote("static")));
        data.push_back(std::make_pair(std::string("is_amd"), boolean(cfg.isAmd)));
        data.push_back(std::make_pair(std::string("is_amd_auto_detected"), boolean(isAmdAutoDetected)));
        data.push_back(std::make_pair(std::string("is_arl_vclamp3"), boolean(cfg.isArlVClamp3)));
        data.push_back(std::make_pair(std::string("vmin_mv"), number(cfg.vminMv)));
        data.push_back(std::make_pair(std::string("vmax_mv"), number(cfg.vmaxMv)));
        if (cfg.hasCoMitigator) {
            data.push_back(std::make_pair(std::string("co_mitigator_mv"), number(cfg.coMitigatorMv)));
        }
        data.push_back(std::make_pair(std::string("enable_static"), boolean(cfg.enableStatic)));
        if (opts.hasValue("--cpu") && !isAmd) {
            int pkgTemp = 0;
            const s02a::S02aStatus ts = s02a::readIntelPkgTempC(
                *bundle.lowLevel, static_cast<unsigned>(cpuVal), pkgTemp);
            if (ts.error != 0) return emitS02aFailure(out, cmd, sub, ts, true);
            data.push_back(std::make_pair(std::string("intel_pkg_temp_c"), number(pkgTemp)));
        }
        if (opts.hasValue("--hwm-port") && isAmd) {
            int tsi0Temp = 0;
            const s02a::S02aStatus ts = s02a::readAmdTsi0TempC(
                *bundle.lowLevel, static_cast<std::uint16_t>(hwmPortVal), tsi0Temp);
            if (ts.error != 0) return emitS02aFailure(out, cmd, sub, ts, true);
            data.push_back(std::make_pair(std::string("amd_tsi0_temp_c"), number(tsi0Temp)));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", data);
    }

    if (isDynamic) {
        s02a::VClampDynamicConfig cfg;
        s02a::S02aStatus st = s02a::readVClampDynamic(
            *bundle.ec, isArl, static_cast<std::uint8_t>(bank1BaseVal), cfg);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        if (opts.hasValue("--ceil-low-mv"))   cfg.ceilLowMv = ceilLowMv;
        if (opts.hasValue("--ceil-high-mv"))  cfg.ceilHighMv = ceilHighMv;
        if (opts.hasValue("--ceil-cold-c"))   cfg.ceilColdC = static_cast<std::uint8_t>(ceilColdC);
        if (opts.hasValue("--ceil-hot-c"))    cfg.ceilHotC = static_cast<std::uint8_t>(ceilHotC);
        if (opts.hasValue("--floor-low-mv"))  cfg.floorLowMv = floorLowMv;
        if (opts.hasValue("--floor-high-mv")) cfg.floorHighMv = floorHighMv;
        if (opts.hasValue("--floor-cold-c"))  cfg.floorColdC = static_cast<std::uint8_t>(floorColdC);
        if (opts.hasValue("--floor-hot-c"))   cfg.floorHotC = static_cast<std::uint8_t>(floorHotC);
        if (opts.hasValue("--enable"))        cfg.enableDynamic = enableVal;
        if (hasCoMitigator && isAmd && !isArl) {
            cfg.writeCoMitigator = true;
            cfg.coMitigatorMv = coMv;
        }

        st = s02a::applyVClampDynamic(*bundle.ec, cfg, s02a::S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        Fields data;
        data.push_back(std::make_pair(std::string("subcommand"), quote(sub)));
        data.push_back(std::make_pair(std::string("offline"), boolean(false)));
        data.push_back(std::make_pair(std::string("hardware_accessed"), boolean(true)));
        data.push_back(std::make_pair(std::string("applied"), boolean(true)));
        data.push_back(std::make_pair(std::string("mode"), quote("dynamic")));
        data.push_back(std::make_pair(std::string("is_amd"), boolean(isAmd)));
        data.push_back(std::make_pair(std::string("is_amd_auto_detected"), boolean(isAmdAutoDetected)));
        data.push_back(std::make_pair(std::string("is_arl_vclamp3"), boolean(cfg.isArlVClamp3)));
        data.push_back(std::make_pair(std::string("bank1_base"), quote(r9HexString(cfg.bank1Base, 1u))));
        data.push_back(std::make_pair(std::string("enable_dynamic"), boolean(cfg.enableDynamic)));
        if (cfg.writeCoMitigator) {
            data.push_back(std::make_pair(std::string("co_mitigator_mv"), number(cfg.coMitigatorMv)));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", data);
    }

    s02a::VClampStaticConfig cfg;
    if (!opts.hasValue("--enable") && !isArl) {
        const s02a::S02aStatus curSt = s02a::readVClampStatic(*bundle.ec, isAmd, isArl, cfg);
        if (curSt.error != 0) return emitS02aFailure(out, cmd, sub, curSt, true);
        cfg.hasVMin = false;
        cfg.hasVMax = false;
        cfg.hasCoMitigator = false;
    } else {
        cfg.isAmd = isAmd;
        cfg.isArlVClamp3 = isArl;
        cfg.enableStatic = enableVal;
    }
    if (opts.hasValue("--vmin-mv"))         { cfg.hasVMin = true; cfg.vminMv = vminMv; }
    if (opts.hasValue("--vmax-mv"))         { cfg.hasVMax = true; cfg.vmaxMv = vmaxMv; }
    if (opts.hasValue("--co-mitigator-mv")) { cfg.hasCoMitigator = true; cfg.coMitigatorMv = coMv; }

    const s02a::S02aStatus st = s02a::applyVClampStatic(*bundle.ec, cfg, s02a::S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(true)},
        {"mode", quote("static")},
        {"is_amd", boolean(cfg.isAmd)},
        {"is_amd_auto_detected", boolean(isAmdAutoDetected)},
        {"is_arl_vclamp3", boolean(cfg.isArlVClamp3)},
        {"enable_static", boolean(cfg.enableStatic)}
    });
}

int runBoardVrmVLatch(const std::string &cmd,
                      const std::vector<std::string> &args,
                      std::ostream &out,
                      const BackendFactory &factory) {
    const std::string sub = "vlatch";
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json", "--apply", "--start", "--stop", "--close"};
    const std::vector<std::string> keys = {"--capture"};
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    const int actionCount = (opts.hasFlag("--start") ? 1 : 0) +
                            (opts.hasFlag("--stop") ? 1 : 0) +
                            (opts.hasFlag("--close") ? 1 : 0);
    if (actionCount > 1) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Flags --start, --stop, and --close are mutually exclusive",
                              {{"subcommand", quote(sub)}});
    }

    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply") || actionCount > 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Cannot combine --capture with live control or --apply options",
                                  {{"subcommand", quote(sub)}});
        }
        const std::vector<std::string> actions = {"vlatch-read", "vlatch-control"};
        return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, false);
    }

    if (actionCount > 0) {
        std::string gateErr;
        if (r9RequireApplyFlag(opts, "r9-board-vrm vlatch control", gateErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, gateErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else if (opts.hasFlag("--apply")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "--apply requires one of --start, --stop, or --close",
                              {{"subcommand", quote(sub)}});
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int acqRc = hw.acquire(bundle, &hwErr);
    if (acqRc != 0) {
        return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(false)}
        });
    }

    if (actionCount == 0) {
        double vminMv = 0.0, vmaxMv = 0.0;
        std::uint32_t pkToPkMv = 0u;
        const s02a::S02aStatus st = s02a::readVLatch(
            *bundle.ec, s02a::S02aExecMode::SafeHardwareWrite, vminMv, vmaxMv, pkToPkMv);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(false)},
            {"vmin_mv", number(vminMv)},
            {"vmax_mv", number(vmaxMv)},
            {"pk_to_pk_mv", number(pkToPkMv)}
        });
    }

    s02a::S02aStatus st;
    std::string stateStr;
    if (opts.hasFlag("--start")) {
        st = s02a::setVLatchRunning(*bundle.ec, true);
        stateStr = "started";
    } else if (opts.hasFlag("--stop")) {
        st = s02a::setVLatchRunning(*bundle.ec, false);
        stateStr = "stopped";
    } else {
        st = s02a::closeVLatch(*bundle.ec, s02a::S02aExecMode::SafeHardwareWrite);
        stateStr = "closed";
    }
    if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(true)},
        {"state", quote(stateStr)}
    });
}

int runBoardVrmDos(const std::string &cmd,
                   const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory) {
    const std::string sub = "dos";
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {"--capture", "--current-a", "--temp-c", "--hyst"};
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    std::uint64_t currentA = 0u, tempC = 0u, hyst = 0u;
    if (!opts.getUInt64("--current-a", currentA, parseErr, 255u, false, 0u) ||
        !opts.getUInt64("--temp-c", tempC, parseErr, 255u, false, 0u) ||
        !opts.getUInt64("--hyst", hyst, parseErr, 255u, false, 0u)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }
    const bool hasWrite = opts.hasValue("--current-a") || opts.hasValue("--temp-c") || opts.hasValue("--hyst");

    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply") || hasWrite) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Cannot combine --capture with live write or --apply options",
                                  {{"subcommand", quote(sub)}});
        }
        const std::vector<std::string> actions = {"dos"};
        return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, false);
    }

    if (hasWrite) {
        std::string gateErr;
        if (r9RequireApplyFlag(opts, "r9-board-vrm dos write", gateErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, gateErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else if (opts.hasFlag("--apply")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "--apply requires at least one of --current-a, --temp-c, or --hyst",
                              {{"subcommand", quote(sub)}});
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int acqRc = hw.acquire(bundle, &hwErr);
    if (acqRc != 0) {
        return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(false)}
        });
    }

    if (!hasWrite) {
        s02a::DosConfig cfg;
        const s02a::S02aStatus st = s02a::readDos(*bundle.ec, cfg);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(false)},
            {"current_a", number(cfg.currentA)},
            {"temp_c", number(cfg.tempC)},
            {"hyst", number(cfg.hyst)}
        });
    }

    s02a::DosConfig cfg;
    cfg.hasCurrent = opts.hasValue("--current-a");
    cfg.currentA = static_cast<std::uint8_t>(currentA);
    cfg.hasTemp = opts.hasValue("--temp-c");
    cfg.tempC = static_cast<std::uint8_t>(tempC);
    cfg.hasHyst = opts.hasValue("--hyst");
    cfg.hyst = static_cast<std::uint8_t>(hyst);

    const s02a::S02aStatus st = s02a::applyDos(*bundle.ec, cfg);
    if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(true)},
        {"current_a", number(cfg.currentA)},
        {"temp_c", number(cfg.tempC)},
        {"hyst", number(cfg.hyst)}
    });
}

int runBoardVrmHeavyDos(const std::string &cmd,
                        const std::vector<std::string> &args,
                        std::ostream &out,
                        const BackendFactory &factory) {
    const std::string sub = "heavy-dos";
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--current-a", "--temp-c", "--hyst", "--dyn-co",
        "--peak-a", "--vrm-type", "--vrm-addr"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    const std::string vrmType = opts.getString("--vrm-type", "vrm2308");
    if (!isValidVrmTypeName(vrmType)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Invalid --vrm-type: " + vrmType,
                              {{"subcommand", quote(sub)}});
    }
    std::uint64_t currentA = 0u, tempC = 0u, hyst = 0u, peakA = 0u, vrmAddrVal = 0u;
    bool dynCo = false;
    if (!opts.getUInt64("--current-a", currentA, parseErr, 65535u, false, 0u) ||
        !opts.getUInt64("--temp-c", tempC, parseErr, 255u, false, 0u) ||
        !opts.getUInt64("--hyst", hyst, parseErr, 255u, false, 0u) ||
        !opts.getBool("--dyn-co", dynCo, parseErr, false, false) ||
        !opts.getUInt64("--peak-a", peakA, parseErr, 65535u, false, 0u) ||
        !opts.getUInt64("--vrm-addr", vrmAddrVal, parseErr, 0xffu, false, 0u)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }

    const bool hasWrite = opts.hasValue("--current-a") || opts.hasValue("--temp-c") ||
                          opts.hasValue("--hyst") || opts.hasValue("--dyn-co") ||
                          opts.hasValue("--peak-a");

    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply") || hasWrite) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Cannot combine --capture with live write or --apply options",
                                  {{"subcommand", quote(sub)}});
        }
        const std::vector<std::string> actions = {"heavy-dos"};
        return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, false);
    }

    if (hasWrite) {
        std::string gateErr;
        if (r9RequireApplyFlag(opts, "r9-board-vrm heavy-dos write", gateErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, gateErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else if (opts.hasFlag("--apply")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "--apply requires at least one of --current-a, --temp-c, --hyst, --dyn-co, or --peak-a",
                              {{"subcommand", quote(sub)}});
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int acqRc = hw.acquire(bundle, &hwErr);
    if (acqRc != 0) {
        return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(false)}
        });
    }
    if (isIntelOnlyVrmType(vrmType)) {
        const int guardRc = checkIntelLiveHostOrEmit(bundle, out, cmd, sub, "--vrm-type " + vrmType);
        if (guardRc != 0) return guardRc;
    }

    std::unique_ptr<core::R8VrmController> vrm;
    if (opts.hasValue("--peak-a") || opts.hasValue("--vrm-type") || opts.hasValue("--vrm-addr")) {
        const std::uint16_t typeId = vrmTypeIdFromName(vrmType, 0x0904);
        vrm = createLiveVrm(bundle, typeId, opts.hasValue("--vrm-addr"),
                            static_cast<std::uint8_t>(vrmAddrVal), false);
    }

    if (!hasWrite) {
        s02a::HeavyDosConfig cfg;
        const s02a::S02aStatus st = s02a::readHeavyDos(*bundle.ec, vrm.get(), cfg);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(false)},
            {"current_a", number(cfg.currentA)},
            {"temp_c", number(cfg.tempC)},
            {"hyst", number(cfg.hyst)},
            {"dyn_co", boolean(cfg.dynCo)},
            {"has_peak", boolean(cfg.hasPeak)},
            {"peak_a", number(cfg.peakA)}
        });
    }

    s02a::HeavyDosConfig cfg;
    s02a::S02aStatus st = s02a::readHeavyDos(*bundle.ec, nullptr, cfg);
    if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

    if (opts.hasValue("--current-a")) cfg.currentA = static_cast<std::uint16_t>(currentA);
    if (opts.hasValue("--temp-c"))    cfg.tempC = static_cast<std::uint8_t>(tempC);
    if (opts.hasValue("--hyst"))      cfg.hyst = static_cast<std::uint8_t>(hyst);
    if (opts.hasValue("--dyn-co"))    cfg.dynCo = dynCo;
    if (opts.hasValue("--peak-a"))    { cfg.hasPeak = true; cfg.peakA = static_cast<std::uint32_t>(peakA); }

    st = s02a::applyHeavyDos(*bundle.ec, vrm.get(), cfg);
    if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(true)},
        {"current_a", number(cfg.currentA)},
        {"temp_c", number(cfg.tempC)},
        {"hyst", number(cfg.hyst)},
        {"dyn_co", boolean(cfg.dynCo)},
        {"has_peak", boolean(cfg.hasPeak)},
        {"peak_a", number(cfg.peakA)}
    });
}

int runBoardVrmRingDos(const std::string &cmd,
                       const std::vector<std::string> &args,
                       std::ostream &out,
                       const BackendFactory &factory) {
    const std::string sub = "ring-dos";
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--e-cores", "--p-threads", "--ht-enabled",
        "--current-a", "--low-ratio", "--high-ratio", "--sleep-threads",
        "--low-mv", "--high-mv"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    std::uint64_t eCores = 0u, pThreads = 0u;
    bool htEnabled = true;
    if (!opts.getUInt64("--e-cores", eCores, parseErr, 255u, false, 0u) ||
        !opts.getUInt64("--p-threads", pThreads, parseErr, 255u, false, 0u) ||
        !opts.getBool("--ht-enabled", htEnabled, parseErr, false, true)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }

    const bool hasWrite = opts.hasValue("--current-a") || opts.hasValue("--low-ratio") ||
                          opts.hasValue("--high-ratio") || opts.hasValue("--sleep-threads") ||
                          opts.hasValue("--low-mv") || opts.hasValue("--high-mv");

    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply") || hasWrite) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Cannot combine --capture with live write or --apply options",
                                  {{"subcommand", quote(sub)}});
        }
        const std::vector<std::string> actions = {"ringdos"};
        return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, false);
    }

    s02a::RingDosConfig parsedCfg;
    if (hasWrite) {
        s02a::RingDosEdits edits;
        edits.currentText      = opts.getString("--current-a", "default");
        edits.lowRatioText     = opts.getString("--low-ratio", "default");
        edits.highRatioText    = opts.getString("--high-ratio", "default");
        edits.sleepThreadsText = opts.getString("--sleep-threads", "default");
        edits.lowMvText        = opts.getString("--low-mv", "default");
        edits.highMvText       = opts.getString("--high-mv", "default");
        const s02a::S02aStatus parseSt = s02a::parseRingDosEdits(
            edits, static_cast<unsigned>(eCores), static_cast<unsigned>(pThreads), htEnabled, parsedCfg);
        if (parseSt.error != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Invalid Ring DOS value (use integer or 'default')",
                                  {{"subcommand", quote(sub)}});
        }
        std::string gateErr;
        if (r9RequireApplyFlag(opts, "r9-board-vrm ring-dos write", gateErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, gateErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else if (opts.hasFlag("--apply")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "--apply requires at least one Ring DOS field option",
                              {{"subcommand", quote(sub)}});
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int acqRc = hw.acquire(bundle, &hwErr);
    if (acqRc != 0) {
        return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(false)}
        });
    }

    const std::uint8_t defSleep = s02a::computeRingDosDefaultSleepThreads(
        static_cast<unsigned>(eCores), static_cast<unsigned>(pThreads), htEnabled);

    if (!hasWrite) {
        s02a::RingDosConfig cfg;
        std::array<std::string, 6> disp;
        const s02a::S02aStatus st = s02a::readRingDos(
            *bundle.ec, static_cast<unsigned>(eCores), static_cast<unsigned>(pThreads),
            htEnabled, cfg, &disp);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        std::vector<std::string> dispVec;
        dispVec.reserve(6u);
        for (std::size_t i = 0; i < 6u; ++i) dispVec.push_back(disp[i]);

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(false)},
            {"has_current", boolean(cfg.hasCurrent)},
            {"current_a", number(cfg.currentA)},
            {"low_ratio", number(cfg.lowRatio)},
            {"high_ratio", number(cfg.highRatio)},
            {"sleep_threads", number(cfg.sleepThreads)},
            {"default_sleep_threads", number(defSleep)},
            {"low_mv", number(cfg.lowMv)},
            {"high_mv", number(cfg.highMv)},
            {"display", jsonStringArray(dispVec)}
        });
    }

    const s02a::S02aStatus st = s02a::applyRingDos(*bundle.ec, parsedCfg);
    if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(true)},
        {"has_current", boolean(parsedCfg.hasCurrent)},
        {"current_a", number(parsedCfg.currentA)},
        {"low_ratio", number(parsedCfg.lowRatio)},
        {"high_ratio", number(parsedCfg.highRatio)},
        {"sleep_threads", number(parsedCfg.sleepThreads)},
        {"low_mv", number(parsedCfg.lowMv)},
        {"high_mv", number(parsedCfg.highMv)}
    });
}

int runBoardVrmDynEdc(const std::string &cmd,
                      const std::vector<std::string> &args,
                      std::ostream &out,
                      const BackendFactory &factory) {
    const std::string sub = "dyn-edc";
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--slot", "--enable", "--cond", "--action",
        "--t1", "--t2", "--v1", "--v2", "--v3"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    std::uint64_t slot = 0u, cond = 0u, action = 0u, t1 = s02a::DynEdcSlotConfig::kUnusedThreshold;
    std::uint64_t t2 = s02a::DynEdcSlotConfig::kUnusedThreshold;
    std::int64_t v1 = 0, v2 = 0, v3 = 0;
    bool enable = false;
    if (!opts.getUInt64("--slot", slot, parseErr, 2u, false, 0u) ||
        !opts.getBool("--enable", enable, parseErr, false, false) ||
        !opts.getUInt64("--cond", cond, parseErr, 2u, false, 0u) ||
        !opts.getUInt64("--action", action, parseErr, 10u, false, 0u) ||
        !opts.getUInt64("--t1", t1, parseErr, 65535u, false, s02a::DynEdcSlotConfig::kUnusedThreshold) ||
        !opts.getUInt64("--t2", t2, parseErr, 65535u, false, s02a::DynEdcSlotConfig::kUnusedThreshold) ||
        !opts.getInt64("--v1", v1, parseErr, -224, 65535, false, 0) ||
        !opts.getInt64("--v2", v2, parseErr, -224, 65535, false, 0) ||
        !opts.getInt64("--v3", v3, parseErr, -224, 65535, false, 0)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }

    if (opts.hasValue("--action")) {
        const std::int64_t bias = (action == s02a::DynEdcSlotConfig::kActionCcdPriority)
            ? s02a::DynEdcSlotConfig::kAction0aOffset : 0;
        if ((opts.hasValue("--v1") && (v1 + bias < 0 || v1 + bias > 65535)) ||
            (opts.hasValue("--v2") && (v2 + bias < 0 || v2 + bias > 65535)) ||
            (opts.hasValue("--v3") && (v3 + bias < 0 || v3 + bias > 65535))) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Encoded dyn-edc v1/v2/v3 value out of uint16 range for action",
                                  {{"subcommand", quote(sub)}});
        }
    }

    const bool hasWrite = opts.hasValue("--enable") || opts.hasValue("--cond") ||
                          opts.hasValue("--action") || opts.hasValue("--t1") ||
                          opts.hasValue("--t2") || opts.hasValue("--v1") ||
                          opts.hasValue("--v2") || opts.hasValue("--v3");

    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply") || hasWrite) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Cannot combine --capture with live write or --apply options",
                                  {{"subcommand", quote(sub)}});
        }
        const std::vector<std::string> actions = {"dyn-edc"};
        return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, false);
    }

    if (hasWrite) {
        std::string gateErr;
        if (r9RequireApplyFlag(opts, "r9-board-vrm dyn-edc write", gateErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, gateErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else if (opts.hasFlag("--apply")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "--apply requires at least one dyn-edc field option",
                              {{"subcommand", quote(sub)}});
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int acqRc = hw.acquire(bundle, &hwErr);
    if (acqRc != 0) {
        return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(false)}
        });
    }
    {
        const int guardRc = checkAmdLiveHostOrEmit(bundle, out, cmd, sub, "command 'dyn-edc'");
        if (guardRc != 0) return guardRc;
    }

    s02a::DynEdcSlotConfig cfg;
    std::string levelLabel;
    s02a::S02aStatus st = s02a::readDynEdcSlot(
        *bundle.ec, static_cast<std::uint8_t>(slot), cfg, &levelLabel);
    if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

    if (!hasWrite) {
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(false)},
            {"slot", number(cfg.algoIdx)},
            {"enable", boolean(cfg.enable)},
            {"cond", number(cfg.cond)},
            {"action", number(cfg.action)},
            {"current_level", number(cfg.currentLevel)},
            {"level_label", quote(levelLabel)},
            {"t1", number(cfg.t1)},
            {"t2", number(cfg.t2)},
            {"v1", number(cfg.v1)},
            {"v2", number(cfg.v2)},
            {"v3", number(cfg.v3)}
        });
    }

    cfg.algoIdx = static_cast<std::uint8_t>(slot);
    if (opts.hasValue("--enable")) cfg.enable = enable;
    if (opts.hasValue("--cond"))   cfg.cond = static_cast<std::uint8_t>(cond);
    if (opts.hasValue("--action")) cfg.action = static_cast<std::uint8_t>(action);
    if (opts.hasValue("--t1"))     cfg.t1 = static_cast<std::uint16_t>(t1);
    if (opts.hasValue("--t2"))     cfg.t2 = static_cast<std::uint16_t>(t2);
    if (opts.hasValue("--v1"))     cfg.v1 = static_cast<std::int32_t>(v1);
    if (opts.hasValue("--v2"))     cfg.v2 = static_cast<std::int32_t>(v2);
    if (opts.hasValue("--v3"))     cfg.v3 = static_cast<std::int32_t>(v3);

    st = s02a::applyDynEdcSlot(*bundle.ec, cfg);
    if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(true)},
        {"slot", number(cfg.algoIdx)},
        {"enable", boolean(cfg.enable)},
        {"cond", number(cfg.cond)},
        {"action", number(cfg.action)},
        {"t1", number(cfg.t1)},
        {"t2", number(cfg.t2)},
        {"v1", number(cfg.v1)},
        {"v2", number(cfg.v2)},
        {"v3", number(cfg.v3)}
    });
}

int runBoardVrmFanRead(const std::string &cmd,
                       const std::vector<std::string> &args,
                       std::ostream &out,
                       const BackendFactory &factory) {
    const std::string sub = "fan-read";
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json", "--all", "--probe"};
    const std::vector<std::string> keys = {"--capture", "--channel", "--hwm-port"};
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }
    if (opts.hasFlag("--all") && opts.hasValue("--channel")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --all and --channel",
                              {{"subcommand", quote(sub)}});
    }

    std::uint64_t chVal = 0u, hwmPortVal = 0u;
    if (!opts.getUInt64("--channel", chVal, parseErr, 6u, false, 0u) ||
        !opts.getUInt64("--hwm-port", hwmPortVal, parseErr, 0xffffu, false, 0u)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }

    if (opts.hasValue("--capture")) {
        const std::vector<std::string> actions = {"fan-control"};
        return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, true);
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int acqRc = hw.acquire(bundle, &hwErr);
    if (acqRc != 0) {
        return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(false)}
        });
    }

    std::uint16_t hwmPort = static_cast<std::uint16_t>(hwmPortVal);
    bool sioSupported = true;
    if (opts.hasFlag("--probe")) {
        const s02a::S02aStatus pst = s02a::probeNuvotonSioVendor(
            *bundle.lowLevel, hwmPort, sioSupported, s02a::S02aExecMode::SafeHardwareWrite);
        if (pst.error != 0) return emitS02aFailure(out, cmd, sub, pst, true);
    } else if (hwmPort == 0u) {
        const s02a::S02aStatus ist = s02a::initNuvotonSio(
            *bundle.lowLevel, hwmPort, s02a::S02aExecMode::SafeHardwareWrite);
        if (ist.error != 0) return emitS02aFailure(out, cmd, sub, ist, true);
    }

    if (opts.hasFlag("--all")) {
        s02a::FanChannelSettings allCfg[7];
        std::vector<std::string> chItems;
        chItems.reserve(7u);
        for (std::uint8_t ch = 0u; ch < 7u; ++ch) {
            s02a::S02aStatus st = s02a::readFanChannel(
                *bundle.lowLevel, hwmPort, ch, allCfg[ch], s02a::S02aExecMode::SafeHardwareWrite);
            if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
            s02a::FanLiveTelemetry tel;
            st = s02a::readFanTelemetry(
                *bundle.lowLevel, hwmPort, ch, tel, s02a::S02aExecMode::SafeHardwareWrite);
            if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

            const s02a::FanChannelInfo &info = s02a::fanChannelTable()[ch];
            chItems.push_back(object({
                {"index", number(info.index)},
                {"bank", quote(r9HexString(info.bank, 1u))},
                {"internal_name", quote(info.internalName)},
                {"display_header", quote(info.displayHeader)},
                {"settings", serializeFanSettings(allCfg[ch])},
                {"telemetry", serializeFanTelemetry(tel)}
            }));
        }
        const std::string csv = s02a::serializeFanProfileCsv(allCfg);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"hwm_port", quote(r9HexString(hwmPort, 2u))},
            {"sio_vendor_supported", boolean(sioSupported)},
            {"channels", array(chItems)},
            {"profile_csv", quote(csv)}
        });
    }

    const std::uint8_t ch = static_cast<std::uint8_t>(chVal);
    s02a::FanChannelSettings cfg;
    s02a::S02aStatus st = s02a::readFanChannel(
        *bundle.lowLevel, hwmPort, ch, cfg, s02a::S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

    s02a::FanLiveTelemetry tel;
    st = s02a::readFanTelemetry(
        *bundle.lowLevel, hwmPort, ch, tel, s02a::S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

    const s02a::FanChannelInfo &info = s02a::fanChannelTable()[ch];
    const std::vector<s02a::FanCurvePoint> curve = s02a::buildFanCurvePoints(cfg);
    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"hwm_port", quote(r9HexString(hwmPort, 2u))},
        {"sio_vendor_supported", boolean(sioSupported)},
        {"channel", number(info.index)},
        {"bank", quote(r9HexString(info.bank, 1u))},
        {"internal_name", quote(info.internalName)},
        {"display_header", quote(info.displayHeader)},
        {"settings", serializeFanSettings(cfg)},
        {"telemetry", serializeFanTelemetry(tel)},
        {"curve", serializeFanCurve(curve)}
    });
}

int runBoardVrmFanApply(const std::string &cmd,
                        const std::vector<std::string> &args,
                        std::ostream &out,
                        const BackendFactory &factory) {
    const std::string sub = "fan-apply";
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--hwm-port", "--fan-csv", "--channel",
        "--mode", "--duty", "--temp-src0", "--temp-src1", "--temp-src2",
        "--temp-comp", "--pwm", "--temp", "--temp-tol", "--crit-tol", "--crit-temp",
        "--step-up-time", "--step-up-val", "--step-down-time", "--step-down-val",
        "--crit-duty", "--crit-duty-enable", "--smart-fan4"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    const bool hasCsv = opts.hasValue("--fan-csv");
    const bool hasChannelEdit = opts.hasValue("--mode") || opts.hasValue("--duty") ||
                                opts.hasValue("--temp-src0") || opts.hasValue("--temp-src1") ||
                                opts.hasValue("--temp-src2") || opts.hasValue("--temp-comp") ||
                                opts.hasValue("--pwm") || opts.hasValue("--temp") ||
                                opts.hasValue("--temp-tol") || opts.hasValue("--crit-tol") ||
                                opts.hasValue("--crit-temp") || opts.hasValue("--step-up-time") ||
                                opts.hasValue("--step-up-val") || opts.hasValue("--step-down-time") ||
                                opts.hasValue("--step-down-val") || opts.hasValue("--crit-duty") ||
                                opts.hasValue("--crit-duty-enable") || opts.hasValue("--smart-fan4");

    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply") || hasCsv || hasChannelEdit) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Cannot combine --capture with live write or --apply options",
                                  {{"subcommand", quote(sub)}});
        }
        const std::vector<std::string> actions = {"fan-control"};
        return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, false);
    }

    // Strict --apply gate BEFORE any hardware open!
    std::string gateErr;
    if (r9RequireApplyFlag(opts, "r9-board-vrm fan-apply", gateErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, gateErr, {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(false)}
        });
    }

    if (hasCsv && (hasChannelEdit || opts.hasValue("--channel"))) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Cannot combine --fan-csv with per-channel fan options",
                              {{"subcommand", quote(sub)}});
    }
    if (!hasCsv && !hasChannelEdit) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Specify --fan-csv FILE or at least one per-channel fan setting",
                              {{"subcommand", quote(sub)}});
    }

    std::uint64_t hwmPortVal = 0u, chVal = 0u, modeVal = 0u, dutyVal = 0u;
    std::uint64_t src0 = 0u, src1 = 0u, src2 = 0u;
    std::uint64_t tempTol = 0u, critTol = 0u, critTemp = 0u;
    std::uint64_t upTime = 0u, upVal = 0u, dnTime = 0u, dnVal = 0u, critDuty = 0u;
    bool tempComp = false, critDutyEn = false, smartFan4 = false;

    if (!opts.getUInt64("--hwm-port", hwmPortVal, parseErr, 0xffffu, false, 0u) ||
        !opts.getUInt64("--channel", chVal, parseErr, 6u, false, 0u) ||
        !opts.getUInt64("--mode", modeVal, parseErr, 15u, false, 0u) ||
        !opts.getUInt64("--duty", dutyVal, parseErr, 255u, false, 0u) ||
        !opts.getUInt64("--temp-src0", src0, parseErr, 31u, false, 0u) ||
        !opts.getUInt64("--temp-src1", src1, parseErr, 31u, false, 0u) ||
        !opts.getUInt64("--temp-src2", src2, parseErr, 31u, false, 0u) ||
        !opts.getBool("--temp-comp", tempComp, parseErr, false, false) ||
        !opts.getUInt64("--temp-tol", tempTol, parseErr, 7u, false, 0u) ||
        !opts.getUInt64("--crit-tol", critTol, parseErr, 7u, false, 0u) ||
        !opts.getUInt64("--crit-temp", critTemp, parseErr, 125u, false, 0u) ||
        !opts.getUInt64("--step-up-time", upTime, parseErr, 255u, false, 0u) ||
        !opts.getUInt64("--step-up-val", upVal, parseErr, 15u, false, 0u) ||
        !opts.getUInt64("--step-down-time", dnTime, parseErr, 255u, false, 0u) ||
        !opts.getUInt64("--step-down-val", dnVal, parseErr, 15u, false, 0u) ||
        !opts.getUInt64("--crit-duty", critDuty, parseErr, 255u, false, 0u) ||
        !opts.getBool("--crit-duty-enable", critDutyEn, parseErr, false, false) ||
        !opts.getBool("--smart-fan4", smartFan4, parseErr, false, false)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }

    std::vector<std::uint8_t> pwmList;
    if (opts.hasValue("--pwm")) {
        if (!parseCsvUInt8List(opts.getString("--pwm"), 255u, pwmList, parseErr) || pwmList.size() != 4u) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, "--pwm must specify 4 comma-separated bytes (0..255)",
                                  {{"subcommand", quote(sub)}});
        }
    }
    std::vector<std::uint8_t> tempList;
    if (opts.hasValue("--temp")) {
        if (!parseCsvUInt8List(opts.getString("--temp"), 125u, tempList, parseErr) || tempList.size() != 4u) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, "--temp must specify 4 comma-separated temperatures (0..125)",
                                  {{"subcommand", quote(sub)}});
        }
    }

    std::string fanCsvText;
    if (hasCsv) {
        std::string fileErr;
        const int readRc = r9ReadCaptureFileText(opts.getString("--fan-csv"), fanCsvText, fileErr);
        if (readRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, readRc, fileErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
        s02a::FanChannelSettings validated[7];
        const s02a::S02aStatus pst = s02a::parseFanProfileCsv(fanCsvText, validated);
        if (pst.error != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  !pst.detail.empty() ? pst.detail : "Invalid 7x24 .fan CSV file",
                                  {{"subcommand", quote(sub)}, {"hardware_accessed", boolean(false)}});
        }
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int acqRc = hw.acquire(bundle, &hwErr);
    if (acqRc != 0) {
        return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(false)}
        });
    }

    std::uint16_t hwmPort = static_cast<std::uint16_t>(hwmPortVal);
    if (hwmPort == 0u) {
        const s02a::S02aStatus ist = s02a::initNuvotonSio(
            *bundle.lowLevel, hwmPort, s02a::S02aExecMode::SafeHardwareWrite);
        if (ist.error != 0) return emitS02aFailure(out, cmd, sub, ist, true);
    }

    if (hasCsv) {
        s02a::FanChannelSettings applied[7];
        const s02a::S02aStatus st = s02a::applyFanProfileCsv(
            *bundle.lowLevel, hwmPort, fanCsvText, applied, s02a::S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(true)},
            {"hwm_port", quote(r9HexString(hwmPort, 2u))},
            {"channels_applied", number(7)}
        });
    }

    const std::uint8_t ch = static_cast<std::uint8_t>(chVal);
    s02a::FanChannelSettings cfg;
    s02a::S02aStatus st = s02a::readFanChannel(
        *bundle.lowLevel, hwmPort, ch, cfg, s02a::S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

    if (opts.hasValue("--mode")) {
        cfg.mode = static_cast<std::uint8_t>(modeVal);
        if (!opts.hasValue("--smart-fan4")) {
            cfg.smartFan4Enable = (cfg.mode == 4u);
        }
    }
    if (opts.hasValue("--duty"))             cfg.manualDuty = static_cast<std::uint8_t>(dutyVal);
    if (opts.hasValue("--temp-src0"))        cfg.tempSrc[0] = static_cast<std::uint8_t>(src0);
    if (opts.hasValue("--temp-src1"))        cfg.tempSrc[1] = static_cast<std::uint8_t>(src1);
    if (opts.hasValue("--temp-src2"))        cfg.tempSrc[2] = static_cast<std::uint8_t>(src2);
    if (opts.hasValue("--temp-comp"))        cfg.tempCompEnable = tempComp;
    if (!pwmList.empty()) {
        for (std::size_t i = 0; i < 4u; ++i) cfg.pwm[i] = pwmList[i];
    }
    if (!tempList.empty()) {
        for (std::size_t i = 0; i < 4u; ++i) cfg.temp[i] = tempList[i];
    }
    if (opts.hasValue("--temp-tol"))         cfg.tempTol = static_cast<std::uint8_t>(tempTol);
    if (opts.hasValue("--crit-tol"))         cfg.critTol = static_cast<std::uint8_t>(critTol);
    if (opts.hasValue("--crit-temp"))        cfg.critTemp = static_cast<std::uint8_t>(critTemp);
    if (opts.hasValue("--step-up-time"))     cfg.stepUpTime = static_cast<std::uint8_t>(upTime);
    if (opts.hasValue("--step-up-val"))      cfg.stepUpVal = static_cast<std::uint8_t>(upVal);
    if (opts.hasValue("--step-down-time"))   cfg.stepDownTime = static_cast<std::uint8_t>(dnTime);
    if (opts.hasValue("--step-down-val"))    cfg.stepDownVal = static_cast<std::uint8_t>(dnVal);
    if (opts.hasValue("--crit-duty"))        cfg.critDuty = static_cast<std::uint8_t>(critDuty);
    if (opts.hasValue("--crit-duty-enable")) cfg.critDutyEnable = critDutyEn;
    if (opts.hasValue("--smart-fan4")) {
        cfg.smartFan4Enable = smartFan4;
        if (!opts.hasValue("--mode")) {
            if (smartFan4) {
                cfg.mode = 4u;
            } else if (cfg.mode == 4u) {
                cfg.mode = 0u;
            }
        }
    }

    st = s02a::applyFanChannel(
        *bundle.lowLevel, hwmPort, ch, cfg, s02a::S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(true)},
        {"hwm_port", quote(r9HexString(hwmPort, 2u))},
        {"channel", number(ch)},
        {"settings", serializeFanSettings(cfg)}
    });
}

int runBoardVrmAdlMb(const std::string &cmd,
                     const std::vector<std::string> &args,
                     std::ostream &out,
                     const BackendFactory &factory) {
    const std::string sub = "adl-mb";
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--mobo", "--vrm-type", "--vrm-addr",
        "--vcore-mv", "--vccin-mv", "--mc-vddq-mv", "--vccsfr-mv", "--vccstg-mv",
        "--pch082-mv", "--pch105-mv", "--v1p8-mv", "--tx-vddq-mv", "--vdd2-mv",
        "--vcore-ll", "--vccin-ll", "--vcore-ocp", "--vccin-ocp"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    const std::string vrmType = opts.getString("--vrm-type", "vrm2308");
    if (!isValidVrmTypeName(vrmType)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Invalid --vrm-type: " + vrmType,
                              {{"subcommand", quote(sub)}});
    }
    std::uint64_t vrmAddrVal = 0u;
    std::int64_t vcoreMv = 0, vccinMv = 0, vccsfrMv = 0, vccstgMv = 0;
    std::int64_t pch082Mv = 0, pch105Mv = 0, v1p8Mv = 0, vdd2Mv = 0;
    std::int64_t vcoreLl = 1, vccinLl = 1, vcoreOcp = 0, vccinOcp = 0;
    double mcVddqMv = 0.0, txVddqMv = 0.0;

    if (!opts.getUInt64("--vrm-addr", vrmAddrVal, parseErr, 0xffu, false, 0u) ||
        !opts.getInt64("--vcore-mv", vcoreMv, parseErr, 0, 65535, false, 0) ||
        !opts.getInt64("--vccin-mv", vccinMv, parseErr, 190, 3000, false, 0) ||
        !opts.getDouble("--mc-vddq-mv", mcVddqMv, parseErr, 0.0, 65535.0 * 6.25, false, 0.0) ||
        !opts.getInt64("--vccsfr-mv", vccsfrMv, parseErr, 0, 2320, false, 0) ||
        !opts.getInt64("--vccstg-mv", vccstgMv, parseErr, 0, 2320, false, 0) ||
        !opts.getInt64("--pch082-mv", pch082Mv, parseErr, 0, 2090, false, 0) ||
        !opts.getInt64("--pch105-mv", pch105Mv, parseErr, 0, 2320, false, 0) ||
        !opts.getInt64("--v1p8-mv", v1p8Mv, parseErr, 530, 3070, false, 0) ||
        !opts.getDouble("--tx-vddq-mv", txVddqMv, parseErr, 0.0, 65535.0 * 6.25, false, 0.0) ||
        !opts.getInt64("--vdd2-mv", vdd2Mv, parseErr, 0, 2370, false, 0) ||
        !opts.getInt64("--vcore-ll", vcoreLl, parseErr, 1, 8, false, 1) ||
        !opts.getInt64("--vccin-ll", vccinLl, parseErr, 1, 8, false, 1) ||
        !opts.getInt64("--vcore-ocp", vcoreOcp, parseErr, 0, 65535, false, 0) ||
        !opts.getInt64("--vccin-ocp", vccinOcp, parseErr, 0, 127, false, 0)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }

    const bool hasVoltWrite = opts.hasValue("--vcore-mv") || opts.hasValue("--vccin-mv") ||
                              opts.hasValue("--mc-vddq-mv") || opts.hasValue("--vccsfr-mv") ||
                              opts.hasValue("--vccstg-mv") || opts.hasValue("--pch082-mv") ||
                              opts.hasValue("--pch105-mv") || opts.hasValue("--v1p8-mv") ||
                              opts.hasValue("--tx-vddq-mv") || opts.hasValue("--vdd2-mv");
    const bool hasTuneWrite = opts.hasValue("--vcore-ll") || opts.hasValue("--vccin-ll") ||
                              opts.hasValue("--vcore-ocp") || opts.hasValue("--vccin-ocp");
    const bool hasWrite = hasVoltWrite || hasTuneWrite;

    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply") || hasWrite) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Cannot combine --capture with live write or --apply options",
                                  {{"subcommand", quote(sub)}});
        }
        const std::vector<std::string> actions = {"adl-mb"};
        return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, false);
    }

    if (hasWrite) {
        std::string gateErr;
        if (r9RequireApplyFlag(opts, "r9-board-vrm adl-mb write", gateErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, gateErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else if (opts.hasFlag("--apply")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "--apply requires at least one ADL MB voltage or tuning option",
                              {{"subcommand", quote(sub)}});
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int acqRc = hw.acquire(bundle, &hwErr);
    if (acqRc != 0) {
        return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(false)}
        });
    }
    {
        const int guardRc = checkIntelLiveGenOrEmit(
            bundle, core::kIntelGenAdlRpl, out, cmd, sub, "command 'adl-mb'");
        if (guardRc != 0) return guardRc;
    }

    const s02a::AdlBoardKind kind = s02a::classifyAdlBoard(opts.getString("--mobo", "MAXIMUS"));
    const std::uint16_t typeId = vrmTypeIdFromName(vrmType, 0x0904);
    std::unique_ptr<core::R8VrmController> vrm = createLiveVrm(
        bundle, typeId, opts.hasValue("--vrm-addr"), static_cast<std::uint8_t>(vrmAddrVal), false);
    if (!vrm) {
        return r9EmitEnvelope(out, cmd, 3, -ENODEV, "Failed to create ADL MB VRM controller", {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(true)}
        });
    }

    if (!hasWrite) {
        s02a::AdlMbSnapshot snap;
        const s02a::S02aStatus st = s02a::readAdlMb(kind, *bundle.ec, *bundle.ecSmbus, *vrm, snap);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(false)},
            {"board_kind", quote(adlBoardKindName(kind))},
            {"tx_vddq_visible", boolean(s02a::adlMbTxVddqVisible(kind))},
            {"vcore_mv", number(snap.vcoreMv)},
            {"vccin_mv", number(snap.vccinMv)},
            {"mc_vddq_mv", number(snap.mcVddqMv)},
            {"vccsfr_mv", number(snap.vccsfrMv)},
            {"vccstg_mv", number(snap.vccstgMv)},
            {"pch082_mv", number(snap.pch082Mv)},
            {"pch105_mv", number(snap.pch105Mv)},
            {"v1p8_mv", number(snap.v1p8Mv)},
            {"tx_vddq_mv", number(snap.txVddqMv)},
            {"vdd2_mv", number(snap.vdd2Mv)},
            {"vcore_ll", number(snap.vcoreLl)},
            {"vccin_ll", number(snap.vccinLl)},
            {"vcore_ocp", number(snap.vcoreOcp)},
            {"vccin_ocp", number(snap.vccinOcp)}
        });
    }

    if (hasVoltWrite) {
        s02a::AdlMbVoltageEdits ve;
        if (opts.hasValue("--vcore-mv"))   { ve.hasVcore = true;   ve.vcoreMv = static_cast<int>(vcoreMv); }
        if (opts.hasValue("--vccin-mv"))   { ve.hasVccin = true;   ve.vccinMv = static_cast<int>(vccinMv); }
        if (opts.hasValue("--mc-vddq-mv")) { ve.hasMcVddq = true;  ve.mcVddqMv = mcVddqMv; }
        if (opts.hasValue("--vccsfr-mv"))  { ve.hasVccsfr = true;  ve.vccsfrMv = static_cast<int>(vccsfrMv); }
        if (opts.hasValue("--vccstg-mv"))  { ve.hasVccstg = true;  ve.vccstgMv = static_cast<int>(vccstgMv); }
        if (opts.hasValue("--pch082-mv"))  { ve.hasPch082 = true;  ve.pch082Mv = static_cast<int>(pch082Mv); }
        if (opts.hasValue("--pch105-mv"))  { ve.hasPch105 = true;  ve.pch105Mv = static_cast<int>(pch105Mv); }
        if (opts.hasValue("--v1p8-mv"))    { ve.hasV1p8 = true;    ve.v1p8Mv = static_cast<int>(v1p8Mv); }
        if (opts.hasValue("--tx-vddq-mv")) { ve.hasTxVddq = true;  ve.txVddqMv = txVddqMv; }
        if (opts.hasValue("--vdd2-mv"))    { ve.hasVdd2 = true;    ve.vdd2Mv = static_cast<int>(vdd2Mv); }
        const s02a::S02aStatus st = s02a::applyAdlMbVoltages(
            kind, *bundle.ec, *bundle.ecSmbus, *vrm, ve, s02a::S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
    }
    if (hasTuneWrite) {
        s02a::AdlMbTuningEdits te;
        if (opts.hasValue("--vcore-ll"))  { te.hasVcoreLl = true;  te.vcoreLl = static_cast<int>(vcoreLl); }
        if (opts.hasValue("--vccin-ll"))  { te.hasVccinLl = true;  te.vccinLl = static_cast<int>(vccinLl); }
        if (opts.hasValue("--vcore-ocp")) { te.hasVcoreOcp = true; te.vcoreOcp = static_cast<int>(vcoreOcp); }
        if (opts.hasValue("--vccin-ocp")) { te.hasVccinOcp = true; te.vccinOcp = static_cast<int>(vccinOcp); }
        const s02a::S02aStatus st = s02a::applyAdlMbTuning(*bundle.ecSmbus, *vrm, te);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
    }

    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(true)},
        {"board_kind", quote(adlBoardKindName(kind))},
        {"voltages_applied", boolean(hasVoltWrite)},
        {"tuning_applied", boolean(hasTuneWrite)}
    });
}

int runBoardVrmArlMb(const std::string &cmd,
                     const std::vector<std::string> &args,
                     std::ostream &out,
                     const BackendFactory &factory) {
    const std::string sub = "arl-mb";
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--vrm-type", "--vrm78a-addr", "--vrm78b-addr", "--vrm-b7d-addr",
        "--vcore-mv", "--vccsa-mv", "--vccio-mv", "--1v8-cpu-mv", "--1v8-soc-mv",
        "--1v8-ddr-mv", "--1v8-quiet-mv", "--vnnaon-mv", "--mc-volt-mv",
        "--1v8-a-mv", "--0v82-mv", "--vcore-ll", "--vccsa-ll", "--vcore-ocp", "--vccsa-ocp"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    const std::string vrmType = opts.getString("--vrm-type", "vrm2308");
    if (!isValidVrmTypeName(vrmType)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Invalid --vrm-type: " + vrmType,
                              {{"subcommand", quote(sub)}});
    }
    std::uint64_t addr78a = 0x40u, addr78b = 0x40u, addrB7d = 0x48u;
    std::int64_t vcoreMv = 0, vccsaMv = 0, vccioMv = 0, r1v8Cpu = 0, r1v8Soc = 0;
    std::int64_t r1v8Ddr = 0, r1v8Quiet = 0, vnnaonMv = 0, mcVoltMv = 0, r1v8A = 0, r0v82 = 0;
    std::int64_t vcoreLl = 1, vccsaLl = 1, vcoreOcp = 0, vccsaOcp = 0;

    if (!opts.getUInt64("--vrm78a-addr", addr78a, parseErr, 0xffu, false, 0x40u) ||
        !opts.getUInt64("--vrm78b-addr", addr78b, parseErr, 0xffu, false, 0x40u) ||
        !opts.getUInt64("--vrm-b7d-addr", addrB7d, parseErr, 0xffu, false, 0x48u) ||
        !opts.getInt64("--vcore-mv", vcoreMv, parseErr, 0, 65535, false, 0) ||
        !opts.getInt64("--vccsa-mv", vccsaMv, parseErr, 0, 65535, false, 0) ||
        !opts.getInt64("--vccio-mv", vccioMv, parseErr, 0, 2520, false, 0) ||
        !opts.getInt64("--1v8-cpu-mv", r1v8Cpu, parseErr, 530, 3070, false, 0) ||
        !opts.getInt64("--1v8-soc-mv", r1v8Soc, parseErr, 530, 3070, false, 0) ||
        !opts.getInt64("--1v8-ddr-mv", r1v8Ddr, parseErr, 530, 3070, false, 0) ||
        !opts.getInt64("--1v8-quiet-mv", r1v8Quiet, parseErr, 530, 3070, false, 0) ||
        !opts.getInt64("--vnnaon-mv", vnnaonMv, parseErr, 0, 65535, false, 0) ||
        !opts.getInt64("--mc-volt-mv", mcVoltMv, parseErr, 0, 2370, false, 0) ||
        !opts.getInt64("--1v8-a-mv", r1v8A, parseErr, 530, 3070, false, 0) ||
        !opts.getInt64("--0v82-mv", r0v82, parseErr, 0, 2090, false, 0) ||
        !opts.getInt64("--vcore-ll", vcoreLl, parseErr, 1, 8, false, 1) ||
        !opts.getInt64("--vccsa-ll", vccsaLl, parseErr, 1, 8, false, 1) ||
        !opts.getInt64("--vcore-ocp", vcoreOcp, parseErr, 0, 65535, false, 0) ||
        !opts.getInt64("--vccsa-ocp", vccsaOcp, parseErr, 0, 65535, false, 0)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }

    const bool hasVoltWrite = opts.hasValue("--vcore-mv") || opts.hasValue("--vccsa-mv") ||
                              opts.hasValue("--vccio-mv") || opts.hasValue("--1v8-cpu-mv") ||
                              opts.hasValue("--1v8-soc-mv") || opts.hasValue("--1v8-ddr-mv") ||
                              opts.hasValue("--1v8-quiet-mv") || opts.hasValue("--vnnaon-mv") ||
                              opts.hasValue("--mc-volt-mv") || opts.hasValue("--1v8-a-mv") ||
                              opts.hasValue("--0v82-mv");
    const bool hasTuneWrite = opts.hasValue("--vcore-ll") || opts.hasValue("--vccsa-ll") ||
                              opts.hasValue("--vcore-ocp") || opts.hasValue("--vccsa-ocp");
    const bool hasWrite = hasVoltWrite || hasTuneWrite;

    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply") || hasWrite) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Cannot combine --capture with live write or --apply options",
                                  {{"subcommand", quote(sub)}});
        }
        const std::vector<std::string> actions = {"arl-mb"};
        return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, false);
    }

    if (hasWrite) {
        std::string gateErr;
        if (r9RequireApplyFlag(opts, "r9-board-vrm arl-mb write", gateErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, gateErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else if (opts.hasFlag("--apply")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "--apply requires at least one ARL MB voltage or tuning option",
                              {{"subcommand", quote(sub)}});
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int acqRc = hw.acquire(bundle, &hwErr);
    if (acqRc != 0) {
        return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(false)}
        });
    }
    {
        const int guardRc = checkIntelLiveGenOrEmit(
            bundle, core::kIntelGenArl, out, cmd, sub, "command 'arl-mb'");
        if (guardRc != 0) return guardRc;
    }

    const std::uint16_t typeId = vrmTypeIdFromName(vrmType, 0x0904);
    std::unique_ptr<core::R8VrmController> vrm78a = createLiveVrm(
        bundle, typeId, true, static_cast<std::uint8_t>(addr78a), false);
    std::unique_ptr<core::R8VrmController> vrm78b = createLiveVrm(
        bundle, typeId, true, static_cast<std::uint8_t>(addr78b), false);
    std::unique_ptr<core::R8VrmController> vrmB7d = createLiveVrm(
        bundle, typeId, true, static_cast<std::uint8_t>(addrB7d), false);
    if (!vrm78a || !vrm78b || !vrmB7d) {
        return r9EmitEnvelope(out, cmd, 3, -ENODEV, "Failed to create ARL MB VRM controllers", {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(true)}
        });
    }

    if (!hasWrite) {
        s02a::ArlMbSnapshot snap;
        const s02a::S02aStatus st = s02a::readArlMb(
            *bundle.ecSmbus, *vrm78a, *vrm78b, *vrmB7d, snap);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(false)},
            {"vcore_mv", number(snap.vcoreMv)},
            {"vccsa_mv", number(snap.vccsaMv)},
            {"vccio_mv", number(snap.vccioMv)},
            {"rail_1v8_cpu_mv", number(snap.rail1v8CpuMv)},
            {"rail_1v8_soc_mv", number(snap.rail1v8SocMv)},
            {"rail_1v8_ddr_mv", number(snap.rail1v8DdrMv)},
            {"rail_1v8_quiet_mv", number(snap.rail1v8QuietMv)},
            {"vnnaon_mv", number(snap.vnnaonMv)},
            {"mc_volt_mv", number(snap.mcVoltMv)},
            {"rail_1v8_a_mv", number(snap.rail1v8AMv)},
            {"rail_0v82_mv", number(snap.rail0v82Mv)},
            {"vcore_ll", number(snap.vcoreLl)},
            {"vccsa_ll", number(snap.vccsaLl)},
            {"vcore_ocp", number(snap.vcoreOcp)},
            {"vccsa_ocp", number(snap.vccsaOcp)}
        });
    }

    if (hasVoltWrite) {
        s02a::ArlMbVoltageEdits ve;
        if (opts.hasValue("--vcore-mv"))     { ve.hasVcore = true;     ve.vcoreMv = static_cast<int>(vcoreMv); }
        if (opts.hasValue("--vccsa-mv"))     { ve.hasVccsa = true;     ve.vccsaMv = static_cast<int>(vccsaMv); }
        if (opts.hasValue("--vccio-mv"))     { ve.hasVccio = true;     ve.vccioMv = static_cast<int>(vccioMv); }
        if (opts.hasValue("--1v8-cpu-mv"))   { ve.has1v8Cpu = true;    ve.rail1v8CpuMv = static_cast<int>(r1v8Cpu); }
        if (opts.hasValue("--1v8-soc-mv"))   { ve.has1v8Soc = true;    ve.rail1v8SocMv = static_cast<int>(r1v8Soc); }
        if (opts.hasValue("--1v8-ddr-mv"))   { ve.has1v8Ddr = true;    ve.rail1v8DdrMv = static_cast<int>(r1v8Ddr); }
        if (opts.hasValue("--1v8-quiet-mv")) { ve.has1v8Quiet = true;  ve.rail1v8QuietMv = static_cast<int>(r1v8Quiet); }
        if (opts.hasValue("--vnnaon-mv"))    { ve.hasVnnaon = true;    ve.vnnaonMv = static_cast<int>(vnnaonMv); }
        if (opts.hasValue("--mc-volt-mv"))   { ve.hasMcVolt = true;    ve.mcVoltMv = static_cast<int>(mcVoltMv); }
        if (opts.hasValue("--1v8-a-mv"))     { ve.has1v8A = true;      ve.rail1v8AMv = static_cast<int>(r1v8A); }
        if (opts.hasValue("--0v82-mv"))      { ve.has0v82 = true;      ve.rail0v82Mv = static_cast<int>(r0v82); }
        const s02a::S02aStatus st = s02a::applyArlMbVoltages(
            *bundle.ecSmbus, *vrm78a, *vrm78b, *vrmB7d, ve, s02a::S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
    }
    if (hasTuneWrite) {
        s02a::ArlMbTuningEdits te;
        if (opts.hasValue("--vcore-ll"))  { te.hasVcoreLl = true;  te.vcoreLl = static_cast<int>(vcoreLl); }
        if (opts.hasValue("--vccsa-ll"))  { te.hasVccsaLl = true;  te.vccsaLl = static_cast<int>(vccsaLl); }
        if (opts.hasValue("--vcore-ocp")) { te.hasVcoreOcp = true; te.vcoreOcp = static_cast<int>(vcoreOcp); }
        if (opts.hasValue("--vccsa-ocp")) { te.hasVccsaOcp = true; te.vccsaOcp = static_cast<int>(vccsaOcp); }
        const s02a::S02aStatus st = s02a::applyArlMbTuning(*vrm78a, *vrm78b, te);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
    }

    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(true)},
        {"voltages_applied", boolean(hasVoltWrite)},
        {"tuning_applied", boolean(hasTuneWrite)}
    });
}

int runBoardVrmNvlMb(const std::string &cmd,
                     const std::vector<std::string> &args,
                     std::ostream &out,
                     const BackendFactory &factory) {
    const std::string sub = "nvl-mb";
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--maximus", "--vzedc", "--tuners", "--vrm-module", "--secondary-multi-rail"
    };
    const std::vector<std::string> keys = {
        "--capture", "--vrm-code", "--vrm-type", "--primary-addr", "--secondary-addr", "--vro-file",
        "--vcore-mv", "--gt-mv", "--vccsa-mv", "--vccio-quiet-mv", "--vccio-mv",
        "--1v8-cpu-mv", "--1v8-soc-mv", "--1v8-quiet-mv", "--vnnaon-mv", "--vnn-quiet-mv",
        "--mc-volt-mv", "--1v8-a-mv", "--0v85-mv", "--1v25-mv",
        "--vcore-offset-mv", "--vcore-ll", "--vccsa-ll", "--vcore-ocp", "--vccsa-ocp",
        "--vmax-mv", "--vmin-mv",
        "--cu-die0-enable", "--cu-die1-enable", "--hub-die-enable", "--ln2-ctl2-enable",
        "--cu-die0-vboost", "--hub-die-vboost", "--cu-die1-vboost",
        "--gamer-ll-mohm", "--iout-scale", "--temp-scale", "--slew-up", "--slew-down"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    const int modeCount = (opts.hasFlag("--vzedc") ? 1 : 0) +
                          (opts.hasFlag("--tuners") ? 1 : 0) +
                          (opts.hasFlag("--vrm-module") ? 1 : 0);
    if (modeCount > 1) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Flags --vzedc, --tuners, and --vrm-module are mutually exclusive",
                              {{"subcommand", quote(sub)}});
    }

    const std::string vrmType = opts.getString("--vrm-type", "auto");
    if (!isValidVrmTypeName(vrmType)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Invalid --vrm-type: " + vrmType,
                              {{"subcommand", quote(sub)}});
    }

    std::uint64_t vrmCodeVal = 0x15u, primaryAddr = 0x40u, secondaryAddr = 0x48u;
    std::int64_t vcoreMv = 0, gtMv = 0, vccsaMv = 0, vccioQuietMv = 0, vccioMv = 0;
    std::int64_t r1v8Cpu = 0, r1v8Soc = 0, r1v8Quiet = 0, vnnaonMv = 0, vnnQuietMv = 0;
    std::int64_t mcVoltMv = 0, r1v8A = 0, r0v85 = 0, r1v25 = 0;
    std::int64_t vcoreOffsetMv = 0, vcoreLl = 1, vccsaLl = 1, vcoreOcp = 0, vccsaOcp = 0;
    std::int64_t vmaxMv = 0, vminMv = 0;
    bool cuDie0En = false, cuDie1En = false, hubDieEn = false, ln2Ctl2En = false;
    std::int64_t cuDie0Vb = 0, hubDieVb = 0, cuDie1Vb = 0;
    double gamerLlMOhm = 0.0;
    std::uint64_t ioutScale = 0u, tempScale = 0u, slewUp = 0u, slewDown = 0u;

    if (!opts.getUInt64("--vrm-code", vrmCodeVal, parseErr, 0xffu, false, 0x15u) ||
        !opts.getUInt64("--primary-addr", primaryAddr, parseErr, 0xffu, false, 0x40u) ||
        !opts.getUInt64("--secondary-addr", secondaryAddr, parseErr, 0xffu, false, 0x48u) ||
        !opts.getInt64("--vcore-mv", vcoreMv, parseErr, -1000, 3000, false, 0) ||
        !opts.getInt64("--gt-mv", gtMv, parseErr, -1000, 3000, false, 0) ||
        !opts.getInt64("--vccsa-mv", vccsaMv, parseErr, -1000, 3000, false, 0) ||
        !opts.getInt64("--vccio-quiet-mv", vccioQuietMv, parseErr, 0, 2500, false, 0) ||
        !opts.getInt64("--vccio-mv", vccioMv, parseErr, 0, 2500, false, 0) ||
        !opts.getInt64("--1v8-cpu-mv", r1v8Cpu, parseErr, 530, 3070, false, 0) ||
        !opts.getInt64("--1v8-soc-mv", r1v8Soc, parseErr, 530, 3400, false, 0) ||
        !opts.getInt64("--1v8-quiet-mv", r1v8Quiet, parseErr, 530, 3070, false, 0) ||
        !opts.getInt64("--vnnaon-mv", vnnaonMv, parseErr, 0, 2400, false, 0) ||
        !opts.getInt64("--vnn-quiet-mv", vnnQuietMv, parseErr, 0, 2400, false, 0) ||
        !opts.getInt64("--mc-volt-mv", mcVoltMv, parseErr, 0, 2370, false, 0) ||
        !opts.getInt64("--1v8-a-mv", r1v8A, parseErr, 530, 3070, false, 0) ||
        !opts.getInt64("--0v85-mv", r0v85, parseErr, 0, 2120, false, 0) ||
        !opts.getInt64("--1v25-mv", r1v25, parseErr, 0, 2520, false, 0) ||
        !opts.getInt64("--vcore-offset-mv", vcoreOffsetMv, parseErr, -1000, 1000, false, 0) ||
        !opts.getInt64("--vcore-ll", vcoreLl, parseErr, 1, 8, false, 1) ||
        !opts.getInt64("--vccsa-ll", vccsaLl, parseErr, 1, 8, false, 1) ||
        !opts.getInt64("--vcore-ocp", vcoreOcp, parseErr, 0, 65535, false, 0) ||
        !opts.getInt64("--vccsa-ocp", vccsaOcp, parseErr, 0, 65535, false, 0) ||
        !opts.getInt64("--vmax-mv", vmaxMv, parseErr, 0, 65535, false, 0) ||
        !opts.getInt64("--vmin-mv", vminMv, parseErr, 0, 65535, false, 0) ||
        !opts.getBool("--cu-die0-enable", cuDie0En, parseErr, false, false) ||
        !opts.getBool("--cu-die1-enable", cuDie1En, parseErr, false, false) ||
        !opts.getBool("--hub-die-enable", hubDieEn, parseErr, false, false) ||
        !opts.getBool("--ln2-ctl2-enable", ln2Ctl2En, parseErr, false, false) ||
        !opts.getInt64("--cu-die0-vboost", cuDie0Vb, parseErr, -127, 127, false, 0) ||
        !opts.getInt64("--hub-die-vboost", hubDieVb, parseErr, -127, 127, false, 0) ||
        !opts.getInt64("--cu-die1-vboost", cuDie1Vb, parseErr, -127, 127, false, 0) ||
        !opts.getDouble("--gamer-ll-mohm", gamerLlMOhm, parseErr, 0.0, 10000.0, false, 0.0) ||
        !opts.getUInt64("--iout-scale", ioutScale, parseErr, 3u, false, 0u) ||
        !opts.getUInt64("--temp-scale", tempScale, parseErr, 1u, false, 0u) ||
        !opts.getUInt64("--slew-up", slewUp, parseErr, 15u, false, 0u) ||
        !opts.getUInt64("--slew-down", slewDown, parseErr, 15u, false, 0u)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, parseErr, {{"subcommand", quote(sub)}});
    }

    const bool hasVoltWrite = opts.hasValue("--vcore-mv") || opts.hasValue("--gt-mv") ||
                              opts.hasValue("--vccsa-mv") || opts.hasValue("--vccio-quiet-mv") ||
                              opts.hasValue("--vccio-mv") || opts.hasValue("--1v8-cpu-mv") ||
                              opts.hasValue("--1v8-soc-mv") || opts.hasValue("--1v8-quiet-mv") ||
                              opts.hasValue("--vnnaon-mv") || opts.hasValue("--vnn-quiet-mv") ||
                              opts.hasValue("--mc-volt-mv") || opts.hasValue("--1v8-a-mv") ||
                              opts.hasValue("--0v85-mv") || opts.hasValue("--1v25-mv");
    const bool hasTuneWrite = opts.hasValue("--vcore-offset-mv") || opts.hasValue("--vcore-ll") ||
                              opts.hasValue("--vccsa-ll") || opts.hasValue("--vcore-ocp") ||
                              opts.hasValue("--vccsa-ocp");
    const bool hasLimitWrite = opts.hasValue("--vmax-mv") || opts.hasValue("--vmin-mv");
    const bool hasTunersWrite = opts.hasValue("--cu-die0-enable") || opts.hasValue("--cu-die1-enable") ||
                                opts.hasValue("--hub-die-enable") || opts.hasValue("--ln2-ctl2-enable") ||
                                opts.hasValue("--cu-die0-vboost") || opts.hasValue("--hub-die-vboost") ||
                                opts.hasValue("--cu-die1-vboost");
    const bool hasModWrite = opts.hasValue("--gamer-ll-mohm") || opts.hasValue("--iout-scale") ||
                             opts.hasValue("--temp-scale") || opts.hasValue("--slew-up") ||
                             opts.hasValue("--slew-down") ||
                             (opts.hasFlag("--vrm-module") && hasLimitWrite);
    const bool hasVro = opts.hasValue("--vro-file");
    const bool hasWrite = hasVoltWrite || hasTuneWrite || hasLimitWrite ||
                          hasTunersWrite || hasModWrite || hasVro;

    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply") || hasWrite) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Cannot combine --capture with live write or --apply options",
                                  {{"subcommand", quote(sub)}});
        }
        const std::vector<std::string> actions = {"nvl-mb", "nvl-mb2", "nvl-tuners", "nvl-vrm-module"};
        return runOfflineCapture(out, cmd, sub, opts.getString("--capture"), actions, false);
    }

    if (hasWrite) {
        std::string gateErr;
        if (r9RequireApplyFlag(opts, "r9-board-vrm nvl-mb write", gateErr) != 0) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, gateErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else if (opts.hasFlag("--apply")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "--apply requires at least one NVL MB write option or --vro-file",
                              {{"subcommand", quote(sub)}});
    }

    // Validate .vro CSV file BEFORE invoking factory()!
    s02a::NvlMbVroProfile vro14;
    s02a::NvlMb2VroProfile vro11;
    if (hasVro) {
        std::string vroText;
        std::string fileErr;
        const int readRc = r9ReadCaptureFileText(opts.getString("--vro-file"), vroText, fileErr);
        if (readRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, readRc, fileErr, {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(false)}
            });
        }
        if (opts.hasFlag("--vzedc")) {
            const s02a::S02aStatus pst = s02a::parseNvlMb2VroCsv(vroText, vro11);
            if (pst.error != 0) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                      !pst.detail.empty() ? pst.detail : "Invalid 11-row NVL MB2 .vro profile",
                                      {{"subcommand", quote(sub)}, {"hardware_accessed", boolean(false)}});
            }
        } else {
            const s02a::S02aStatus pst = s02a::parseNvlMbVroCsv(vroText, vro14);
            if (pst.error != 0) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                      !pst.detail.empty() ? pst.detail : "Invalid 14-row NVL MB .vro profile",
                                      {{"subcommand", quote(sub)}, {"hardware_accessed", boolean(false)}});
            }
        }
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int acqRc = hw.acquire(bundle, &hwErr);
    if (acqRc != 0) {
        return r9EmitEnvelope(out, cmd, 3, acqRc, hwErr, {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(false)}
        });
    }
    {
        const int guardRc = checkIntelLiveGenOrEmit(
            bundle, core::kIntelGenNvl, out, cmd, sub, "command 'nvl-mb'");
        if (guardRc != 0) return guardRc;
    }

    // Mode A: --tuners (nvl_tuners)
    if (opts.hasFlag("--tuners")) {
        s02a::NvlTunersState state;
        s02a::S02aStatus st = s02a::readNvlTuners(*bundle.ec, *bundle.ecSmbus, state);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        if (!hasWrite) {
            return r9EmitEnvelope(out, cmd, 0, 0, "", {
                {"subcommand", quote(sub)},
                {"mode", quote("nvl_tuners")},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"applied", boolean(false)},
                {"cu_die0_enable", boolean(state.cuDie0Enable)},
                {"cu_die1_enable", boolean(state.cuDie1Enable)},
                {"hub_die_enable", boolean(state.hubDieEnable)},
                {"ln2_ctl2_enable", boolean(state.ln2Ctl2Enable)},
                {"cu_die0_vboost", number(state.cuDie0VBoost)},
                {"hub_die_vboost", number(state.hubDieVBoost)},
                {"cu_die1_vboost", number(state.cuDie1VBoost)}
            });
        }

        if (opts.hasValue("--cu-die0-enable"))  state.cuDie0Enable = cuDie0En;
        if (opts.hasValue("--cu-die1-enable"))  state.cuDie1Enable = cuDie1En;
        if (opts.hasValue("--hub-die-enable"))  state.hubDieEnable = hubDieEn;
        if (opts.hasValue("--ln2-ctl2-enable")) state.ln2Ctl2Enable = ln2Ctl2En;
        if (opts.hasValue("--cu-die0-vboost"))  state.cuDie0VBoost = static_cast<int>(cuDie0Vb);
        if (opts.hasValue("--hub-die-vboost"))  state.hubDieVBoost = static_cast<int>(hubDieVb);
        if (opts.hasValue("--cu-die1-vboost"))  state.cuDie1VBoost = static_cast<int>(cuDie1Vb);
        st = s02a::applyNvlTuners(*bundle.ec, *bundle.ecSmbus, state, s02a::S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("nvl_tuners")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(true)},
            {"cu_die0_vboost", number(state.cuDie0VBoost)},
            {"hub_die_vboost", number(state.hubDieVBoost)},
            {"cu_die1_vboost", number(state.cuDie1VBoost)}
        });
    }

    int resolvedVrmCode = static_cast<int>(vrmCodeVal);
    if (!opts.hasFlag("--vrm-module") && !opts.hasFlag("--vzedc") &&
        !opts.hasValue("--vrm-code") && !opts.hasValue("--vrm-type")) {
        const bool amdHost = isAmdPciHost(bundle.lowLevel.get());
        core::R8VrmProbeContext pctx;
        pctx.isAmd = amdHost;
        pctx.isNvl = !amdHost;
        const core::R8VrmCheckResult chk = core::checkVrm(
            *bundle.ec, *bundle.ecSmbus, pctx, bundle.ecPort.get());
        if (chk.error != 0) {
            return r9EmitEnvelope(out, cmd, 3, chk.error, r9ErrnoMessage(chk.error), {
                {"subcommand", quote(sub)},
                {"hardware_accessed", boolean(true)}
            });
        }
        if (chk.vrmCode != 0u) resolvedVrmCode = static_cast<int>(chk.vrmCode);
    }

    const std::uint16_t primaryType = vrmTypeIdFromName(vrmType, resolvedVrmCode);
    std::unique_ptr<core::R8VrmController> primaryVrm = createLiveVrm(
        bundle, primaryType, true, static_cast<std::uint8_t>(primaryAddr), false);
    std::unique_ptr<core::R8VrmController> secondaryVrm = createLiveVrm(
        bundle, core::R8VrmFactory::TypeVrm2308, true, static_cast<std::uint8_t>(secondaryAddr), false);
    if (!primaryVrm || !secondaryVrm) {
        return r9EmitEnvelope(out, cmd, 3, -ENODEV, "Failed to create NVL MB VRM controllers", {
            {"subcommand", quote(sub)},
            {"hardware_accessed", boolean(true)}
        });
    }

    // Mode B: --vrm-module (nvl_vrm_module)
    if (opts.hasFlag("--vrm-module")) {
        s02a::NvlVrmModuleState state;
        s02a::S02aStatus st = s02a::readNvlVrmModule(*primaryVrm, state);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        if (!hasWrite) {
            return r9EmitEnvelope(out, cmd, 0, 0, "", {
                {"subcommand", quote(sub)},
                {"mode", quote("nvl_vrm_module")},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"applied", boolean(false)},
                {"vmin_mv", number(state.vminMv)},
                {"vmax_mv", number(state.vmaxMv)},
                {"gamer_ll_mohm", number(state.gamerLlMOhm)},
                {"iout_scale_idx", number(state.ioutScaleIdx)},
                {"temp_scale_idx", number(state.tempScaleIdx)},
                {"slew_up_idx", number(state.slewUpIdx)},
                {"slew_down_idx", number(state.slewDownIdx)}
            });
        }

        if (opts.hasValue("--vmin-mv"))       state.vminMv = static_cast<int>(vminMv);
        if (opts.hasValue("--vmax-mv"))       state.vmaxMv = static_cast<int>(vmaxMv);
        if (opts.hasValue("--gamer-ll-mohm")) state.gamerLlMOhm = gamerLlMOhm;
        if (opts.hasValue("--iout-scale"))    state.ioutScaleIdx = static_cast<std::uint8_t>(ioutScale);
        if (opts.hasValue("--temp-scale"))    state.tempScaleIdx = static_cast<std::uint8_t>(tempScale);
        if (opts.hasValue("--slew-up"))       state.slewUpIdx = static_cast<std::uint8_t>(slewUp);
        if (opts.hasValue("--slew-down"))     state.slewDownIdx = static_cast<std::uint8_t>(slewDown);
        st = s02a::applyNvlVrmModule(*primaryVrm, state);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("nvl_vrm_module")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(true)},
            {"vmin_mv", number(state.vminMv)},
            {"vmax_mv", number(state.vmaxMv)},
            {"gamer_ll_mohm", number(state.gamerLlMOhm)}
        });
    }

    // Mode C: --vzedc (nvl_mb2 over MB_SMB)
    if (opts.hasFlag("--vzedc")) {
        (void)core::ensureMbSmb(bundle);
        if (!hasWrite) {
            int soc1v8Mv = 1800;
            const s02a::S02aStatus st = s02a::readNvlMbCascaded1v8Soc(*bundle.mbSmb, soc1v8Mv);
            if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
            return r9EmitEnvelope(out, cmd, 0, 0, "", {
                {"subcommand", quote(sub)},
                {"mode", quote("nvl_mb2")},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"applied", boolean(false)},
                {"rail_1v8_soc_mv", number(soc1v8Mv)}
            });
        }
        if (hasVro) {
            const s02a::S02aStatus st = s02a::applyNvlMb2VroProfile(
                *bundle.mbSmb, *primaryVrm, vro11, s02a::S02aExecMode::SafeHardwareWrite);
            if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
        }
        if (hasVoltWrite) {
            s02a::NvlMb2VoltageEdits ve;
            if (opts.hasValue("--vcore-mv"))     { ve.hasVcore = true;    ve.vcoreMv = static_cast<int>(vcoreMv); }
            if (opts.hasValue("--gt-mv"))        { ve.hasGt = true;       ve.gtMv = static_cast<int>(gtMv); }
            if (opts.hasValue("--vccsa-mv"))     { ve.hasVccsa = true;    ve.vccsaMv = static_cast<int>(vccsaMv); }
            if (opts.hasValue("--1v8-cpu-mv"))   { ve.has1v8Cpu = true;   ve.rail1v8CpuMv = static_cast<int>(r1v8Cpu); }
            if (opts.hasValue("--1v8-soc-mv"))   { ve.has1v8Soc = true;   ve.rail1v8SocMv = static_cast<int>(r1v8Soc); }
            if (opts.hasValue("--1v8-quiet-mv")) { ve.has1v8Quiet = true; ve.rail1v8QuietMv = static_cast<int>(r1v8Quiet); }
            if (opts.hasValue("--mc-volt-mv"))   { ve.hasMcVolt = true;   ve.mcVoltMv = static_cast<int>(mcVoltMv); }
            if (opts.hasValue("--1v8-a-mv"))     { ve.has1v8A = true;     ve.rail1v8AMv = static_cast<int>(r1v8A); }
            const s02a::S02aStatus st = s02a::applyNvlMb2Voltages(
                *bundle.mbSmb, *primaryVrm, ve, s02a::S02aExecMode::SafeHardwareWrite);
            if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
        }
        if (hasTuneWrite) {
            s02a::NvlMbTuningEdits te;
            if (opts.hasValue("--vcore-ll"))  { te.hasVcoreLl = true;  te.vcoreLl = static_cast<int>(vcoreLl); }
            if (opts.hasValue("--vccsa-ll"))  { te.hasVccsaLl = true;  te.vccsaLl = static_cast<int>(vccsaLl); }
            if (opts.hasValue("--vcore-ocp")) { te.hasVcoreOcp = true; te.vcoreOcp = static_cast<int>(vcoreOcp); }
            if (opts.hasValue("--vccsa-ocp")) { te.hasVccsaOcp = true; te.vccsaOcp = static_cast<int>(vccsaOcp); }
            const s02a::S02aStatus st = s02a::applyNvlMb2Tuning(*primaryVrm, te);
            if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("nvl_mb2")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(true)},
            {"vro_applied", boolean(hasVro)}
        });
    }

    // Mode D: Default nvl_mb
    const int vrmCode = resolvedVrmCode;
    const bool isVrm0xb56 = (vrmCode == 0x16);
    const bool secondaryMultiRail = opts.hasFlag("--secondary-multi-rail");

    if (!hasWrite) {
        s02a::NvlMbProbeResult probe;
        s02a::S02aStatus st = s02a::probeNvlMbCapabilities(
            *bundle.ec, *bundle.ecSmbus, vrmCode, opts.hasFlag("--maximus"),
            probe, s02a::S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        int soc1v8Mv = 1800;
        st = s02a::readNvlMbCascaded1v8Soc(*bundle.ecSmbus, soc1v8Mv);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);

        std::vector<std::string> hidden;
        if (probe.hideQuietRails) {
            const auto &w = s02a::nvlMbHiddenQuietWidgets();
            hidden.reserve(w.size());
            for (std::size_t i = 0; i < w.size(); ++i) hidden.push_back(w[i]);
        }

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("nvl_mb")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(false)},
            {"vrm_code", quote(r9HexString(static_cast<std::uint64_t>(vrmCode), 1u))},
            {"is_vrm_0xb56", boolean(probe.isVrm0xb56)},
            {"hide_quiet_rails", boolean(probe.hideQuietRails)},
            {"spawn_vrm_module", boolean(probe.spawnVrmModule)},
            {"secondary_vrm_code", quote(r9HexString(probe.secondaryVrmCode, 2u))},
            {"probe_word_0x39", quote(r9HexString(probe.probeWord0x39, 2u))},
            {"rail_1v8_soc_mv", number(soc1v8Mv)},
            {"hidden_quiet_widgets", jsonStringArray(hidden)}
        });
    }

    if (hasVro) {
        const s02a::S02aStatus st = s02a::applyNvlMbVroProfile(
            *bundle.ecSmbus, *primaryVrm, *secondaryVrm, isVrm0xb56, secondaryMultiRail,
            vro14, s02a::S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
    }
    if (hasVoltWrite) {
        s02a::NvlMbVoltageEdits ve;
        if (opts.hasValue("--vcore-mv"))       { ve.hasVcore = true;      ve.vcoreMv = static_cast<int>(vcoreMv); }
        if (opts.hasValue("--gt-mv"))          { ve.hasGt = true;         ve.gtMv = static_cast<int>(gtMv); }
        if (opts.hasValue("--vccsa-mv"))       { ve.hasVccsa = true;      ve.vccsaMv = static_cast<int>(vccsaMv); }
        if (opts.hasValue("--vccio-quiet-mv")) { ve.hasVccioQuiet = true; ve.vccioQuietMv = static_cast<int>(vccioQuietMv); }
        if (opts.hasValue("--vccio-mv"))       { ve.hasVccio = true;      ve.vccioMv = static_cast<int>(vccioMv); }
        if (opts.hasValue("--1v8-cpu-mv"))     { ve.has1v8Cpu = true;     ve.rail1v8CpuMv = static_cast<int>(r1v8Cpu); }
        if (opts.hasValue("--1v8-soc-mv"))     { ve.has1v8Soc = true;     ve.rail1v8SocMv = static_cast<int>(r1v8Soc); }
        if (opts.hasValue("--1v8-quiet-mv"))   { ve.has1v8Quiet = true;   ve.rail1v8QuietMv = static_cast<int>(r1v8Quiet); }
        if (opts.hasValue("--vnnaon-mv"))      { ve.hasVnnaon = true;     ve.vnnaonMv = static_cast<int>(vnnaonMv); }
        if (opts.hasValue("--vnn-quiet-mv"))   { ve.hasVnnQuiet = true;   ve.vnnQuietMv = static_cast<int>(vnnQuietMv); }
        if (opts.hasValue("--mc-volt-mv"))     { ve.hasMcVolt = true;     ve.mcVoltMv = static_cast<int>(mcVoltMv); }
        if (opts.hasValue("--1v8-a-mv"))       { ve.has1v8A = true;       ve.rail1v8AMv = static_cast<int>(r1v8A); }
        if (opts.hasValue("--0v85-mv"))        { ve.has0v85 = true;       ve.rail0v85Mv = static_cast<int>(r0v85); }
        if (opts.hasValue("--1v25-mv"))        { ve.has1v25 = true;       ve.rail1v25Mv = static_cast<int>(r1v25); }
        const s02a::S02aStatus st = s02a::applyNvlMbVoltages(
            *bundle.ecSmbus, *primaryVrm, *secondaryVrm, isVrm0xb56, secondaryMultiRail,
            ve, s02a::S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
    }
    if (hasTuneWrite) {
        s02a::NvlMbTuningEdits te;
        if (opts.hasValue("--vcore-offset-mv")) { te.hasVcoreOffset = true; te.vcoreOffsetMv = static_cast<int>(vcoreOffsetMv); }
        if (opts.hasValue("--vcore-ll"))        { te.hasVcoreLl = true;     te.vcoreLl = static_cast<int>(vcoreLl); }
        if (opts.hasValue("--vccsa-ll"))        { te.hasVccsaLl = true;     te.vccsaLl = static_cast<int>(vccsaLl); }
        if (opts.hasValue("--vcore-ocp"))       { te.hasVcoreOcp = true;    te.vcoreOcp = static_cast<int>(vcoreOcp); }
        if (opts.hasValue("--vccsa-ocp"))       { te.hasVccsaOcp = true;    te.vccsaOcp = static_cast<int>(vccsaOcp); }
        const s02a::S02aStatus st = s02a::applyNvlMbTuning(*primaryVrm, te);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
    }
    if (hasLimitWrite) {
        s02a::NvlMbVLimitEdits le;
        if (opts.hasValue("--vmax-mv")) { le.hasVMax = true; le.vmaxMv = static_cast<int>(vmaxMv); }
        if (opts.hasValue("--vmin-mv")) { le.hasVMin = true; le.vminMv = static_cast<int>(vminMv); }
        const s02a::S02aStatus st = s02a::applyNvlMbVLimits(*primaryVrm, le);
        if (st.error != 0) return emitS02aFailure(out, cmd, sub, st, true);
    }

    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"mode", quote("nvl_mb")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(true)},
        {"vro_applied", boolean(hasVro)},
        {"voltages_applied", boolean(hasVoltWrite)},
        {"tuning_applied", boolean(hasTuneWrite)},
        {"vlimits_applied", boolean(hasLimitWrite)}
    });
}

int runBoardVrm(const std::vector<std::string> &args,
                std::ostream &out,
                const BackendFactory &factory) {
    const std::string cmd = args[0];
    if (args.size() < 2u) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Missing subcommand for r9-board-vrm (expected: asusvrm, vclamp, vlatch, dos, heavy-dos, ring-dos, dyn-edc, fan-read, fan-apply, adl-mb, arl-mb, nvl-mb)",
                              {});
    }
    const std::string sub = args[1];

    if (sub == "asusvrm")   return runBoardVrmAsusVrm(cmd, args, out, factory);
    if (sub == "vclamp")    return runBoardVrmVClamp(cmd, args, out, factory);
    if (sub == "vlatch")    return runBoardVrmVLatch(cmd, args, out, factory);
    if (sub == "dos")       return runBoardVrmDos(cmd, args, out, factory);
    if (sub == "heavy-dos") return runBoardVrmHeavyDos(cmd, args, out, factory);
    if (sub == "ring-dos")  return runBoardVrmRingDos(cmd, args, out, factory);
    if (sub == "dyn-edc")   return runBoardVrmDynEdc(cmd, args, out, factory);
    if (sub == "fan-read")  return runBoardVrmFanRead(cmd, args, out, factory);
    if (sub == "fan-apply") return runBoardVrmFanApply(cmd, args, out, factory);
    if (sub == "adl-mb")    return runBoardVrmAdlMb(cmd, args, out, factory);
    if (sub == "arl-mb")    return runBoardVrmArlMb(cmd, args, out, factory);
    if (sub == "nvl-mb")    return runBoardVrmNvlMb(cmd, args, out, factory);

    return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                          "Unknown r9-board-vrm subcommand: " + sub,
                          {{"subcommand", quote(sub)}});
}

} // namespace

bool isR9D04Command(const std::string &name) {
    return name == "r9-vrm-monitor" || name == "r9-board-vrm";
}

int runR9D04Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    if (args.empty()) {
        return r9EmitEnvelope(out, std::string(), 2, -EINVAL, "Missing D04 command name", {});
    }
    if (args[0] == "r9-vrm-monitor") {
        return runVrmMonitor(args, out, factory);
    }
    if (args[0] == "r9-board-vrm") {
        return runBoardVrm(args, out, factory);
    }
    return r9EmitEnvelope(out, args[0], 2, -EINVAL, "Unknown R9 D04 command: " + args[0], {});
}

const char *r9D04HelpAppendix() {
    return "\nR9 D04 VRM monitor and board tuning commands:\n"
           "  r9-vrm-monitor <vrmread|vrmread-am5|vrmread-free|vrmread-ecram|vrmzenith> [options]\n"
           "                                   Read-only raw VRM telemetry monitors (live or --capture FILE)\n"
           "  r9-board-vrm <asusvrm|vclamp|vlatch|dos|heavy-dos|ring-dos|dyn-edc|fan-read|fan-apply|adl-mb|arl-mb|nvl-mb> [options]\n"
           "                                   Board VRM/Clamp/DOS/Fan/Intel-MB tuning (read default, --apply required for writes, or --capture FILE)\n";
}

} } // namespace octool::cli
