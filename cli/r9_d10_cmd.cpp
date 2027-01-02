// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d10_cmd.h"
#include "r9_cli_common.h"
#include "json.h"
#include "core/amd_umc.h"
#include "core/board_panel.h"
#include "core/r84_s06_ddr5_mem.h"
#include "core/r9_parity_catalog.h"
#include "core/spd.h"

#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#ifdef __linux__
#include <dirent.h>
#endif
#include <fstream>
#include <map>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace cli {

namespace {

const char kCmdName[] = "r9-ddr5-mem";
const char kRcdEcSmbusRefusal[] =
    "DDR5 RCD is not wired to ASUS EC SMBus Port 1 (0xBC/0xBE are motherboard VRMs)";
const char kSprServerI3cLockedDiagnostic[] =
    "No DDR5 SPD/PMIC/RCD devices on PCH SMBus; on Xeon SPR-WS/EMR/GNR "
    "(W790/Eagle Stream), RDIMM SPD/PMIC/RCD sit on CPU-internal I3C "
    "controllers which are BIOS SAI-locked to the host OS after POST.";

std::string trimAscii(const std::string &s) {
    const std::size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    const std::size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1u);
}

bool isAutoKeyword(const std::string &text) {
    const std::string trimmed = trimAscii(text);
    if (trimmed.size() != 4u) return false;
    return (std::tolower(static_cast<unsigned char>(trimmed[0])) == 'a' &&
            std::tolower(static_cast<unsigned char>(trimmed[1])) == 'u' &&
            std::tolower(static_cast<unsigned char>(trimmed[2])) == 't' &&
            std::tolower(static_cast<unsigned char>(trimmed[3])) == 'o');
}

std::vector<std::uint8_t> probeCandidateAddresses(core::R8SmbusI2cTransport &bus,
                                                  const std::uint8_t *candidates,
                                                  std::size_t count) {
    std::vector<std::uint8_t> detected;
    for (std::size_t i = 0; i < count; ++i) {
        if (bus.probeAddress(candidates[i]) == core::R8BusProbeStatus::Hit) {
            detected.push_back(candidates[i]);
        }
    }
    return detected;
}

std::vector<std::string> formatHexAddrArray(const std::vector<std::uint8_t> &addrs) {
    std::vector<std::string> out;
    out.reserve(addrs.size());
    for (std::size_t i = 0; i < addrs.size(); ++i) {
        out.push_back(quote(r9HexString(addrs[i], 1u)));
    }
    return out;
}

std::string bytesToHexLower(const std::uint8_t *data, std::size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2u);
    for (std::size_t i = 0; i < len; ++i) {
        const std::uint8_t b = data[i];
        out.push_back(kHex[(b >> 4u) & 0x0Fu]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

bool parseHexBlob(const std::string &text,
                  std::vector<std::uint8_t> &out,
                  std::string &errorOut,
                  std::size_t maxBytes) {
    out.clear();
    errorOut.clear();
    std::string clean = trimAscii(text);
    if (clean.size() >= 2u && clean[0] == '0' && (clean[1] == 'x' || clean[1] == 'X')) {
        clean.erase(0u, 2u);
    }
    std::string digits;
    digits.reserve(clean.size());
    for (std::size_t i = 0; i < clean.size(); ++i) {
        const char c = clean[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ':' || c == '_') {
            continue;
        }
        if (!std::isxdigit(static_cast<unsigned char>(c))) {
            errorOut = "Invalid hexadecimal character in byte string";
            return false;
        }
        digits.push_back(c);
    }
    if (digits.empty() || (digits.size() % 2u) != 0u) {
        errorOut = "Hexadecimal byte string must have non-zero even length";
        return false;
    }
    const std::size_t byteCount = digits.size() / 2u;
    if (byteCount > maxBytes) {
        errorOut = "Hexadecimal byte string exceeds maximum allowed length";
        return false;
    }
    out.reserve(byteCount);
    for (std::size_t i = 0; i < digits.size(); i += 2u) {
        auto nibble = [](char ch) -> unsigned {
            if (ch >= '0' && ch <= '9') return static_cast<unsigned>(ch - '0');
            if (ch >= 'a' && ch <= 'f') return static_cast<unsigned>(ch - 'a' + 10);
            return static_cast<unsigned>(ch - 'A' + 10);
        };
        const std::uint8_t b =
            static_cast<std::uint8_t>((nibble(digits[i]) << 4u) | nibble(digits[i + 1u]));
        out.push_back(b);
    }
    return true;
}

bool parseByteCsv(const std::string &text,
                  std::vector<std::uint8_t> &out,
                  std::string &errorOut,
                  std::size_t maxCount) {
    out.clear();
    errorOut.clear();
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) {
        errorOut = "Empty byte list";
        return false;
    }
    std::size_t pos = 0u;
    while (pos <= trimmed.size()) {
        const std::size_t comma = trimmed.find(',', pos);
        const std::string tok = trimAscii(
            comma == std::string::npos ? trimmed.substr(pos) : trimmed.substr(pos, comma - pos));
        if (tok.empty()) {
            errorOut = "Empty element in comma-separated byte list";
            return false;
        }
        std::uint64_t val = 0u;
        if (!R9CliOptions::parseUInt64(tok, val, 0xFFu)) {
            errorOut = "Invalid byte value in list: " + tok;
            return false;
        }
        if (out.size() >= maxCount) {
            errorOut = "Byte list exceeds maximum count";
            return false;
        }
        out.push_back(static_cast<std::uint8_t>(val));
        if (comma == std::string::npos) break;
        pos = comma + 1u;
    }
    return !out.empty();
}

bool parseByteListOrHex(const std::string &text,
                        std::vector<std::uint8_t> &out,
                        std::string &errorOut,
                        std::size_t maxBytes) {
    if (text.find(',') != std::string::npos) {
        return parseByteCsv(text, out, errorOut, maxBytes);
    }
    return parseHexBlob(text, out, errorOut, maxBytes);
}

bool parseEditsMap(const std::string &text,
                   std::map<std::string, std::string> &editsOut,
                   std::string &errorOut) {
    editsOut.clear();
    errorOut.clear();
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return true;

    std::size_t pos = 0u;
    while (pos <= trimmed.size()) {
        const std::size_t comma = trimmed.find(',', pos);
        const std::string item = trimAscii(
            comma == std::string::npos ? trimmed.substr(pos) : trimmed.substr(pos, comma - pos));
        const std::size_t eq = item.find('=');
        if (item.empty() || eq == std::string::npos || eq == 0u || eq + 1u >= item.size()) {
            errorOut = "Invalid --edits entry (expected key=value): " + item;
            return false;
        }
        const std::string k = trimAscii(item.substr(0u, eq));
        const std::string v = trimAscii(item.substr(eq + 1u));
        if (k.empty() || v.empty()) {
            errorOut = "Empty key or value in --edits entry: " + item;
            return false;
        }
        editsOut[k] = v;
        if (comma == std::string::npos) break;
        pos = comma + 1u;
    }
    return true;
}

int writeBinaryFile(const std::string &path,
                    const std::vector<std::uint8_t> &bytes,
                    std::string &errorOut) {
    errorOut.clear();
    if (path.empty() || path.find('\0') != std::string::npos) {
        errorOut = "Invalid output file path";
        return -EINVAL;
    }
    std::ofstream output(path.c_str(), std::ios::binary | std::ios::trunc);
    if (!output) {
        errorOut = "Failed to open output file for writing: " + path;
        return -EIO;
    }
    if (!bytes.empty()) {
        output.write(reinterpret_cast<const char *>(bytes.data()),
                     static_cast<std::streamsize>(bytes.size()));
    }
    output.flush();
    if (!output) {
        errorOut = "I/O error while writing output file: " + path;
        return -EIO;
    }
    return 0;
}

bool validateSmbusBusName(const std::string &busName, bool allowSpdAliases, std::string &errOut) {
    if (busName == "auto" || busName == "amd" || busName == "amd-fch-smb" ||
        busName == "intel" || busName == "mb-smb" || busName == "ec-smbus" ||
        busName == "nvl-i2c" || busName == "i2c-dev") {
        return true;
    }
    if (allowSpdAliases && busName == "pch") {
        return true;
    }
    errOut = "Invalid --bus value: " + busName;
    return false;
}

std::string resolveRequestedBus(const R9CliOptions &opts, const char *explicitBaseDefault) {
    if (opts.hasValue("--bus")) {
        return opts.getString("--bus");
    }
    if (opts.hasValue("--smbus-base") || opts.hasFlag("--mmio")) {
        return std::string(explicitBaseDefault);
    }
    return std::string("auto");
}

int readHostPciIdentity(const core::R9LiveTransportBundle &bundle,
                        std::uint32_t &pciIdOut,
                        std::uint16_t &vendorOut) {
    pciIdOut = 0u;
    vendorOut = 0xFFFFu;
    if (!bundle.lowLevel) return -ENODEV;
    const int rc = bundle.lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, pciIdOut);
    if (rc != 0) return rc;
    vendorOut = static_cast<std::uint16_t>(pciIdOut & 0xFFFFu);
    return 0;
}

bool isAmdHostPlatform(const core::R9LiveTransportBundle &bundle) {
    std::uint32_t idReg = 0u;
    std::uint16_t vendor = 0xFFFFu;
    if (readHostPciIdentity(bundle, idReg, vendor) != 0) {
        return false;
    }
    return (idReg != 0xFFFFFFFFu && (vendor == 0x1022u || vendor == 0x1002u));
}

bool isIntelServerHedtPciId(std::uint32_t pciId) {
    if (pciId == 0xFFFFFFFFu) return false;
    const std::uint16_t vid = static_cast<std::uint16_t>(pciId & 0xFFFFu);
    const std::uint16_t did = static_cast<std::uint16_t>((pciId >> 16u) & 0xFFFFu);
    return (vid == 0x8086u && did >= 0x09A0u && did <= 0x09B0u);
}

bool hasLiveCpuidLeaf1(const core::R9LiveTransportBundle &bundle) {
    if (!bundle.lowLevel) return false;
    const core::CpuIdReply r1 = bundle.lowLevel->cpuid(0u, 0x00000001u, 0u);
    return (r1.error == 0 && r1.words[0] != 0u);
}

bool isIntelSprEmrHost(const core::R9LiveTransportBundle &bundle,
                       std::string *genDetailOut = nullptr) {
    if (genDetailOut) genDetailOut->clear();
    if (!hasLiveCpuidLeaf1(bundle)) return false;
    return core::r9RequireIntelLiveGen(
               bundle, core::kIntelGenSpr | core::kIntelGenEmr, genDetailOut) == 0;
}

bool isIntelSprEmrGnrServerHost(const core::R9LiveTransportBundle &bundle) {
    if (!bundle.lowLevel) return false;
    if (core::r9RequireIntelLiveHost(bundle) != 0) return false;
    if (hasLiveCpuidLeaf1(bundle) &&
        core::r9RequireIntelLiveGen(
            bundle,
            core::kIntelGenSpr | core::kIntelGenEmr | core::kIntelGenGnr) == 0) {
        return true;
    }
    std::uint32_t idReg = 0u;
    std::uint16_t vendor = 0xFFFFu;
    if (readHostPciIdentity(bundle, idReg, vendor) == 0 && isIntelServerHedtPciId(idReg)) {
        return true;
    }
    return false;
}

std::string serializeAmdUmcBankTimings(const core::AmdUmcBankTimings &b) {
    return object({
        {"bank", number(static_cast<double>(b.bank))},
        {"refresh_slot", number(static_cast<double>(b.refreshSlot))},
        {"refresh_slot_auto_detected", boolean(b.refreshSlotAutoDetected)},
        {"mclk_mhz", number(static_cast<double>(b.mclkMhz))},
        {"mt_s", number(static_cast<double>(b.mtS))},
        {"tcl", number(static_cast<double>(b.tcl))},
        {"trcdrd", number(static_cast<double>(b.trcdrd))},
        {"trcdwr", number(static_cast<double>(b.trcdwr))},
        {"trp", number(static_cast<double>(b.trp))},
        {"tras", number(static_cast<double>(b.tras))},
        {"trc", number(static_cast<double>(b.trc))},
        {"tfaw", number(static_cast<double>(b.tfaw))},
        {"trfc", number(static_cast<double>(b.trfc))},
        {"trfc2", number(static_cast<double>(b.trfc2))},
        {"trfcsb", number(static_cast<double>(b.trfcsb))},
        {"trfc_valid", boolean(b.trfcValid)},
        {"trefi", number(static_cast<double>(b.trefi))},
        {"twr", number(static_cast<double>(b.twr))},
        {"trtp", number(static_cast<double>(b.trtp))},
        {"trrd_l", number(static_cast<double>(b.trrdL))},
        {"trrd_s", number(static_cast<double>(b.trrdS))},
        {"twtr_l", number(static_cast<double>(b.twtrL))},
        {"twtr_s", number(static_cast<double>(b.twtrS))},
        {"tcwl", number(static_cast<double>(b.tcwl))},
        {"gear_down_en", boolean(b.gearDownEn)},
        {"cmd2t", boolean(b.cmd2t)},
        {"unmapped_registers_skipped", number(static_cast<double>(b.unmappedRegistersSkipped))}
    });
}

#ifdef __linux__
bool hasLinuxPiix4I2cAdapter() {
    DIR *dir = ::opendir("/sys/bus/i2c/devices");
    if (!dir) return false;
    bool found = false;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        const std::string name(ent->d_name);
        if (name.size() <= 4u || name.compare(0u, 4u, "i2c-") != 0) continue;
        std::ifstream f(("/sys/bus/i2c/devices/" + name + "/name").c_str());
        std::string line;
        if (f && std::getline(f, line)) {
            for (std::size_t i = 0; i < line.size(); ++i) {
                line[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(line[i])));
            }
            if (line.find("piix4") != std::string::npos) {
                found = true;
                break;
            }
        }
    }
    ::closedir(dir);
    return found;
}
#endif

bool parseTransportConfig(const R9CliOptions &opts,
                          const std::string &busName,
                          core::R9LiveTransportConfig &cfgOut,
                          std::uint64_t &smbusBaseOut,
                          std::string &errOut) {
    cfgOut = core::R9LiveTransportConfig();
    const bool isMmio = opts.hasFlag("--mmio");
    const bool hasExplicitBase = opts.hasValue("--smbus-base");
    const bool isAmdBus = (busName == "amd" || busName == "amd-fch-smb");
    smbusBaseOut = isMmio ? 0u : static_cast<std::uint64_t>(core::R8MbSmbConfig::DefaultIoBase);

    if (isMmio && isAmdBus) {
        errOut = "--mmio is not supported with AMD FCH SMBus (Port I/O only)";
        return false;
    }

    if (hasExplicitBase) {
        if (!opts.getUInt64("--smbus-base", smbusBaseOut, errOut)) return false;
        if (!isMmio && smbusBaseOut > 0xFFFFu) {
            errOut = "Port I/O --smbus-base must be <= 0xFFFF (pass --mmio for MMIO base)";
            return false;
        }
        if (isMmio && smbusBaseOut == 0u) {
            errOut = "MMIO --smbus-base must be non-zero";
            return false;
        }
        if (isAmdBus && smbusBaseOut == 0u) {
            errOut = "AMD FCH SMBus --smbus-base must be non-zero";
            return false;
        }
    } else if (isMmio) {
        errOut = "--mmio requires explicit --smbus-base address";
        return false;
    }

    if (isMmio) {
        cfgOut.mbSmbConfig.accessMode = core::R8MbSmbAccessMode::Mmio;
        cfgOut.mbSmbConfig.mmioBase = smbusBaseOut;
    } else {
        cfgOut.mbSmbConfig.accessMode = core::R8MbSmbAccessMode::PortIo;
        cfgOut.mbSmbConfig.ioBase = static_cast<std::uint16_t>(smbusBaseOut);
        if (hasExplicitBase && (isAmdBus || busName == "auto") && smbusBaseOut != 0u) {
            cfgOut.amdFchSmbConfig.ioBase = static_cast<std::uint16_t>(smbusBaseOut);
            cfgOut.enableAmdFchSmb = true;
        }
    }

    if (opts.hasValue("--nvl-i2c-base")) {
        std::uint64_t i2cBase = 0u;
        if (!opts.getUInt64("--nvl-i2c-base", i2cBase, errOut)) return false;
        if (i2cBase == 0u) {
            errOut = "--nvl-i2c-base must be non-zero";
            return false;
        }
        cfgOut.nvlI2cConfig.mmioBase = i2cBase;
    }
    return true;
}

int selectAmdSmbusTransport(core::R9LiveTransportBundle &bundle,
                            bool allowI2cDev,
                            bool explicitSmbusBase,
                            std::uint8_t probeAddr,
                            core::R8SmbusI2cTransport *&smbusOut,
                            std::string &resolvedBusOut,
                            std::string &errOut) {
    smbusOut = nullptr;
    resolvedBusOut.clear();

    if (explicitSmbusBase) {
        smbusOut = bundle.amdFchSmb.get();
        if (!smbusOut) {
            errOut = "AMD FCH SMBus transport is unavailable";
            return -ENODEV;
        }
        resolvedBusOut = "amd-fch-smb";
        return 0;
    }

    if (allowI2cDev && bundle.i2cDev) {
#ifdef __linux__
        const bool i2cCandidate = hasLinuxPiix4I2cAdapter();
#else
        const bool i2cCandidate = true;
#endif
        if (i2cCandidate) {
            core::R8BusStatus diag;
            const core::R8BusProbeStatus st = bundle.i2cDev->probeAddress(probeAddr, &diag);
            if (st == core::R8BusProbeStatus::Hit || st == core::R8BusProbeStatus::Miss) {
                smbusOut = bundle.i2cDev.get();
                resolvedBusOut = "i2c-dev";
                return 0;
            }
        }
    }

    int fchErr = 0;
    if (core::ensureAmdFchSmb(bundle, &fchErr) && bundle.amdFchSmb) {
        smbusOut = bundle.amdFchSmb.get();
        resolvedBusOut = "amd-fch-smb";
        return 0;
    }

    errOut = allowI2cDev
                 ? "AMD SMBus unavailable (Linux /dev/i2c PIIX4 and FCH-SMB discovery failed)"
                 : "AMD FCH SMBus controller not detected";
    return (fchErr != 0) ? fchErr : -ENODEV;
}

int selectSmbusTransport(core::R9LiveTransportBundle &bundle,
                         const std::string &busName,
                         bool explicitSmbusBase,
                         bool isMmio,
                         std::uint8_t probeAddr,
                         core::R8SmbusI2cTransport *&smbusOut,
                         std::string &resolvedBusOut,
                         std::string &errOut) {
    smbusOut = nullptr;
    resolvedBusOut = busName;
    if (busName == "auto") {
        if (isAmdHostPlatform(bundle)) {
            if (isMmio) {
                errOut = "--mmio is not supported with AMD FCH SMBus (Port I/O only)";
                return -EINVAL;
            }
            return selectAmdSmbusTransport(
                bundle, true, explicitSmbusBase, probeAddr, smbusOut, resolvedBusOut, errOut);
        }
        if (!explicitSmbusBase && !isMmio) {
            (void)core::ensureMbSmb(bundle);
        }
        smbusOut = bundle.mbSmb.get();
        resolvedBusOut = "mb-smb";
    } else if (busName == "amd") {
        if (isMmio) {
            errOut = "--mmio is not supported with AMD FCH SMBus (Port I/O only)";
            return -EINVAL;
        }
        return selectAmdSmbusTransport(
            bundle, true, explicitSmbusBase, probeAddr, smbusOut, resolvedBusOut, errOut);
    } else if (busName == "amd-fch-smb") {
        if (isMmio) {
            errOut = "--mmio is not supported with AMD FCH SMBus (Port I/O only)";
            return -EINVAL;
        }
        return selectAmdSmbusTransport(
            bundle, false, explicitSmbusBase, probeAddr, smbusOut, resolvedBusOut, errOut);
    } else if (busName == "intel" || busName == "mb-smb") {
        if (!explicitSmbusBase && !isMmio) {
            (void)core::ensureMbSmb(bundle);
        }
        smbusOut = bundle.mbSmb.get();
        resolvedBusOut = busName;
    } else if (busName == "ec-smbus") {
        smbusOut = bundle.ecSmbus.get();
    } else if (busName == "nvl-i2c") {
        smbusOut = bundle.nvlI2c.get();
    } else if (busName == "i2c-dev") {
        smbusOut = bundle.i2cDev.get();
        if (!smbusOut) {
            errOut = "Linux /dev/i2c transport unavailable";
            return -ENODEV;
        }
    } else {
        errOut = "Unsupported SMBus transport: " + busName;
        return -EINVAL;
    }
    if (!smbusOut) {
        errOut = "Selected SMBus transport is unavailable";
        return -ENODEV;
    }
    return 0;
}

int emitSubError(std::ostream &out,
                 const std::string &sub,
                 int code,
                 int err,
                 const std::string &detail,
                 Fields extra = Fields()) {
    Fields data;
    data.push_back(std::make_pair(std::string("subcommand"), quote(sub)));
    for (std::size_t i = 0; i < extra.size(); ++i) {
        data.push_back(extra[i]);
    }
    return r9EmitEnvelope(out, kCmdName, code, err, detail, data);
}

int runOfflineCapture(const std::string &sub,
                      const std::string &capturePath,
                      const std::map<std::string, std::string> &edits,
                      std::ostream &out) {
    std::string jsonText;
    std::string ioErr;
    const int readRc = r9ReadCaptureFileText(capturePath, jsonText, ioErr, core::BoardPanelCaptureMaxBytes);
    if (readRc != 0) {
        return emitSubError(out, sub, 3, readRc, ioErr, {
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    const core::BoardPanelResult res =
        edits.empty()
            ? core::decodeBoardPanelCapture(jsonText)
            : core::simulateBoardPanelEdit(jsonText, edits);
    if (res.error != 0) {
        return emitSubError(out, sub, 3, res.error,
                            res.detail.empty() ? r9ErrnoMessage(res.error) : res.detail, {
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    std::vector<std::string> fieldObjs;
    fieldObjs.reserve(res.fields.size());
    for (std::size_t i = 0; i < res.fields.size(); ++i) {
        const core::BoardPanelField &f = res.fields[i];
        fieldObjs.push_back(object({
            {"control", quote(f.control)},
            {"label", quote(f.label)},
            {"raw", quote(f.raw)},
            {"display", quote(f.display)},
            {"visible", boolean(f.visible)}
        }));
    }

    const Fields data = {
        {"subcommand", quote(sub)},
        {"mode", quote("offline-capture")},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"board", quote(res.board)},
        {"panel", quote(res.panel)},
        {"action", quote(res.action)},
        {"fields", array(fieldObjs)}
    };
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

std::string serializeSpdCrc(const core::SpdCrc &crc) {
    return object({
        {"checked", boolean(crc.checked)},
        {"valid", boolean(crc.valid)},
        {"stored", quote(r9HexString(crc.stored, 2u))},
        {"computed", quote(r9HexString(crc.computed, 2u))}
    });
}

std::string serializeSpdSnapshot(const core::SpdSnapshot &snap) {
    std::vector<std::string> fieldObjs;
    fieldObjs.reserve(snap.fields.size());
    for (std::size_t i = 0; i < snap.fields.size(); ++i) {
        fieldObjs.push_back(object({
            {"name", quote(snap.fields[i].name)},
            {"value", quote(snap.fields[i].value)}
        }));
    }

    std::vector<std::string> casLats;
    casLats.reserve(snap.cas.latencies.size());
    for (std::size_t i = 0; i < snap.cas.latencies.size(); ++i) {
        casLats.push_back(number(static_cast<double>(snap.cas.latencies[i])));
    }

    std::vector<std::string> xmpProfiles;
    xmpProfiles.reserve(snap.xmp.profiles.size());
    for (std::size_t i = 0; i < snap.xmp.profiles.size(); ++i) {
        const core::SpdXmpProfile &p = snap.xmp.profiles[i];
        xmpProfiles.push_back(object({
            {"index", number(static_cast<double>(p.index))},
            {"enabled", boolean(p.enabled)},
            {"name", quote(p.name)},
            {"error", number(static_cast<double>(p.error))},
            {"crc", serializeSpdCrc(p.crc)}
        }));
    }

    std::vector<std::string> expoProfiles;
    expoProfiles.reserve(snap.expo.profiles.size());
    bool expoEnhancedDecoded = false;
    for (std::size_t i = 0; i < snap.expo.profiles.size(); ++i) {
        const core::SpdExpoProfile &p = snap.expo.profiles[i];
        std::vector<std::string> vals;
        vals.reserve(p.values.size());
        for (std::size_t vi = 0; vi < p.values.size(); ++vi) {
            vals.push_back(object({
                {"name", quote(p.values[vi].name)},
                {"value", number(static_cast<double>(p.values[vi].value))},
                {"unit", quote(p.values[vi].unit)}
            }));
        }
        std::vector<std::string> enhanced;
        enhanced.reserve(p.storedEnhancedTimings.size());
        for (std::size_t ei = 0; ei < p.storedEnhancedTimings.size(); ++ei) {
            enhanced.push_back(object({
                {"name", quote(p.storedEnhancedTimings[ei].name)},
                {"value", number(static_cast<double>(p.storedEnhancedTimings[ei].value))},
                {"unit", quote(p.storedEnhancedTimings[ei].unit)}
            }));
        }
        expoEnhancedDecoded = expoEnhancedDecoded || !enhanced.empty();
        expoProfiles.push_back(object({
            {"index", number(static_cast<double>(p.index))},
            {"offset", number(static_cast<double>(p.offset))},
            {"enabled", boolean(p.enabled)},
            {"error", number(static_cast<double>(p.error))},
            {"values", array(vals)},
            {"enhanced_timings_enabled", "null"},
            {"stored_enhanced_timings", array(enhanced)}
        }));
    }

    std::string expoRevisionLabel;
    if (snap.expo.present && snap.expo.crc.checked) {
        if (snap.expo.revision == 0x10u) {
            expoRevisionLabel = "Rev 0x10 (1.0)";
        } else if (snap.expo.revision == 0x11u) {
            expoRevisionLabel = "Rev 0x11 (1.1)";
        } else {
            expoRevisionLabel = "Rev " + r9HexString(snap.expo.revision, 1u);
        }
    }

    return object({
        {"error", number(static_cast<double>(snap.error))},
        {"memory_type", quote(r9HexString(snap.memoryType, 1u))},
        {"crc_checked", boolean(snap.crcChecked)},
        {"crc_valid", boolean(snap.crcValid)},
        {"fields", array(fieldObjs)},
        {"cas", object({
            {"captured", boolean(snap.cas.captured)},
            {"decoded", boolean(snap.cas.decoded)},
            {"latencies", array(casLats)}
        })},
        {"xmp", object({
            {"inspected", boolean(snap.xmp.inspected)},
            {"present", boolean(snap.xmp.present)},
            {"revision", number(static_cast<double>(snap.xmp.revision))},
            {"enabled_mask", quote(r9HexString(snap.xmp.enabledMask, 1u))},
            {"crc", serializeSpdCrc(snap.xmp.crc)},
            {"profiles", array(xmpProfiles)}
        })},
        {"expo", object({
            {"inspected", boolean(snap.expo.inspected)},
            {"present", boolean(snap.expo.present)},
            {"revision", number(static_cast<double>(snap.expo.revision))},
            {"revision_label", quote(expoRevisionLabel)},
            {"error", number(static_cast<double>(snap.expo.error))},
            {"configuration_raw", number(static_cast<double>(snap.expo.configurationRaw))},
            {"features_raw", number(static_cast<double>(snap.expo.featuresRaw))},
            {"enhanced_timings_decoded", boolean(expoEnhancedDecoded)},
            {"crc", serializeSpdCrc(snap.expo.crc)},
            {"profiles", array(expoProfiles)}
        })}
    });
}

std::string serializePmicSettings(const core::PmicSettings &s, bool renHack) {
    const unsigned dispSwa = core::applyRenesasHackReadMv(s.swaMv, renHack);
    const unsigned dispSwb = core::applyRenesasHackReadMv(s.swbMv, renHack);
    return object({
        {"vendor_id", number(static_cast<double>(static_cast<unsigned>(s.vendor)))},
        {"vendor_name", quote(core::pmicVendorName(s.vendor, core::S06ExecutionPolicy::SafeHardwareWrite))},
        {"secure_mode", boolean(s.secureMode)},
        {"swa_step_mv", number(static_cast<double>(s.swaStepMv))},
        {"swb_step_mv", number(static_cast<double>(s.swbStepMv))},
        {"v18_mv", number(static_cast<double>(s.v18Mv))},
        {"v10_mv", number(static_cast<double>(s.v10Mv))},
        {"swa_mv", number(static_cast<double>(s.swaMv))},
        {"swb_mv", number(static_cast<double>(s.swbMv))},
        {"swa_display_mv", number(static_cast<double>(dispSwa))},
        {"swb_display_mv", number(static_cast<double>(dispSwb))},
        {"swc_mv", number(static_cast<double>(s.swcMv))},
        {"fsw_a_khz", number(static_cast<double>(s.fswAKhz))},
        {"fsw_b_khz", number(static_cast<double>(s.fswBKhz))},
        {"fsw_c_khz", number(static_cast<double>(s.fswCKhz))}
    });
}

std::string serializePmicTelemetry(const core::PmicTelemetry &t) {
    return object({
        {"vin_bulk_mv", number(static_cast<double>(t.vinBulkMv))},
        {"v18_mv", number(static_cast<double>(t.v18Mv))},
        {"v10_mv", number(static_cast<double>(t.v10Mv))},
        {"swa_mv", number(static_cast<double>(t.swaMv))},
        {"swb_mv", number(static_cast<double>(t.swbMv))},
        {"swc_mv", number(static_cast<double>(t.swcMv))},
        {"swa_current_a", number(t.swaCurrentA)},
        {"swb_current_a", number(t.swbCurrentA)},
        {"swc_current_a", number(t.swcCurrentA)},
        {"temp_code", number(static_cast<double>(t.tempCode))},
        {"temp_label", quote(t.tempLabel)}
    });
}

bool resolvePmicAddrOption(const R9CliOptions &opts,
                           std::uint8_t &addrOut,
                           std::string &errOut) {
    if (opts.hasValue("--addr") && opts.hasValue("--spd-addr")) {
        errOut = "Cannot specify both --addr and --spd-addr";
        return false;
    }
    if (opts.hasValue("--spd-addr")) {
        std::uint64_t spdVal = 0u;
        if (!opts.getUInt64("--spd-addr", spdVal, errOut, 0xFFu)) return false;
        const std::uint8_t paired = core::dramPmicPairAddress(static_cast<std::uint8_t>(spdVal));
        if (paired == 0u) {
            errOut = "Invalid DDR5 SPD address for PMIC pairing (expected even 0xA0..0xAE)";
            return false;
        }
        addrOut = paired;
        return true;
    }
    std::uint64_t addrVal = 0x90u;
    if (!opts.getUInt64("--addr", addrVal, errOut, 0xFEu, false, 0x90u)) return false;
    addrOut = static_cast<std::uint8_t>(addrVal);
    return true;
}

// ============================================================================
// 1. spd-read
// ============================================================================
int handleSpdRead(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    const std::string sub = "spd-read";
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--mmio", "--release-ec-mux", "--dump-hex", "--check-wp"
    };
    const std::vector<std::string> keys = {
        "--capture", "--addr", "--bus", "--smbus-base", "--nvl-i2c-base", "--out"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if (!opts.positionals().empty()) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCapture(sub, opts.getString("--capture"),
                                 std::map<std::string, std::string>(), out);
    }

    const std::string busName = resolveRequestedBus(opts, "intel");
    if (!validateSmbusBusName(busName, true, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    const bool autoAddr = opts.hasValue("--addr") && isAutoKeyword(opts.getString("--addr"));
    std::uint8_t addr = 0xA0u;
    if (!autoAddr) {
        std::uint64_t addrVal = 0xA0u;
        if (!opts.getUInt64("--addr", addrVal, err, 0xFEu, false, 0xA0u)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        if ((addrVal & 0x01u) != 0u) {
            return emitSubError(out, sub, 2, -EINVAL, "SPD address must be even (e.g. 0xA0..0xAE)");
        }
        addr = static_cast<std::uint8_t>(addrVal);
    }

    core::R9LiveTransportConfig cfg;
    std::uint64_t smbusBase = 0u;
    if (!parseTransportConfig(opts, busName, cfg, smbusBase, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    R9CliLazyHardware hw(factory, cfg);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) {
        return emitSubError(out, sub, 3, acqRc, err.empty() ? r9ErrnoMessage(acqRc) : err);
    }

    core::Ddr5SpdSession session(core::S06ExecutionPolicy::SafeHardwareWrite);
    core::SpdReadReport readRep;
    bool wpChecked = false;
    bool wpEnabled = false;
    int rc = 0;

    bool useIntelPchSpd = (busName == "intel" || busName == "pch");
    std::string resolvedBus = busName;
    core::R8SmbusI2cTransport *smbus = nullptr;
    if (busName == "auto") {
        if (isAmdHostPlatform(bundle)) {
            if (opts.hasFlag("--mmio")) {
                return emitSubError(out, sub, 2, -EINVAL,
                                    "--mmio is not supported with AMD FCH SMBus (Port I/O only)");
            }
            rc = selectAmdSmbusTransport(
                bundle, true, opts.hasValue("--smbus-base"), addr, smbus, resolvedBus, err);
            if (rc != 0) {
                return emitSubError(out, sub, 3, rc, err);
            }
        } else {
            useIntelPchSpd = true;
            resolvedBus = "intel";
        }
    } else if (!useIntelPchSpd) {
        rc = selectSmbusTransport(
            bundle, busName, opts.hasValue("--smbus-base"), opts.hasFlag("--mmio"),
            addr, smbus, resolvedBus, err);
        if (rc != 0) {
            return emitSubError(out, sub, 3, rc, err);
        }
    }

    if (useIntelPchSpd && !opts.hasValue("--smbus-base") && !opts.hasFlag("--mmio")) {
        (void)core::ensureMbSmb(bundle);
    }

    bool ecMuxReleasedEarly = false;
    std::vector<std::uint8_t> detectedAddrs;
    if (autoAddr) {
        if (!useIntelPchSpd && opts.hasFlag("--release-ec-mux")) {
            if (!bundle.ec) {
                return emitSubError(out, sub, 3, -ENODEV,
                                    "EC transport unavailable for --release-ec-mux", {
                    {"bus", quote(resolvedBus)}
                });
            }
            rc = bundle.ec->writeEcRamByte(0u, 0x40u, 0x00u);
            if (rc != 0) {
                return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc), {
                    {"bus", quote(resolvedBus)}
                });
            }
            ecMuxReleasedEarly = true;
        }
        core::R8SmbusI2cTransport *probeBus = useIntelPchSpd ? bundle.mbSmb.get() : smbus;
        if (!probeBus) {
            return emitSubError(out, sub, 3, -ENODEV,
                                "Selected SMBus transport is unavailable for SPD auto-discovery", {
                {"bus", quote(resolvedBus)}
            });
        }
        static const std::uint8_t kSpdCandidates[8] = {
            0xA0u, 0xA2u, 0xA4u, 0xA6u, 0xA8u, 0xAAu, 0xACu, 0xAEu
        };
        detectedAddrs = probeCandidateAddresses(*probeBus, kSpdCandidates, 8u);
        if (detectedAddrs.empty()) {
            const bool sprI3c = isIntelSprEmrGnrServerHost(bundle);
            const std::string detail =
                sprI3c
                    ? (std::string("No DDR5 SPD devices responded on 0xA0..0xAE. ") +
                       kSprServerI3cLockedDiagnostic)
                    : std::string("No DDR5 SPD devices responded on 0xA0..0xAE");
            Fields extra = {
                {"bus", quote(resolvedBus)},
                {"detected_addrs", array(std::vector<std::string>())}
            };
            if (sprI3c) {
                extra.push_back(std::make_pair(std::string("diagnostic"), quote(kSprServerI3cLockedDiagnostic)));
            }
            return emitSubError(out, sub, 3, -ENXIO, detail, extra);
        }
        addr = detectedAddrs.front();
    }

    if (useIntelPchSpd) {
        core::IntelPchSmbusConfig pchCfg;
        if (!opts.hasValue("--smbus-base") && !opts.hasFlag("--mmio") && bundle.mbSmbConcrete) {
            const core::R8MbSmbConfig &smbCfg = bundle.mbSmbConcrete->config();
            pchCfg.isMmio = (smbCfg.accessMode == core::R8MbSmbAccessMode::Mmio);
            pchCfg.baseAddress = pchCfg.isMmio ? smbCfg.mmioBase
                                               : static_cast<std::uint64_t>(smbCfg.ioBase);
        } else {
            pchCfg.isMmio = opts.hasFlag("--mmio");
            pchCfg.baseAddress = smbusBase;
        }
        core::IntelPchSpd5118Transport spdBus(*bundle.lowLevel, pchCfg);
        rc = session.readFromTarget(spdBus, addr, &readRep);
        if (rc == 0 && opts.hasFlag("--check-wp")) {
            wpChecked = true;
            rc = core::checkSpd5118WriteEnabled(
                spdBus, addr, core::S06ExecutionPolicy::SafeHardwareWrite, wpEnabled);
        }
    } else {
        core::AmdSpd5118Transport spdBus(*smbus, *bundle.clock, bundle.ec.get(),
                                         opts.hasFlag("--release-ec-mux") && !ecMuxReleasedEarly);
        rc = session.readFromTarget(spdBus, addr, &readRep);
        if (rc == 0 && opts.hasFlag("--check-wp")) {
            wpChecked = true;
            rc = core::checkSpd5118WriteEnabled(
                spdBus, addr, core::S06ExecutionPolicy::SafeHardwareWrite, wpEnabled);
        }
    }

    if (rc != 0) {
        return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc), {
            {"addr", quote(r9HexString(addr, 1u))},
            {"bus", quote(resolvedBus)}
        });
    }

    std::string outFile = opts.getString("--out");
    if (!outFile.empty()) {
        std::vector<std::uint8_t> binBytes;
        const int encRc = core::encodeDdr5SpdBin(session.image(), binBytes);
        if (encRc != 0) {
            return emitSubError(out, sub, 3, encRc, "Failed to encode 0x450 SPD container");
        }
        const int wrRc = writeBinaryFile(outFile, binBytes, err);
        if (wrRc != 0) {
            return emitSubError(out, sub, 3, wrRc, err);
        }
    }

    const core::SpdSnapshot snap = session.decodeOfflineSnapshot();
    std::vector<std::string> logItems;
    logItems.reserve(readRep.logLines.size());
    for (std::size_t i = 0; i < readRep.logLines.size(); ++i) {
        logItems.push_back(quote(readRep.logLines[i]));
    }

    Fields data = {
        {"subcommand", quote(sub)},
        {"mode", quote("live")},
        {"hardware_accessed", boolean(true)},
        {"addr", quote(r9HexString(addr, 1u))},
        {"pmic_pair_addr", quote(r9HexString(core::dramPmicPairAddress(addr), 1u))},
        {"bus", quote(resolvedBus)},
        {"progress_percent", number(static_cast<double>(readRep.progressPercent))},
        {"mr_bytes", number(static_cast<double>(core::kDdr5SpdMrSize))},
        {"eeprom_bytes", number(static_cast<double>(core::kDdr5SpdEepromSize))},
        {"bin_size", number(static_cast<double>(core::kDdr5SpdBinFileSize))},
        {"spd_decode", serializeSpdSnapshot(snap)},
        {"log", array(logItems)}
    };
    if (autoAddr) {
        data.push_back(std::make_pair(
            std::string("detected_addrs"),
            array(formatHexAddrArray(detectedAddrs))));
    }
    if (wpChecked) {
        data.push_back(std::make_pair(std::string("bios_write_enabled"), boolean(wpEnabled)));
    }
    if (!outFile.empty()) {
        data.push_back(std::make_pair(std::string("saved_file"), quote(outFile)));
    }
    if (opts.hasFlag("--dump-hex")) {
        data.push_back(std::make_pair(
            std::string("mr_hex"),
            quote(bytesToHexLower(session.image().mrRegs.data(), session.image().mrRegs.size()))));
        data.push_back(std::make_pair(
            std::string("eeprom_hex"),
            quote(bytesToHexLower(session.image().eeprom.data(), session.image().eeprom.size()))));
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ============================================================================
// 2. spd-write
// ============================================================================
int handleSpdWrite(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory) {
    const std::string sub = "spd-write";
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--mmio", "--release-ec-mux",
        "--leave-wp-off", "--no-wp-critical", "--asus-jumper"
    };
    const std::vector<std::string> keys = {
        "--capture", "--edits", "--file", "--addr", "--bus",
        "--smbus-base", "--nvl-i2c-base", "--twr-us"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if (!opts.positionals().empty()) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--edits") && !parseEditsMap(opts.getString("--edits"), edits, err)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        return runOfflineCapture(sub, opts.getString("--capture"), edits, out);
    }

    const int applyRc = r9RequireApplyFlag(opts, "r9-ddr5-mem spd-write", err);
    if (applyRc != 0) {
        return emitSubError(out, sub, 2, applyRc, err, {
            {"hardware_accessed", boolean(false)}
        });
    }

    if (!opts.hasValue("--file")) {
        return emitSubError(out, sub, 2, -EINVAL, "Missing required option: --file");
    }
    const std::string busName = resolveRequestedBus(opts, "intel");
    if (!validateSmbusBusName(busName, true, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    std::uint64_t addrVal = 0xA0u;
    if (!opts.getUInt64("--addr", addrVal, err, 0xFEu, false, 0xA0u)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if ((addrVal & 0x01u) != 0u) {
        return emitSubError(out, sub, 2, -EINVAL, "SPD address must be even (e.g. 0xA0..0xAE)");
    }
    std::uint64_t twrUs = 5000u;
    if (!opts.getUInt64("--twr-us", twrUs, err, 100000u, false, 5000u)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    core::R9LiveTransportConfig cfg;
    std::uint64_t smbusBase = 0u;
    if (!parseTransportConfig(opts, busName, cfg, smbusBase, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    std::vector<std::uint8_t> rawBin;
    const int fileRc = r9ReadCaptureFileBytes(
        opts.getString("--file"), rawBin, err, core::kDdr5SpdBinFileSize);
    if (fileRc != 0) {
        return emitSubError(out, sub, 3, fileRc, err, {
            {"hardware_accessed", boolean(false)}
        });
    }

    core::Ddr5SpdSession session(core::S06ExecutionPolicy::SafeHardwareWrite);
    const int loadRc = session.loadBinBytes(rawBin);
    if (loadRc != 0) {
        return emitSubError(out, sub, 3, loadRc,
                            "Invalid 0x450 DDR5 SPD bin file (expected 1104 bytes with 64/1024 headers)", {
            {"hardware_accessed", boolean(false)}
        });
    }

    R9CliLazyHardware hw(factory, cfg);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) {
        return emitSubError(out, sub, 3, acqRc, err.empty() ? r9ErrnoMessage(acqRc) : err);
    }

    core::SpdWriteOptions writeOpts;
    writeOpts.policy = core::S06ExecutionPolicy::SafeHardwareWrite;
    writeOpts.confirmWrite = opts.hasFlag("--apply");
    writeOpts.leaveWriteProtectOff = opts.hasFlag("--leave-wp-off");
    writeOpts.writeProtectCriticalParts = !opts.hasFlag("--no-wp-critical");
    writeOpts.isAsusJumperBoard = opts.hasFlag("--asus-jumper");
    writeOpts.eepromTwrUs = static_cast<std::uint32_t>(twrUs);

    const std::uint8_t addr = static_cast<std::uint8_t>(addrVal);
    bool useIntelPchSpd = (busName == "intel" || busName == "pch");
    std::string resolvedBus = busName;
    core::R8SmbusI2cTransport *smbus = nullptr;
    if (busName == "auto") {
        if (isAmdHostPlatform(bundle)) {
            if (opts.hasFlag("--mmio")) {
                return emitSubError(out, sub, 2, -EINVAL,
                                    "--mmio is not supported with AMD FCH SMBus (Port I/O only)");
            }
            const int selRc = selectAmdSmbusTransport(
                bundle, true, opts.hasValue("--smbus-base"), addr, smbus, resolvedBus, err);
            if (selRc != 0) {
                return emitSubError(out, sub, 3, selRc, err);
            }
        } else {
            useIntelPchSpd = true;
            resolvedBus = "intel";
        }
    } else if (!useIntelPchSpd) {
        const int selRc = selectSmbusTransport(
            bundle, busName, opts.hasValue("--smbus-base"), opts.hasFlag("--mmio"),
            addr, smbus, resolvedBus, err);
        if (selRc != 0) {
            return emitSubError(out, sub, 3, selRc, err);
        }
    }

    core::SpdWriteReport rep;
    if (useIntelPchSpd) {
        core::IntelPchSmbusConfig pchCfg;
        if (!opts.hasValue("--smbus-base") && !opts.hasFlag("--mmio")) {
            (void)core::ensureMbSmb(bundle);
        }
        if (!opts.hasValue("--smbus-base") && !opts.hasFlag("--mmio") && bundle.mbSmbConcrete) {
            const core::R8MbSmbConfig &smbCfg = bundle.mbSmbConcrete->config();
            pchCfg.isMmio = (smbCfg.accessMode == core::R8MbSmbAccessMode::Mmio);
            pchCfg.baseAddress = pchCfg.isMmio ? smbCfg.mmioBase
                                               : static_cast<std::uint64_t>(smbCfg.ioBase);
        } else {
            pchCfg.isMmio = opts.hasFlag("--mmio");
            pchCfg.baseAddress = smbusBase;
        }
        core::IntelPchSpd5118Transport spdBus(*bundle.lowLevel, pchCfg);
        rep = session.writeToTarget(spdBus, addr, writeOpts);
    } else {
        core::AmdSpd5118Transport spdBus(*smbus, *bundle.clock, bundle.ec.get(),
                                         opts.hasFlag("--release-ec-mux"));
        rep = session.writeToTarget(spdBus, addr, writeOpts);
    }

    std::vector<std::string> logItems;
    logItems.reserve(rep.logLines.size());
    for (std::size_t i = 0; i < rep.logLines.size(); ++i) {
        logItems.push_back(quote(rep.logLines[i]));
    }

    const Fields data = {
        {"subcommand", quote(sub)},
        {"mode", quote("live")},
        {"hardware_accessed", boolean(true)},
        {"addr", quote(r9HexString(addr, 1u))},
        {"bus", quote(resolvedBus)},
        {"bios_write_enabled", boolean(rep.biosWriteEnabled)},
        {"any_block_locked", boolean(rep.anyBlockLocked)},
        {"locked_block_mask", quote(r9HexString(rep.lockedBlockMask, 2u))},
        {"hub_mr_regs_blasted", number(static_cast<double>(rep.hubMrRegsBlasted))},
        {"bytes_written", number(static_cast<double>(rep.bytesWritten))},
        {"bytes_skipped_locked", number(static_cast<double>(rep.bytesSkippedLocked))},
        {"readback_mismatch_offset", number(static_cast<double>(rep.readbackMismatchOffset))},
        {"log", array(logItems)}
    };
    if (rep.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, rep.error, r9ErrnoMessage(rep.error), data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ============================================================================
// 3. spd-decode (pure offline)
// ============================================================================
int handleSpdDecode(const std::vector<std::string> &args, std::ostream &out) {
    const std::string sub = "spd-decode";
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json"};
    const std::vector<std::string> keys = {"--file", "--capture", "--hex", "--xmp-name"};
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if (!opts.positionals().empty()) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Unexpected positional argument: " + opts.positionals().front());
    }

    const unsigned srcCount =
        (opts.hasValue("--capture") ? 1u : 0u) +
        (opts.hasValue("--file") ? 1u : 0u) +
        (opts.hasValue("--hex") ? 1u : 0u);
    if (srcCount > 1u) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Specify at most one of --capture, --file, or --hex");
    }
    if (srcCount == 0u && !opts.hasValue("--xmp-name")) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Missing offline input: specify --file, --capture, --hex, or --xmp-name");
    }

    if (opts.hasValue("--capture")) {
        return runOfflineCapture(sub, opts.getString("--capture"),
                                 std::map<std::string, std::string>(), out);
    }

    if (srcCount == 0u) {
        const std::string rawName = opts.getString("--xmp-name");
        const std::string decodedName = core::decodeXmpProfileName(
            reinterpret_cast<const std::uint8_t *>(rawName.data()),
            rawName.size(),
            core::S06ExecutionPolicy::SafeHardwareWrite);
        const Fields data = {
            {"subcommand", quote(sub)},
            {"mode", quote("offline")},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"raw_xmp_name", quote(rawName)},
            {"decoded_xmp_name", quote(decodedName)}
        };
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    std::vector<std::uint8_t> raw;
    if (opts.hasValue("--file")) {
        const int fileRc = r9ReadCaptureFileBytes(opts.getString("--file"), raw, err);
        if (fileRc != 0) {
            return emitSubError(out, sub, 3, fileRc, err, {
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else {
        if (!parseHexBlob(opts.getString("--hex"), raw, err, core::kDdr5SpdBinFileSize)) {
            return emitSubError(out, sub, 2, -EINVAL, err, {
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
    }

    std::string binFormat = "raw_spd_eeprom";
    std::size_t mrBytes = 0u;
    std::size_t eepromBytes = raw.size();
    core::SpdSnapshot snap;

    if (raw.size() == core::kDdr5SpdBinFileSize) {
        core::Ddr5SpdSession session(core::S06ExecutionPolicy::SafeHardwareWrite);
        if (session.loadBinBytes(raw) == 0) {
            binFormat = "ddr5_spd_bin_0x450";
            mrBytes = core::kDdr5SpdMrSize;
            eepromBytes = core::kDdr5SpdEepromSize;
            snap = session.decodeOfflineSnapshot();
        } else {
            return emitSubError(out, sub, 3, -EINVAL,
                                "Invalid 0x450 DDR5 SPD bin header", {
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else {
        snap = core::decodeSpd(raw);
    }

    Fields data = {
        {"subcommand", quote(sub)},
        {"mode", quote("offline")},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"bin_format", quote(binFormat)},
        {"input_bytes", number(static_cast<double>(raw.size()))},
        {"mr_bytes", number(static_cast<double>(mrBytes))},
        {"eeprom_bytes", number(static_cast<double>(eepromBytes))},
        {"spd_decode", serializeSpdSnapshot(snap)}
    };
    if (opts.hasValue("--xmp-name")) {
        const std::string rawName = opts.getString("--xmp-name");
        const std::string decodedName = core::decodeXmpProfileName(
            reinterpret_cast<const std::uint8_t *>(rawName.data()),
            rawName.size(),
            core::S06ExecutionPolicy::SafeHardwareWrite);
        data.push_back(std::make_pair(std::string("decoded_xmp_name"), quote(decodedName)));
    }
    if (snap.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, snap.error, r9ErrnoMessage(snap.error), data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ============================================================================
// 4. pmic-read
// ============================================================================
int handlePmicRead(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory) {
    const std::string sub = "pmic-read";
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--mmio", "--ren-hack", "--detect-ec-ren-hack"
    };
    const std::vector<std::string> keys = {
        "--capture", "--addr", "--spd-addr", "--addrs",
        "--bus", "--smbus-base", "--nvl-i2c-base", "--ec-slots"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if (!opts.positionals().empty()) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCapture(sub, opts.getString("--capture"),
                                 std::map<std::string, std::string>(), out);
    }

    const std::string busName = resolveRequestedBus(opts, "mb-smb");
    if (!validateSmbusBusName(busName, false, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    const bool autoAddr = opts.hasValue("--addr") && isAutoKeyword(opts.getString("--addr"));
    std::vector<std::uint8_t> targetAddrs;
    if (opts.hasValue("--addrs")) {
        if (opts.hasValue("--addr") || opts.hasValue("--spd-addr")) {
            return emitSubError(out, sub, 2, -EINVAL,
                                "Cannot combine --addrs with --addr or --spd-addr");
        }
        if (!parseByteCsv(opts.getString("--addrs"), targetAddrs, err, 8u)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
    } else if (autoAddr) {
        if (opts.hasValue("--spd-addr")) {
            return emitSubError(out, sub, 2, -EINVAL,
                                "Cannot specify both --addr and --spd-addr");
        }
    } else {
        std::uint8_t singleAddr = 0x90u;
        if (!resolvePmicAddrOption(opts, singleAddr, err)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        targetAddrs.push_back(singleAddr);
    }

    std::uint64_t ecSlots = 8u;
    if (!opts.getUInt64("--ec-slots", ecSlots, err, 8u, false, 8u)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    core::R9LiveTransportConfig cfg;
    std::uint64_t smbusBase = 0u;
    if (!parseTransportConfig(opts, busName, cfg, smbusBase, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    R9CliLazyHardware hw(factory, cfg);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) {
        return emitSubError(out, sub, 3, acqRc, err.empty() ? r9ErrnoMessage(acqRc) : err);
    }

    core::R8SmbusI2cTransport *smbus = nullptr;
    std::string resolvedBus;
    const std::uint8_t probeAddr = targetAddrs.empty() ? 0x90u : targetAddrs.front();
    const int selRc = selectSmbusTransport(
        bundle, busName, opts.hasValue("--smbus-base"), opts.hasFlag("--mmio"),
        probeAddr, smbus, resolvedBus, err);
    if (selRc != 0) {
        return emitSubError(out, sub, 3, selRc, err);
    }

    if (autoAddr) {
        static const std::uint8_t kPmicCandidates[8] = {
            0x90u, 0x92u, 0x94u, 0x96u, 0x98u, 0x9Au, 0x9Cu, 0x9Eu
        };
        targetAddrs = probeCandidateAddresses(*smbus, kPmicCandidates, 8u);
        if (targetAddrs.empty()) {
            const bool sprI3c = isIntelSprEmrGnrServerHost(bundle);
            const std::string detail =
                sprI3c
                    ? (std::string("No DDR5 PMIC devices responded on 0x90..0x9E. ") +
                       kSprServerI3cLockedDiagnostic)
                    : std::string("No DDR5 PMIC devices responded on 0x90..0x9E");
            Fields extra = {
                {"bus", quote(resolvedBus)},
                {"detected_addrs", array(std::vector<std::string>())}
            };
            if (sprI3c) {
                extra.push_back(std::make_pair(std::string("diagnostic"), quote(kSprServerI3cLockedDiagnostic)));
            }
            return emitSubError(out, sub, 3, -ENXIO, detail, extra);
        }
    }

    bool renHack = opts.hasFlag("--ren-hack");
    bool ecRenHackDetected = false;
    if (opts.hasFlag("--detect-ec-ren-hack")) {
        const int detRc = core::detectEcPmic2RenHack(
            *bundle.ec, static_cast<unsigned>(ecSlots), ecRenHackDetected);
        if (detRc != 0) {
            return emitSubError(out, sub, 3, detRc, r9ErrnoMessage(detRc));
        }
        if (ecRenHackDetected) renHack = true;
    }

    // R12 live PMIC ADC settle delay (5 ms per mux step; 10 ms initial)
    // prevents off-by-one stale R31 readback on Richtek/Renesas/MPS/Anpec PMIC5000/5010.
    static const unsigned kLivePmicAdcSettleMs = 5u;
    std::vector<core::PmicTelemetry> telVec(targetAddrs.size());
    for (std::size_t i = 0; i < targetAddrs.size(); ++i) {
        const int telRc = core::readPmicTelemetry(
            *smbus, targetAddrs[i], core::S06ExecutionPolicy::SafeHardwareWrite,
            telVec[i], kLivePmicAdcSettleMs);
        if (telRc != 0) {
            return emitSubError(out, sub, 3, telRc, r9ErrnoMessage(telRc), {
                {"addr", quote(r9HexString(targetAddrs[i], 1u))},
                {"bus", quote(resolvedBus)}
            });
        }
    }

    std::vector<std::string> dimmObjs;
    dimmObjs.reserve(targetAddrs.size());
    for (std::size_t i = 0; i < targetAddrs.size(); ++i) {
        core::PmicSettings s;
        const int setRc = core::readPmicSettings(*smbus, targetAddrs[i], s);
        if (setRc != 0) {
            return emitSubError(out, sub, 3, setRc, r9ErrnoMessage(setRc), {
                {"addr", quote(r9HexString(targetAddrs[i], 1u))},
                {"bus", quote(resolvedBus)}
            });
        }
        dimmObjs.push_back(object({
            {"addr", quote(r9HexString(targetAddrs[i], 1u))},
            {"settings", serializePmicSettings(s, renHack)},
            {"telemetry", serializePmicTelemetry(telVec[i])}
        }));
    }

    Fields data = {
        {"subcommand", quote(sub)},
        {"mode", quote("live")},
        {"hardware_accessed", boolean(true)},
        {"bus", quote(resolvedBus)},
        {"ren_hack", boolean(renHack)},
        {"dimm_count", number(static_cast<double>(dimmObjs.size()))},
        {"dimms", array(dimmObjs)}
    };
    if (autoAddr) {
        data.push_back(std::make_pair(
            std::string("detected_addrs"),
            array(formatHexAddrArray(targetAddrs))));
    }
    if (opts.hasFlag("--detect-ec-ren-hack")) {
        data.push_back(std::make_pair(std::string("ec_ren_hack_detected"), boolean(ecRenHackDetected)));
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ============================================================================
// 5. pmic-write (CRITICAL DOUBLE-GATE for outb(0xCF9, 0x0E)!)
// ============================================================================
int handlePmicWrite(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    const std::string sub = "pmic-write";
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--mmio",
        "--ren-hack", "--ren-hack-vdroop", "--high-v-mode",
        "--sync-all", "--maxout-all-limits", "--confirm-maxout",
        "--ec-pmic2", "--clear-vboot-done", "--trigger-pwrgd", "--trigger-plrst",
        "--hard-reset-cf9", "--allow-hard-reset"
    };
    const std::vector<std::string> keys = {
        "--capture", "--edits",
        "--addr", "--spd-addr", "--addrs", "--bus", "--smbus-base", "--nvl-i2c-base",
        "--swa-mv", "--swb-mv", "--swc-mv", "--v18-mv", "--v10-mv",
        "--fsw-a-khz", "--fsw-b-khz", "--fsw-c-khz",
        "--rail", "--target-mv",
        "--sum-current", "--anpec-high-v",
        "--slot", "--enable-mask", "--ocp-a"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if (!opts.positionals().empty()) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--edits") && !parseEditsMap(opts.getString("--edits"), edits, err)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        return runOfflineCapture(sub, opts.getString("--capture"), edits, out);
    }

    // GATE 1: Explicit --apply is mandatory for ALL live pmic-write operations.
    const int applyRc = r9RequireApplyFlag(opts, "r9-ddr5-mem pmic-write", err);
    if (applyRc != 0) {
        return emitSubError(out, sub, 2, applyRc, err, {
            {"hardware_accessed", boolean(false)}
        });
    }

    // GATE 2 (CRITICAL): Any outb(0xCF9, 0x0E) cold-reset trigger MUST be double-gated:
    // NEVER triggered unless BOTH --apply AND --allow-hard-reset are explicitly passed!
    const bool reqHardReset = opts.hasFlag("--hard-reset-cf9");
    const bool allowHardReset = opts.hasFlag("--allow-hard-reset");
    if (reqHardReset && !allowHardReset) {
        return emitSubError(
            out, sub, 2, -EPERM,
            "Cold reset outb(0xCF9, 0x0E) blocked: requires BOTH --apply AND --allow-hard-reset", {
                {"hardware_accessed", boolean(false)},
                {"hard_reset_blocked", boolean(true)}
            });
    }

    // GATE 3 (H09): maxout-all-limits requires explicit --confirm-maxout alongside --apply.
    if (opts.hasFlag("--maxout-all-limits") && !opts.hasFlag("--confirm-maxout")) {
        return emitSubError(
            out, sub, 2, -EPERM,
            "PMIC maxout-all-limits blocked: requires BOTH --apply AND --confirm-maxout", {
                {"hardware_accessed", boolean(false)}
            });
    }

    const bool doClearVboot = opts.hasFlag("--clear-vboot-done");
    const bool doEcPmic2 = opts.hasFlag("--ec-pmic2") || reqHardReset;
    const bool doMaxout = opts.hasFlag("--maxout-all-limits");
    const bool doSyncAll = opts.hasFlag("--sync-all");
    const bool doSumCurrent = opts.hasValue("--sum-current");
    const bool doAnpecRes = opts.hasValue("--anpec-high-v");

    const unsigned specialModes =
        (doClearVboot ? 1u : 0u) + (doEcPmic2 ? 1u : 0u) + (doMaxout ? 1u : 0u) +
        (doSyncAll ? 1u : 0u) + (doSumCurrent ? 1u : 0u) + (doAnpecRes ? 1u : 0u);
    if (specialModes > 1u) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Specify only one pmic-write operation mode per invocation");
    }

    const std::string busName = resolveRequestedBus(opts, "mb-smb");
    if (!validateSmbusBusName(busName, false, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    core::R9LiveTransportConfig cfg;
    std::uint64_t smbusBase = 0u;
    if (!parseTransportConfig(opts, busName, cfg, smbusBase, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    // Pre-validate all mode-specific options BEFORE invoking BackendFactory!
    std::uint8_t singleAddr = 0x90u;
    std::vector<std::uint8_t> syncAddrs;
    bool syncIsSwb = false;
    std::uint64_t syncTargetMv = 0u;
    bool sumCurVal = false;
    bool anpecHighV = false;

    core::EcPmic2ApplyRequest ecReq;
    std::uint64_t optSwa = 0u, optSwb = 0u, optSwc = 0u, optV18 = 0u, optV10 = 0u;
    std::uint64_t optFswA = 0u, optFswB = 0u, optFswC = 0u;

    if (doEcPmic2) {
        std::uint64_t slotVal = 0u;
        std::uint64_t maskVal = 0u;
        double ocpA = 4.0;
        if (!opts.getUInt64("--slot", slotVal, err, 7u, false, 0u) ||
            !opts.getUInt64("--enable-mask", maskVal, err, 0xFFu, false, 0xFFu) ||
            !opts.getDouble("--ocp-a", ocpA, err, 0.0, 7.875, false, 4.0) ||
            !opts.getUInt64("--swa-mv", optSwa, err, 5000u, false, 1100u) ||
            !opts.getUInt64("--swb-mv", optSwb, err, 5000u, false, 1100u) ||
            !opts.getUInt64("--swc-mv", optSwc, err, 5000u, false, 1800u) ||
            !opts.getUInt64("--v18-mv", optV18, err, 3000u, false, 1800u) ||
            !opts.getUInt64("--v10-mv", optV10, err, 2000u, false, 1000u) ||
            !opts.getUInt64("--fsw-a-khz", optFswA, err, 3000u, false, 750u) ||
            !opts.getUInt64("--fsw-b-khz", optFswB, err, 3000u, false, 750u) ||
            !opts.getUInt64("--fsw-c-khz", optFswC, err, 3000u, false, 750u)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        ecReq.slot = static_cast<std::uint8_t>(slotVal);
        ecReq.highVMode = opts.hasFlag("--high-v-mode");
        ecReq.renHack = opts.hasFlag("--ren-hack");
        ecReq.renHackVdroop = opts.hasFlag("--ren-hack-vdroop");
        ecReq.enableMask = static_cast<std::uint8_t>(maskVal);
        ecReq.swaMv = static_cast<unsigned>(optSwa);
        ecReq.swbMv = static_cast<unsigned>(optSwb);
        ecReq.swcMv = static_cast<unsigned>(optSwc);
        ecReq.v18Mv = static_cast<unsigned>(optV18);
        ecReq.v10Mv = static_cast<unsigned>(optV10);
        ecReq.fswAKhz = static_cast<unsigned>(optFswA);
        ecReq.fswBKhz = static_cast<unsigned>(optFswB);
        ecReq.fswCKhz = static_cast<unsigned>(optFswC);
        ecReq.ocpA = ocpA;
        ecReq.triggerPwrgd = opts.hasFlag("--trigger-pwrgd");
        ecReq.triggerPlRst = opts.hasFlag("--trigger-plrst");
        ecReq.requestHardResetCf9 = reqHardReset;
        ecReq.allowHardReset = allowHardReset;
        ecReq.hardResetConfirmed = opts.hasFlag("--apply") && allowHardReset;
    } else if (doSyncAll) {
        if (!opts.hasValue("--addrs")) {
            return emitSubError(out, sub, 2, -EINVAL, "--sync-all requires --addrs");
        }
        if (!parseByteCsv(opts.getString("--addrs"), syncAddrs, err, 8u)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        const std::string rail = opts.getString("--rail", "swa");
        if (rail == "swa") syncIsSwb = false;
        else if (rail == "swb") syncIsSwb = true;
        else return emitSubError(out, sub, 2, -EINVAL, "Invalid --rail (expected swa or swb): " + rail);
        if (!opts.getUInt64("--target-mv", syncTargetMv, err, 5000u, true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
    } else if (doSumCurrent) {
        if (!resolvePmicAddrOption(opts, singleAddr, err) ||
            !opts.getBool("--sum-current", sumCurVal, err, true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
    } else if (doAnpecRes) {
        if (!resolvePmicAddrOption(opts, singleAddr, err) ||
            !opts.getBool("--anpec-high-v", anpecHighV, err, true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
    } else if (doMaxout) {
        if (!resolvePmicAddrOption(opts, singleAddr, err)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
    } else if (!doClearVboot) {
        // Standard PMIC settings write
        if (!resolvePmicAddrOption(opts, singleAddr, err)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        const bool anyField =
            opts.hasValue("--swa-mv") || opts.hasValue("--swb-mv") || opts.hasValue("--swc-mv") ||
            opts.hasValue("--v18-mv") || opts.hasValue("--v10-mv") ||
            opts.hasValue("--fsw-a-khz") || opts.hasValue("--fsw-b-khz") || opts.hasValue("--fsw-c-khz");
        if (!anyField) {
            return emitSubError(out, sub, 2, -EINVAL,
                                "pmic-write requires at least one setting option or mode flag");
        }
        if ((opts.hasValue("--swa-mv") && !opts.getUInt64("--swa-mv", optSwa, err, 5000u)) ||
            (opts.hasValue("--swb-mv") && !opts.getUInt64("--swb-mv", optSwb, err, 5000u)) ||
            (opts.hasValue("--swc-mv") && !opts.getUInt64("--swc-mv", optSwc, err, 5000u)) ||
            (opts.hasValue("--v18-mv") && !opts.getUInt64("--v18-mv", optV18, err, 3000u)) ||
            (opts.hasValue("--v10-mv") && !opts.getUInt64("--v10-mv", optV10, err, 2000u)) ||
            (opts.hasValue("--fsw-a-khz") && !opts.getUInt64("--fsw-a-khz", optFswA, err, 3000u)) ||
            (opts.hasValue("--fsw-b-khz") && !opts.getUInt64("--fsw-b-khz", optFswB, err, 3000u)) ||
            (opts.hasValue("--fsw-c-khz") && !opts.getUInt64("--fsw-c-khz", optFswC, err, 3000u))) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
    }

    R9CliLazyHardware hw(factory, cfg);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) {
        return emitSubError(out, sub, 3, acqRc, err.empty() ? r9ErrnoMessage(acqRc) : err);
    }

    if (doClearVboot) {
        const int rc = core::clearEcPmic2VbootDone(*bundle.ec);
        if (rc != 0) {
            return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"operation", quote("clear-vboot-done")},
            {"hardware_accessed", boolean(true)}
        });
    }

    if (doEcPmic2) {
        core::EcPmic2ApplyReport rep;
        const int rc = core::applyEcPmic2(
            *bundle.ec, *bundle.lowLevel, ecReq,
            core::S06ExecutionPolicy::SafeHardwareWrite, &rep);
        const Fields data = {
            {"subcommand", quote(sub)},
            {"operation", quote("ec-pmic2")},
            {"hardware_accessed", boolean(true)},
            {"slot", number(static_cast<double>(ecReq.slot))},
            {"hard_reset_requested", boolean(ecReq.requestHardResetCf9)},
            {"hard_reset_executed", boolean(rep.hardResetExecuted)}
        };
        if (rc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rc, r9ErrnoMessage(rc), data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    core::R8SmbusI2cTransport *smbus = nullptr;
    std::string resolvedBus;
    const std::uint8_t probeAddr = (doSyncAll && !syncAddrs.empty()) ? syncAddrs.front() : singleAddr;
    const int selRc = selectSmbusTransport(
        bundle, busName, opts.hasValue("--smbus-base"), opts.hasFlag("--mmio"),
        probeAddr, smbus, resolvedBus, err);
    if (selRc != 0) {
        return emitSubError(out, sub, 3, selRc, err);
    }

    if (doMaxout) {
        const int rc = core::executePmicMaxoutAllLimits(
            *smbus, singleAddr, opts.hasFlag("--confirm-maxout"),
            core::S06ExecutionPolicy::SafeHardwareWrite);
        if (rc != 0) {
            return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc), {
                {"addr", quote(r9HexString(singleAddr, 1u))},
                {"bus", quote(resolvedBus)}
            });
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"operation", quote("maxout-all-limits")},
            {"hardware_accessed", boolean(true)},
            {"addr", quote(r9HexString(singleAddr, 1u))},
            {"bus", quote(resolvedBus)}
        });
    }

    if (doSyncAll) {
        const int rc = core::syncAllPmicRailVoltage(
            *smbus, syncAddrs, syncIsSwb, static_cast<unsigned>(syncTargetMv),
            opts.hasFlag("--ren-hack"), core::S06ExecutionPolicy::SafeHardwareWrite);
        if (rc != 0) {
            return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc), {
                {"bus", quote(resolvedBus)}
            });
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"operation", quote("sync-all")},
            {"hardware_accessed", boolean(true)},
            {"bus", quote(resolvedBus)},
            {"rail", quote(syncIsSwb ? "swb" : "swa")},
            {"target_mv", number(static_cast<double>(syncTargetMv))},
            {"dimm_count", number(static_cast<double>(syncAddrs.size()))}
        });
    }

    if (doSumCurrent) {
        const int rc = core::setPmicSumCurrent(
            *smbus, singleAddr, sumCurVal, core::S06ExecutionPolicy::SafeHardwareWrite);
        if (rc != 0) {
            return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc), {
                {"bus", quote(resolvedBus)}
            });
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"operation", quote("sum-current")},
            {"hardware_accessed", boolean(true)},
            {"addr", quote(r9HexString(singleAddr, 1u))},
            {"bus", quote(resolvedBus)},
            {"enabled", boolean(sumCurVal)}
        });
    }

    if (doAnpecRes) {
        const int rc = core::switchPmicAnpecResolution(
            *smbus, singleAddr, anpecHighV, core::S06ExecutionPolicy::SafeHardwareWrite);
        if (rc != 0) {
            return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc), {
                {"bus", quote(resolvedBus)}
            });
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"operation", quote("anpec-resolution")},
            {"hardware_accessed", boolean(true)},
            {"addr", quote(r9HexString(singleAddr, 1u))},
            {"bus", quote(resolvedBus)},
            {"high_v_mode", boolean(anpecHighV)}
        });
    }

    // Standard PMIC settings write (read-modify-write preserving unspecified fields).
    core::PmicSettings cur;
    int rc = core::readPmicSettings(*smbus, singleAddr, cur);
    if (rc != 0) {
        return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc), {
            {"addr", quote(r9HexString(singleAddr, 1u))},
            {"bus", quote(resolvedBus)}
        });
    }
    const bool renHack = opts.hasFlag("--ren-hack");
    if (opts.hasValue("--swa-mv")) {
        unsigned hwMv = 0u;
        rc = core::encodeRenesasHackWriteMv(
            static_cast<unsigned>(optSwa), renHack,
            core::S06ExecutionPolicy::SafeHardwareWrite, hwMv);
        if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
        cur.swaMv = hwMv;
    }
    if (opts.hasValue("--swb-mv")) {
        unsigned hwMv = 0u;
        rc = core::encodeRenesasHackWriteMv(
            static_cast<unsigned>(optSwb), renHack,
            core::S06ExecutionPolicy::SafeHardwareWrite, hwMv);
        if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
        cur.swbMv = hwMv;
    }
    if (opts.hasValue("--swc-mv")) cur.swcMv = static_cast<unsigned>(optSwc);
    if (opts.hasValue("--v18-mv")) cur.v18Mv = static_cast<unsigned>(optV18);
    if (opts.hasValue("--v10-mv")) cur.v10Mv = static_cast<unsigned>(optV10);
    if (opts.hasValue("--fsw-a-khz")) cur.fswAKhz = static_cast<unsigned>(optFswA);
    if (opts.hasValue("--fsw-b-khz")) cur.fswBKhz = static_cast<unsigned>(optFswB);
    if (opts.hasValue("--fsw-c-khz")) cur.fswCKhz = static_cast<unsigned>(optFswC);

    rc = core::writePmicSettings(
        *smbus, singleAddr, cur, core::S06ExecutionPolicy::SafeHardwareWrite);
    if (rc != 0) {
        return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc), {
            {"addr", quote(r9HexString(singleAddr, 1u))},
            {"bus", quote(resolvedBus)}
        });
    }

    core::PmicSettings readback;
    rc = core::readPmicSettings(*smbus, singleAddr, readback);
    if (rc != 0) {
        return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc), {
            {"addr", quote(r9HexString(singleAddr, 1u))},
            {"bus", quote(resolvedBus)}
        });
    }

    return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"operation", quote("write-settings")},
        {"hardware_accessed", boolean(true)},
        {"addr", quote(r9HexString(singleAddr, 1u))},
        {"bus", quote(resolvedBus)},
        {"ren_hack", boolean(renHack)},
        {"settings", serializePmicSettings(readback, renHack)}
    });
}

// ============================================================================
// 6. pmic-raw (read default; write requires --apply)
// ============================================================================
int handlePmicRaw(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    const std::string sub = "pmic-raw";
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--mmio", "--write"};
    const std::vector<std::string> keys = {
        "--capture", "--addr", "--spd-addr", "--bus",
        "--smbus-base", "--nvl-i2c-base", "--count", "--reg", "--value"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if (!opts.positionals().empty()) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCapture(sub, opts.getString("--capture"),
                                 std::map<std::string, std::string>(), out);
    }

    const bool isWrite = opts.hasFlag("--write") || opts.hasValue("--value");
    if (isWrite) {
        const int applyRc = r9RequireApplyFlag(opts, "r9-ddr5-mem pmic-raw write", err);
        if (applyRc != 0) {
            return emitSubError(out, sub, 2, applyRc, err, {
                {"hardware_accessed", boolean(false)}
            });
        }
    }

    const std::string busName = resolveRequestedBus(opts, "mb-smb");
    if (!validateSmbusBusName(busName, false, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    const bool autoAddr = opts.hasValue("--addr") && isAutoKeyword(opts.getString("--addr"));
    if (autoAddr) {
        if (isWrite) {
            return emitSubError(out, sub, 2, -EINVAL,
                                "--addr auto is read-only; specify an explicit PMIC address for writes");
        }
        if (opts.hasValue("--spd-addr")) {
            return emitSubError(out, sub, 2, -EINVAL,
                                "Cannot specify both --addr and --spd-addr");
        }
    }
    std::uint8_t addr = 0x90u;
    if (!autoAddr && !resolvePmicAddrOption(opts, addr, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    std::uint64_t regVal = 0u;
    std::uint64_t valByte = 0u;
    std::uint64_t countVal = 0x40u;
    if (isWrite) {
        if (!opts.getUInt64("--reg", regVal, err, 0xFFu, true) ||
            !opts.getUInt64("--value", valByte, err, 0xFFu, true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
    } else {
        if (!opts.getUInt64("--count", countVal, err, 256u, false, 0x40u) || countVal == 0u) {
            return emitSubError(out, sub, 2, -EINVAL,
                                err.empty() ? "--count must be in range 1..256" : err);
        }
        if (opts.hasValue("--reg") && !opts.getUInt64("--reg", regVal, err, 0xFFu)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
    }

    core::R9LiveTransportConfig cfg;
    std::uint64_t smbusBase = 0u;
    if (!parseTransportConfig(opts, busName, cfg, smbusBase, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    R9CliLazyHardware hw(factory, cfg);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) {
        return emitSubError(out, sub, 3, acqRc, err.empty() ? r9ErrnoMessage(acqRc) : err);
    }

    core::R8SmbusI2cTransport *smbus = nullptr;
    std::string resolvedBus;
    const int selRc = selectSmbusTransport(
        bundle, busName, opts.hasValue("--smbus-base"), opts.hasFlag("--mmio"),
        addr, smbus, resolvedBus, err);
    if (selRc != 0) {
        return emitSubError(out, sub, 3, selRc, err);
    }

    std::vector<std::uint8_t> detectedAddrs;
    if (autoAddr) {
        static const std::uint8_t kPmicCandidates[8] = {
            0x90u, 0x92u, 0x94u, 0x96u, 0x98u, 0x9Au, 0x9Cu, 0x9Eu
        };
        detectedAddrs = probeCandidateAddresses(*smbus, kPmicCandidates, 8u);
        if (detectedAddrs.empty()) {
            const bool sprI3c = isIntelSprEmrGnrServerHost(bundle);
            const std::string detail =
                sprI3c
                    ? (std::string("No DDR5 PMIC devices responded on 0x90..0x9E. ") +
                       kSprServerI3cLockedDiagnostic)
                    : std::string("No DDR5 PMIC devices responded on 0x90..0x9E");
            Fields extra = {
                {"bus", quote(resolvedBus)},
                {"detected_addrs", array(std::vector<std::string>())}
            };
            if (sprI3c) {
                extra.push_back(std::make_pair(std::string("diagnostic"), quote(kSprServerI3cLockedDiagnostic)));
            }
            return emitSubError(out, sub, 3, -ENXIO, detail, extra);
        }
        addr = detectedAddrs.front();
    }

    core::PmicRawController ctrl(core::S06ExecutionPolicy::SafeHardwareWrite);
    if (isWrite) {
        const int wrRc = ctrl.writeRawRegister(
            *smbus, addr, static_cast<std::uint8_t>(regVal), static_cast<std::uint8_t>(valByte));
        if (wrRc != 0) {
            return emitSubError(out, sub, 3, wrRc, r9ErrnoMessage(wrRc), {
                {"addr", quote(r9HexString(addr, 1u))},
                {"bus", quote(resolvedBus)}
            });
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("write")},
            {"hardware_accessed", boolean(true)},
            {"addr", quote(r9HexString(addr, 1u))},
            {"bus", quote(resolvedBus)},
            {"reg", quote(r9HexString(regVal, 1u))},
            {"value", quote(r9HexString(valByte, 1u))}
        });
    }

    std::size_t readCount = static_cast<std::size_t>(countVal);
    if (opts.hasValue("--reg") && regVal >= readCount) {
        readCount = static_cast<std::size_t>(regVal) + 1u;
    }
    const int rdRc = ctrl.refreshRegisters(*smbus, addr, readCount);
    if (rdRc != 0) {
        return emitSubError(out, sub, 3, rdRc, r9ErrnoMessage(rdRc), {
            {"addr", quote(r9HexString(addr, 1u))},
            {"bus", quote(resolvedBus)}
        });
    }

    const std::vector<std::uint8_t> &regs = ctrl.cachedRegisters();
    std::vector<std::string> regHex;
    regHex.reserve(regs.size());
    for (std::size_t i = 0; i < regs.size(); ++i) {
        regHex.push_back(quote(r9HexString(regs[i], 1u)));
    }

    Fields data = {
        {"subcommand", quote(sub)},
        {"mode", quote("read")},
        {"hardware_accessed", boolean(true)},
        {"addr", quote(r9HexString(addr, 1u))},
        {"bus", quote(resolvedBus)},
        {"max_supported_dimms", number(static_cast<double>(ctrl.maxSupportedDimms()))},
        {"register_count", number(static_cast<double>(regs.size()))},
        {"registers", array(regHex)}
    };
    if (autoAddr) {
        data.push_back(std::make_pair(
            std::string("detected_addrs"), array(formatHexAddrArray(detectedAddrs))));
    }
    if (opts.hasValue("--reg")) {
        data.push_back(std::make_pair(std::string("selected_reg"), quote(r9HexString(regVal, 1u))));
        data.push_back(std::make_pair(
            std::string("selected_value"),
            quote(r9HexString(regs[static_cast<std::size_t>(regVal)], 1u))));
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ============================================================================
// 7. ckd-read
// ============================================================================
int handleCkdRead(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    const std::string sub = "ckd-read";
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--mmio", "--discover"};
    const std::vector<std::string> keys = {
        "--capture", "--addr", "--spd-addrs", "--bus", "--smbus-base", "--nvl-i2c-base"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if (!opts.positionals().empty()) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCapture(sub, opts.getString("--capture"),
                                 std::map<std::string, std::string>(), out);
    }

    const std::string busName = resolveRequestedBus(opts, "mb-smb");
    if (!validateSmbusBusName(busName, false, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    std::uint64_t addrVal = 0xB0u;
    if (!opts.getUInt64("--addr", addrVal, err, 0xFEu, false, 0xB0u)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    std::vector<std::uint8_t> spdAddrs;
    if (opts.hasValue("--spd-addrs")) {
        if (!parseByteCsv(opts.getString("--spd-addrs"), spdAddrs, err, 8u)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
    } else {
        static const std::uint8_t kDefaultSpds[8] = {
            0xA0u, 0xA2u, 0xA4u, 0xA6u, 0xA8u, 0xAAu, 0xACu, 0xAEu
        };
        spdAddrs.assign(kDefaultSpds, kDefaultSpds + 8u);
    }

    core::R9LiveTransportConfig cfg;
    std::uint64_t smbusBase = 0u;
    if (!parseTransportConfig(opts, busName, cfg, smbusBase, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    R9CliLazyHardware hw(factory, cfg);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) {
        return emitSubError(out, sub, 3, acqRc, err.empty() ? r9ErrnoMessage(acqRc) : err);
    }

    core::R8SmbusI2cTransport *smbus = nullptr;
    std::string resolvedBus;
    const std::uint8_t probeAddr =
        (opts.hasFlag("--discover") && !spdAddrs.empty())
            ? static_cast<std::uint8_t>(spdAddrs.front() | 0x10u)
            : static_cast<std::uint8_t>(addrVal);
    const int selRc = selectSmbusTransport(
        bundle, busName, opts.hasValue("--smbus-base"), opts.hasFlag("--mmio"),
        probeAddr, smbus, resolvedBus, err);
    if (selRc != 0) {
        return emitSubError(out, sub, 3, selRc, err);
    }

    auto serializeCkdRegs = [](const std::array<std::uint8_t, 25> &regs) -> std::string {
        std::vector<std::string> items;
        items.reserve(core::kDdr5CkdRegCount);
        for (std::size_t i = 0; i < core::kDdr5CkdRegCount; ++i) {
            items.push_back(object({
                {"index", number(static_cast<double>(i))},
                {"offset", quote(r9HexString(core::kDdr5CkdRegOffsets[i], 1u))},
                {"value", quote(r9HexString(regs[i], 1u))}
            }));
        }
        return array(items);
    };

    if (opts.hasFlag("--discover")) {
        const std::vector<std::uint8_t> found = core::discoverDdr5CkdAddresses(*smbus, spdAddrs);
        std::vector<std::string> addrHex;
        std::vector<std::string> devices;
        addrHex.reserve(found.size());
        devices.reserve(found.size());
        for (std::size_t i = 0; i < found.size(); ++i) {
            addrHex.push_back(quote(r9HexString(found[i], 1u)));
            std::array<std::uint8_t, 25> regs;
            const int rdRc = core::readDdr5CkdRegs(*smbus, found[i], regs);
            if (rdRc != 0) {
                return emitSubError(out, sub, 3, rdRc, r9ErrnoMessage(rdRc));
            }
            devices.push_back(object({
                {"addr", quote(r9HexString(found[i], 1u))},
                {"reg_count", number(static_cast<double>(core::kDdr5CkdRegCount))},
                {"registers", serializeCkdRegs(regs)}
            }));
        }
        Fields data = {
            {"subcommand", quote(sub)},
            {"mode", quote("discover")},
            {"hardware_accessed", boolean(true)},
            {"bus", quote(resolvedBus)},
            {"discovered_addrs", array(addrHex)},
            {"devices", array(devices)}
        };
        if (found.empty() && isIntelSprEmrGnrServerHost(bundle)) {
            data.push_back(std::make_pair(std::string("diagnostic"), quote(kSprServerI3cLockedDiagnostic)));
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    const std::uint8_t addr = static_cast<std::uint8_t>(addrVal);
    std::array<std::uint8_t, 25> regs;
    const int rdRc = core::readDdr5CkdRegs(*smbus, addr, regs);
    if (rdRc != 0) {
        return emitSubError(out, sub, 3, rdRc, r9ErrnoMessage(rdRc), {
            {"addr", quote(r9HexString(addr, 1u))},
            {"bus", quote(resolvedBus)}
        });
    }

    return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"mode", quote("live")},
        {"hardware_accessed", boolean(true)},
        {"addr", quote(r9HexString(addr, 1u))},
        {"bus", quote(resolvedBus)},
        {"reg_count", number(static_cast<double>(core::kDdr5CkdRegCount))},
        {"registers", serializeCkdRegs(regs)}
    });
}

// ============================================================================
// 8. ckd-write
// ============================================================================
int handleCkdWrite(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory) {
    const std::string sub = "ckd-write";
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--mmio"};
    const std::vector<std::string> keys = {
        "--capture", "--edits", "--addr", "--bus", "--smbus-base", "--nvl-i2c-base",
        "--regs", "--file", "--reg-index", "--offset", "--value"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if (!opts.positionals().empty()) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--edits") && !parseEditsMap(opts.getString("--edits"), edits, err)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        return runOfflineCapture(sub, opts.getString("--capture"), edits, out);
    }

    const int applyRc = r9RequireApplyFlag(opts, "r9-ddr5-mem ckd-write", err);
    if (applyRc != 0) {
        return emitSubError(out, sub, 2, applyRc, err, {
            {"hardware_accessed", boolean(false)}
        });
    }

    const std::string busName = resolveRequestedBus(opts, "mb-smb");
    if (!validateSmbusBusName(busName, false, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    std::uint64_t addrVal = 0xB0u;
    if (!opts.getUInt64("--addr", addrVal, err, 0xFEu, false, 0xB0u)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    core::R9LiveTransportConfig cfg;
    std::uint64_t smbusBase = 0u;
    if (!parseTransportConfig(opts, busName, cfg, smbusBase, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    const bool hasFullRegs = opts.hasValue("--regs");
    const bool hasFile = opts.hasValue("--file");
    const bool hasSingle = opts.hasValue("--reg-index") || opts.hasValue("--offset");
    const unsigned modeCount =
        (hasFullRegs ? 1u : 0u) + (hasFile ? 1u : 0u) + (hasSingle ? 1u : 0u);
    if (modeCount != 1u) {
        return emitSubError(
            out, sub, 2, -EINVAL,
            "Specify exactly one of --regs, --file, or (--reg-index|--offset with --value)");
    }

    std::array<std::uint8_t, 25> fullRegs;
    fullRegs.fill(0u);
    std::size_t singleIdx = 0u;
    std::uint64_t singleVal = 0u;

    if (hasFullRegs) {
        std::vector<std::uint8_t> parsed;
        if (!parseByteListOrHex(opts.getString("--regs"), parsed, err, core::kDdr5CkdRegCount)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        if (parsed.size() != core::kDdr5CkdRegCount) {
            return emitSubError(out, sub, 2, -EINVAL,
                                "CKD --regs must contain exactly 25 bytes");
        }
        for (std::size_t i = 0; i < core::kDdr5CkdRegCount; ++i) fullRegs[i] = parsed[i];
    } else if (hasFile) {
        std::vector<std::uint8_t> raw;
        const int fRc = r9ReadCaptureFileBytes(
            opts.getString("--file"), raw, err, core::kDdr5CkdRegCount);
        if (fRc != 0) {
            return emitSubError(out, sub, 3, fRc, err, {{"hardware_accessed", boolean(false)}});
        }
        if (raw.size() != core::kDdr5CkdRegCount) {
            return emitSubError(out, sub, 3, -EINVAL,
                                "CKD --file must contain exactly 25 bytes",
                                {{"hardware_accessed", boolean(false)}});
        }
        for (std::size_t i = 0; i < core::kDdr5CkdRegCount; ++i) fullRegs[i] = raw[i];
    } else {
        if (opts.hasValue("--reg-index") && opts.hasValue("--offset")) {
            return emitSubError(out, sub, 2, -EINVAL, "Specify either --reg-index or --offset, not both");
        }
        if (!opts.getUInt64("--value", singleVal, err, 0xFFu, true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        if (opts.hasValue("--reg-index")) {
            std::uint64_t idx = 0u;
            if (!opts.getUInt64("--reg-index", idx, err, core::kDdr5CkdRegCount - 1u, true)) {
                return emitSubError(out, sub, 2, -EINVAL, err);
            }
            singleIdx = static_cast<std::size_t>(idx);
        } else {
            std::uint64_t offVal = 0u;
            if (!opts.getUInt64("--offset", offVal, err, 0xFFu, true)) {
                return emitSubError(out, sub, 2, -EINVAL, err);
            }
            bool matched = false;
            for (std::size_t i = 0; i < core::kDdr5CkdRegCount; ++i) {
                if (core::kDdr5CkdRegOffsets[i] == static_cast<std::uint8_t>(offVal)) {
                    singleIdx = i;
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                return emitSubError(out, sub, 2, -EINVAL,
                                    "Invalid CKD register offset (expected 0x00..0x07, 0x28..0x29, or 0x40..0x4E)");
            }
        }
    }

    R9CliLazyHardware hw(factory, cfg);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) {
        return emitSubError(out, sub, 3, acqRc, err.empty() ? r9ErrnoMessage(acqRc) : err);
    }

    const std::uint8_t addr = static_cast<std::uint8_t>(addrVal);
    core::R8SmbusI2cTransport *smbus = nullptr;
    std::string resolvedBus;
    const int selRc = selectSmbusTransport(
        bundle, busName, opts.hasValue("--smbus-base"), opts.hasFlag("--mmio"),
        addr, smbus, resolvedBus, err);
    if (selRc != 0) {
        return emitSubError(out, sub, 3, selRc, err);
    }

    if (hasSingle) {
        const int rdRc = core::readDdr5CkdRegs(*smbus, addr, fullRegs);
        if (rdRc != 0) {
            return emitSubError(out, sub, 3, rdRc, r9ErrnoMessage(rdRc));
        }
        fullRegs[singleIdx] = static_cast<std::uint8_t>(singleVal);
    }

    const int wrRc = core::writeDdr5CkdRegs(*smbus, addr, fullRegs);
    if (wrRc != 0) {
        return emitSubError(out, sub, 3, wrRc, r9ErrnoMessage(wrRc));
    }

    std::vector<std::string> hexArr;
    hexArr.reserve(core::kDdr5CkdRegCount);
    for (std::size_t i = 0; i < core::kDdr5CkdRegCount; ++i) {
        hexArr.push_back(quote(r9HexString(fullRegs[i], 1u)));
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"mode", quote("live")},
        {"hardware_accessed", boolean(true)},
        {"addr", quote(r9HexString(addr, 1u))},
        {"bus", quote(resolvedBus)},
        {"reg_count", number(static_cast<double>(core::kDdr5CkdRegCount))},
        {"registers", array(hexArr)}
    });
}

// ============================================================================
// 9. rcd-read
// ============================================================================
int handleRcdRead(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    const std::string sub = "rcd-read";
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--mmio", "--discover", "--dump-text"};
    const std::vector<std::string> keys = {
        "--capture", "--addr", "--bus", "--smbus-base", "--nvl-i2c-base",
        "--channel", "--page", "--reg", "--lo-bit", "--hi-bit"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if (!opts.positionals().empty()) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCapture(sub, opts.getString("--capture"),
                                 std::map<std::string, std::string>(), out);
    }

    const std::string busName = resolveRequestedBus(opts, "mb-smb");
    if (!validateSmbusBusName(busName, false, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    std::uint64_t addrVal = 0xB0u;
    if (!opts.getUInt64("--addr", addrVal, err, 0xFEu, false, 0xB0u)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    const bool dwordMode = opts.hasValue("--reg");
    std::uint64_t chVal = 0u, pageVal = 0u, regVal = 0u, loBit = 0u, hiBit = 7u;
    if (dwordMode) {
        if (!opts.getUInt64("--channel", chVal, err, 1u, false, 0u) ||
            !opts.getUInt64("--page", pageVal, err, 5u, false, 0u) ||
            !opts.getUInt64("--reg", regVal, err, 0x7Fu, true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        if (opts.hasValue("--lo-bit") || opts.hasValue("--hi-bit")) {
            if (!opts.getUInt64("--lo-bit", loBit, err, 7u, true) ||
                !opts.getUInt64("--hi-bit", hiBit, err, 7u, true)) {
                return emitSubError(out, sub, 2, -EINVAL, err);
            }
            if (loBit > hiBit) {
                return emitSubError(out, sub, 2, -EINVAL, "--lo-bit must be <= --hi-bit");
            }
        }
    }

    core::R9LiveTransportConfig cfg;
    std::uint64_t smbusBase = 0u;
    if (!parseTransportConfig(opts, busName, cfg, smbusBase, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    if (busName == "ec-smbus") {
        return emitSubError(out, sub, 3, -ENODEV, kRcdEcSmbusRefusal, {
            {"bus", quote("ec-smbus")},
            {"hardware_accessed", boolean(false)}
        });
    }

    R9CliLazyHardware hw(factory, cfg);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) {
        return emitSubError(out, sub, 3, acqRc, err.empty() ? r9ErrnoMessage(acqRc) : err);
    }

    const std::uint8_t addr = static_cast<std::uint8_t>(addrVal);
    core::R8SmbusI2cTransport *smbus = nullptr;
    std::string resolvedBus;
    const int selRc = selectSmbusTransport(
        bundle, busName, opts.hasValue("--smbus-base"), opts.hasFlag("--mmio"),
        addr, smbus, resolvedBus, err);
    if (selRc != 0) {
        return emitSubError(out, sub, 3, selRc, err);
    }

    if (opts.hasFlag("--discover")) {
        const std::vector<std::uint8_t> found =
            core::discoverDdr5RcdAddresses(*smbus, core::S06ExecutionPolicy::SafeHardwareWrite);
        std::vector<std::string> addrHex;
        addrHex.reserve(found.size());
        for (std::size_t i = 0; i < found.size(); ++i) {
            addrHex.push_back(quote(r9HexString(found[i], 1u)));
        }
        Fields data = {
            {"subcommand", quote(sub)},
            {"mode", quote("discover")},
            {"hardware_accessed", boolean(true)},
            {"bus", quote(resolvedBus)},
            {"discovered_addrs", array(addrHex)}
        };
        if (found.empty() && isIntelSprEmrGnrServerHost(bundle)) {
            data.push_back(std::make_pair(std::string("diagnostic"), quote(kSprServerI3cLockedDiagnostic)));
        }
        if (opts.hasFlag("--dump-text") && !found.empty()) {
            core::RcdPanelCoordinator coord;
            std::string dumpText;
            const int dRc = coord.runDumperThread(*smbus, found, dumpText);
            if (dRc != 0) return emitSubError(out, sub, 3, dRc, r9ErrnoMessage(dRc));
            data.push_back(std::make_pair(std::string("dump_text"), quote(dumpText)));
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (dwordMode) {
        std::array<std::uint8_t, 4> dw{{}};
        const int rdRc = core::readRcdDword(
            *smbus, addr, static_cast<std::uint8_t>(chVal),
            static_cast<std::uint8_t>(pageVal), static_cast<std::uint8_t>(regVal), dw);
        if (rdRc != 0) {
            return emitSubError(out, sub, 3, rdRc, r9ErrnoMessage(rdRc));
        }
        std::vector<std::string> byteHex;
        for (std::size_t i = 0; i < 4u; ++i) {
            byteHex.push_back(quote(r9HexString(dw[i], 1u)));
        }
        Fields data = {
            {"subcommand", quote(sub)},
            {"mode", quote("dword")},
            {"hardware_accessed", boolean(true)},
            {"addr", quote(r9HexString(addr, 1u))},
            {"bus", quote(resolvedBus)},
            {"channel", number(static_cast<double>(chVal))},
            {"page", number(static_cast<double>(pageVal))},
            {"reg", quote(r9HexString(regVal, 1u))},
            {"bytes", array(byteHex)}
        };
        if (opts.hasValue("--lo-bit")) {
            const std::uint8_t bf = core::rcdGetBitfield(
                dw[0], static_cast<unsigned>(loBit), static_cast<unsigned>(hiBit));
            data.push_back(std::make_pair(std::string("bitfield"), number(static_cast<double>(bf))));
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    core::RcdPanelCoordinator coord;
    core::Ddr5RcdSnapshot snap;
    const int rdRc = coord.runWorkingThreadRead(*smbus, addr, snap);
    if (rdRc != 0) {
        return emitSubError(out, sub, 3, rdRc, r9ErrnoMessage(rdRc));
    }

    Fields data = {
        {"subcommand", quote(sub)},
        {"mode", quote("snapshot")},
        {"hardware_accessed", boolean(true)},
        {"addr", quote(r9HexString(addr, 1u))},
        {"bus", quote(resolvedBus)},
        {"snapshot_bytes", number(576.0)},
        {"ch_a_common_hex", quote(bytesToHexLower(snap.chCommon[0].data(), snap.chCommon[0].size()))},
        {"ch_b_common_hex", quote(bytesToHexLower(snap.chCommon[1].data(), snap.chCommon[1].size()))}
    };
    if (opts.hasFlag("--dump-text")) {
        data.push_back(std::make_pair(std::string("dump_text"),
                                      quote(core::formatRcdDumpText(addr, snap))));
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ============================================================================
// 10. rcd-write
// ============================================================================
int handleRcdWrite(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory) {
    const std::string sub = "rcd-write";
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--mmio"};
    const std::vector<std::string> keys = {
        "--capture", "--edits", "--addr", "--bus", "--smbus-base", "--nvl-i2c-base",
        "--channel", "--page", "--reg", "--bytes", "--dword",
        "--lo-bit", "--hi-bit", "--field-val", "--cmd", "--file", "--snapshot-hex"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if (!opts.positionals().empty()) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--edits") && !parseEditsMap(opts.getString("--edits"), edits, err)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        return runOfflineCapture(sub, opts.getString("--capture"), edits, out);
    }

    const int applyRc = r9RequireApplyFlag(opts, "r9-ddr5-mem rcd-write", err);
    if (applyRc != 0) {
        return emitSubError(out, sub, 2, applyRc, err, {
            {"hardware_accessed", boolean(false)}
        });
    }

    const std::string busName = resolveRequestedBus(opts, "mb-smb");
    if (!validateSmbusBusName(busName, false, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    std::uint64_t addrVal = 0xB0u;
    if (!opts.getUInt64("--addr", addrVal, err, 0xFEu, false, 0xB0u)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    core::R9LiveTransportConfig cfg;
    std::uint64_t smbusBase = 0u;
    if (!parseTransportConfig(opts, busName, cfg, smbusBase, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    const bool modeCmd = opts.hasValue("--cmd");
    const bool modeDword = opts.hasValue("--bytes") || opts.hasValue("--dword");
    const bool modeBitfield = opts.hasValue("--field-val");
    const bool modeSnap = opts.hasValue("--file") || opts.hasValue("--snapshot-hex");
    const unsigned modes = (modeCmd ? 1u : 0u) + (modeDword ? 1u : 0u) +
                           (modeBitfield ? 1u : 0u) + (modeSnap ? 1u : 0u);
    if (modes != 1u) {
        return emitSubError(
            out, sub, 2, -EINVAL,
            "Specify exactly one of --cmd, --bytes/--dword, --field-val, or --file/--snapshot-hex");
    }

    std::uint64_t cmdByte = 0u;
    std::uint64_t chVal = 0u, pageVal = 0u, regVal = 0u, loBit = 0u, hiBit = 7u, fieldVal = 0u;
    std::array<std::uint8_t, 4> dwordBytes{{}};
    core::Ddr5RcdSnapshot snap;

    if (modeCmd) {
        if (!opts.getUInt64("--cmd", cmdByte, err, 0xFFu, true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
    } else if (modeDword) {
        if (opts.hasValue("--bytes") && opts.hasValue("--dword")) {
            return emitSubError(out, sub, 2, -EINVAL, "Specify either --bytes or --dword, not both");
        }
        if (!opts.getUInt64("--channel", chVal, err, 1u, false, 0u) ||
            !opts.getUInt64("--page", pageVal, err, 5u, false, 0u) ||
            !opts.getUInt64("--reg", regVal, err, 0x7Fu, true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        if (opts.hasValue("--bytes")) {
            std::vector<std::uint8_t> parsed;
            if (!parseByteListOrHex(opts.getString("--bytes"), parsed, err, 16u)) {
                return emitSubError(out, sub, 2, -EINVAL, err);
            }
            if (parsed.size() != 4u) {
                return emitSubError(out, sub, 2, -EINVAL,
                                    "JESD82-511 RCD DWORD write strictly requires exactly 4 bytes");
            }
            for (std::size_t i = 0; i < 4u; ++i) dwordBytes[i] = parsed[i];
        } else {
            std::uint64_t dw = 0u;
            if (!opts.getUInt64("--dword", dw, err, 0xFFFFFFFFULL, true)) {
                return emitSubError(out, sub, 2, -EINVAL, err);
            }
            dwordBytes[0] = static_cast<std::uint8_t>(dw & 0xFFu);
            dwordBytes[1] = static_cast<std::uint8_t>((dw >> 8u) & 0xFFu);
            dwordBytes[2] = static_cast<std::uint8_t>((dw >> 16u) & 0xFFu);
            dwordBytes[3] = static_cast<std::uint8_t>((dw >> 24u) & 0xFFu);
        }
    } else if (modeBitfield) {
        if (!opts.getUInt64("--channel", chVal, err, 1u, false, 0u) ||
            !opts.getUInt64("--page", pageVal, err, 5u, false, 0u) ||
            !opts.getUInt64("--reg", regVal, err, 0x7Fu, true) ||
            !opts.getUInt64("--lo-bit", loBit, err, 7u, true) ||
            !opts.getUInt64("--hi-bit", hiBit, err, 7u, true) ||
            !opts.getUInt64("--field-val", fieldVal, err, 0xFFu, true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        if (loBit > hiBit) {
            return emitSubError(out, sub, 2, -EINVAL, "--lo-bit must be <= --hi-bit");
        }
    } else {
        if (opts.hasValue("--file") && opts.hasValue("--snapshot-hex")) {
            return emitSubError(out, sub, 2, -EINVAL,
                                "Specify either --file or --snapshot-hex, not both");
        }
        std::vector<std::uint8_t> raw;
        if (opts.hasValue("--file")) {
            const int fRc = r9ReadCaptureFileBytes(opts.getString("--file"), raw, err, 576u);
            if (fRc != 0) {
                return emitSubError(out, sub, 3, fRc, err, {{"hardware_accessed", boolean(false)}});
            }
        } else {
            if (!parseHexBlob(opts.getString("--snapshot-hex"), raw, err, 576u)) {
                return emitSubError(out, sub, 2, -EINVAL, err);
            }
        }
        if (raw.size() != 576u) {
            return emitSubError(out, sub, 2, -EINVAL,
                                "RCD snapshot requires exactly 576 bytes");
        }
        std::size_t off = 0u;
        for (std::size_t ch = 0u; ch < 2u; ++ch) {
            for (std::size_t i = 0u; i < 96u; ++i) snap.chCommon[ch][i] = raw[off++];
        }
        for (std::size_t ch = 0u; ch < 2u; ++ch) {
            for (std::size_t pg = 0u; pg < 6u; ++pg) {
                for (std::size_t i = 0u; i < 32u; ++i) snap.chPaged[ch][pg][i] = raw[off++];
            }
        }
    }

    if (busName == "ec-smbus") {
        return emitSubError(out, sub, 3, -ENODEV, kRcdEcSmbusRefusal, {
            {"bus", quote("ec-smbus")},
            {"hardware_accessed", boolean(false)}
        });
    }

    R9CliLazyHardware hw(factory, cfg);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) {
        return emitSubError(out, sub, 3, acqRc, err.empty() ? r9ErrnoMessage(acqRc) : err);
    }

    const std::uint8_t addr = static_cast<std::uint8_t>(addrVal);
    core::R8SmbusI2cTransport *smbus = nullptr;
    std::string resolvedBus;
    const int selRc = selectSmbusTransport(
        bundle, busName, opts.hasValue("--smbus-base"), opts.hasFlag("--mmio"),
        addr, smbus, resolvedBus, err);
    if (selRc != 0) {
        return emitSubError(out, sub, 3, selRc, err);
    }

    if (modeCmd) {
        const int rc = core::executeRcdCommand(*smbus, addr, static_cast<std::uint8_t>(cmdByte));
        if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("command")},
            {"hardware_accessed", boolean(true)},
            {"addr", quote(r9HexString(addr, 1u))},
            {"bus", quote(resolvedBus)},
            {"cmd", quote(r9HexString(cmdByte, 1u))}
        });
    }

    if (modeDword) {
        const int rc = core::writeRcdDword(
            *smbus, addr, static_cast<std::uint8_t>(chVal),
            static_cast<std::uint8_t>(pageVal), static_cast<std::uint8_t>(regVal),
            dwordBytes.data(), 4u, core::S06ExecutionPolicy::SafeHardwareWrite);
        if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("dword")},
            {"hardware_accessed", boolean(true)},
            {"addr", quote(r9HexString(addr, 1u))},
            {"bus", quote(resolvedBus)},
            {"channel", number(static_cast<double>(chVal))},
            {"page", number(static_cast<double>(pageVal))},
            {"reg", quote(r9HexString(regVal, 1u))}
        });
    }

    if (modeBitfield) {
        std::array<std::uint8_t, 4> cur{{}};
        int rc = core::readRcdDword(
            *smbus, addr, static_cast<std::uint8_t>(chVal),
            static_cast<std::uint8_t>(pageVal), static_cast<std::uint8_t>(regVal), cur);
        if (rc == 0) {
            cur[0] = core::rcdSetBitfield(
                cur[0], static_cast<unsigned>(loBit), static_cast<unsigned>(hiBit),
                static_cast<std::uint8_t>(fieldVal));
            rc = core::writeRcdDword(
                *smbus, addr, static_cast<std::uint8_t>(chVal),
                static_cast<std::uint8_t>(pageVal), static_cast<std::uint8_t>(regVal),
                cur.data(), 4u, core::S06ExecutionPolicy::SafeHardwareWrite);
        }
        if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("bitfield")},
            {"hardware_accessed", boolean(true)},
            {"addr", quote(r9HexString(addr, 1u))},
            {"bus", quote(resolvedBus)},
            {"updated_byte0", quote(r9HexString(cur[0], 1u))}
        });
    }

    core::RcdPanelCoordinator coord;
    const int rc = coord.runWritingThreadWrite(
        *smbus, addr, snap, core::S06ExecutionPolicy::SafeHardwareWrite);
    if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"mode", quote("snapshot")},
        {"hardware_accessed", boolean(true)},
        {"addr", quote(r9HexString(addr, 1u))},
        {"bus", quote(resolvedBus)},
        {"snapshot_bytes", number(576.0)},
        {"rw04_guard_enforced", boolean(true)}
    });
}

// ============================================================================
// 11. rcd-errors
// ============================================================================
int handleRcdErrors(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    const std::string sub = "rcd-errors";
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--mmio"};
    const std::vector<std::string> keys = {
        "--capture", "--addr", "--bus", "--smbus-base", "--nvl-i2c-base"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if (!opts.positionals().empty()) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCapture(sub, opts.getString("--capture"),
                                 std::map<std::string, std::string>(), out);
    }

    const std::string busName = resolveRequestedBus(opts, "mb-smb");
    if (!validateSmbusBusName(busName, false, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    std::uint64_t addrVal = 0xB0u;
    if (!opts.getUInt64("--addr", addrVal, err, 0xFEu, false, 0xB0u)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    core::R9LiveTransportConfig cfg;
    std::uint64_t smbusBase = 0u;
    if (!parseTransportConfig(opts, busName, cfg, smbusBase, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    if (busName == "ec-smbus") {
        return emitSubError(out, sub, 3, -ENODEV, kRcdEcSmbusRefusal, {
            {"bus", quote("ec-smbus")},
            {"hardware_accessed", boolean(false)}
        });
    }

    R9CliLazyHardware hw(factory, cfg);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) {
        return emitSubError(out, sub, 3, acqRc, err.empty() ? r9ErrnoMessage(acqRc) : err);
    }

    const std::uint8_t addr = static_cast<std::uint8_t>(addrVal);
    core::R8SmbusI2cTransport *smbus = nullptr;
    std::string resolvedBus;
    const int selRc = selectSmbusTransport(
        bundle, busName, opts.hasValue("--smbus-base"), opts.hasFlag("--mmio"),
        addr, smbus, resolvedBus, err);
    if (selRc != 0) {
        return emitSubError(out, sub, 3, selRc, err);
    }

    core::RcdPanelCoordinator coord;
    const int rc = coord.runErrorThreadPoll(*smbus, addr);
    if (rc != 0) {
        return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
    }

    const std::array<std::uint16_t, 8> &chA = coord.lastChAErrors();
    const std::array<std::uint16_t, 8> &chB = coord.lastChBErrors();
    std::vector<std::string> arrA;
    std::vector<std::string> arrB;
    std::uint64_t totalA = 0u;
    std::uint64_t totalB = 0u;
    for (std::size_t i = 0; i < 8u; ++i) {
        arrA.push_back(number(static_cast<double>(chA[i])));
        arrB.push_back(number(static_cast<double>(chB[i])));
        totalA += chA[i];
        totalB += chB[i];
    }

    return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"mode", quote("live")},
        {"hardware_accessed", boolean(true)},
        {"addr", quote(r9HexString(addr, 1u))},
        {"bus", quote(resolvedBus)},
        {"ch_a_errors", array(arrA)},
        {"ch_b_errors", array(arrB)},
        {"ch_a_total", number(static_cast<double>(totalA))},
        {"ch_b_total", number(static_cast<double>(totalB))},
        {"total_errors", number(static_cast<double>(totalA + totalB))}
    });
}

// ============================================================================
// 12. dimm-flex (read + offline CSV default; write requires --apply)
// ============================================================================
int handleDimmFlex(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory) {
    const std::string sub = "dimm-flex";
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--edits", "--file", "--csv", "--encode",
        "--gen", "--board-product", "--enable", "--l1", "--l2"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if (!opts.positionals().empty()) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--edits") && !parseEditsMap(opts.getString("--edits"), edits, err)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        return runOfflineCapture(sub, opts.getString("--capture"), edits, out);
    }

    // Pure offline CSV profile codec modes (never touch BackendFactory).
    const bool hasOfflineCsv =
        opts.hasValue("--file") || opts.hasValue("--csv") || opts.hasValue("--encode");
    const bool isWrite = opts.hasValue("--enable") || opts.hasValue("--l1") || opts.hasValue("--l2");
    if (hasOfflineCsv) {
        if (isWrite || opts.hasFlag("--apply") || opts.hasValue("--gen") || opts.hasValue("--board-product")) {
            return emitSubError(
                out, sub, 2, -EINVAL,
                "Cannot combine offline CSV options (--file/--csv/--encode) with live EC options");
        }
        std::string csvText;
        if (opts.hasValue("--file")) {
            const int fRc = r9ReadCaptureFileText(opts.getString("--file"), csvText, err);
            if (fRc != 0) {
                return emitSubError(out, sub, 3, fRc, err, {
                    {"offline", boolean(true)},
                    {"hardware_accessed", boolean(false)}
                });
            }
        } else if (opts.hasValue("--csv")) {
            csvText = opts.getString("--csv");
        } else {
            csvText = opts.getString("--encode");
        }
        std::vector<std::uint32_t> timings;
        const int decRc = core::decodeDimmFlexProfileCsv(csvText, timings);
        if (decRc != 0) {
            return emitSubError(out, sub, 3, decRc, "Invalid DIMM Flex CSV profile", {
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        std::vector<std::string> nums;
        nums.reserve(timings.size());
        for (std::size_t i = 0; i < timings.size(); ++i) {
            nums.push_back(number(static_cast<double>(timings[i])));
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("offline-csv")},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"count", number(static_cast<double>(timings.size()))},
            {"timings", array(nums)},
            {"canonical_csv", quote(core::encodeDimmFlexProfileCsv(timings))}
        });
    }

    const std::string genStr = opts.getString("--gen", "auto");
    if (genStr != "auto" && genStr != "adl" && genStr != "arl" && genStr != "nvl") {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Invalid --gen (expected auto, adl, arl, or nvl)");
    }

    const std::string boardProduct = opts.getString("--board-product");
    bool enableVal = false;
    std::uint64_t l1Val = 0u;
    std::uint64_t l2Val = 0u;

    if (isWrite) {
        const int applyRc = r9RequireApplyFlag(opts, "r9-ddr5-mem dimm-flex write", err);
        if (applyRc != 0) {
            return emitSubError(out, sub, 2, applyRc, err, {
                {"hardware_accessed", boolean(false)}
            });
        }
        if (opts.hasValue("--enable") && !opts.getBool("--enable", enableVal, err, true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        if (opts.hasValue("--l1") && !opts.getUInt64("--l1", l1Val, err, 255u, true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        if (opts.hasValue("--l2") && !opts.getUInt64("--l2", l2Val, err, 255u, true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) {
        return emitSubError(out, sub, 3, acqRc, err.empty() ? r9ErrnoMessage(acqRc) : err);
    }

    std::string cpuVendor;
    const int intelRc = core::r9RequireIntelLiveHost(bundle, &cpuVendor);
    if (intelRc != 0) {
        const std::string detail = cpuVendor.empty()
            ? std::string("Intel-only command refused on non-Intel host")
            : ("Intel-only command refused on non-Intel host (" + cpuVendor + ")");
        return emitSubError(out, sub, 3, intelRc, detail, {
            {"hardware_accessed", boolean(false)}
        });
    }

    static const std::uint32_t kDimmFlexAllowedGens =
        core::kIntelGenAdlRpl | core::kIntelGenArl | core::kIntelGenNvl;
    std::string genDetail;
    const int genRc = core::r9RequireIntelLiveGen(bundle, kDimmFlexAllowedGens, &genDetail);
    if (genRc != 0) {
        const std::string detail = genDetail.empty()
            ? std::string("DIMM Flex is only supported on Intel ADL/RPL, ARL, and NVL client platforms")
            : ("DIMM Flex is only supported on Intel ADL/RPL, ARL, and NVL client platforms (detected " + genDetail + ")");
        return emitSubError(out, sub, 3, genRc, detail, {
            {"hardware_accessed", boolean(false)}
        });
    }

    // Defense-in-depth PCI 00:00.0 guard: Intel Xeon / HEDT VT-d root devices (0x09A0..0x09B0)
    // never support client DIMM Flex even if CPUID leaf 1 is unavailable.
    if (bundle.lowLevel) {
        std::uint32_t hostPciId = 0u;
        std::uint16_t hostVendor = 0xFFFFu;
        if (readHostPciIdentity(bundle, hostPciId, hostVendor) == 0 &&
            isIntelServerHedtPciId(hostPciId)) {
            return emitSubError(
                out, sub, 3, -ENODEV,
                "DIMM Flex is not supported on Intel Xeon/HEDT server platforms (PCI 00:00.0 " +
                    r9HexString(hostPciId, 4u) + ")", {
                    {"pci_identity", quote(r9HexString(hostPciId, 4u))},
                    {"hardware_accessed", boolean(false)}
                });
        }
    }

    std::string resolvedGenStr = genStr;
    core::DimmFlexGen gen = core::DimmFlexGen::NvlFlex3;
    if (genStr == "auto") {
        if (hasLiveCpuidLeaf1(bundle)) {
            if (core::r9RequireIntelLiveGen(bundle, core::kIntelGenAdlRpl) == 0) {
                resolvedGenStr = "adl";
                gen = core::DimmFlexGen::AdlFlex1;
            } else if (core::r9RequireIntelLiveGen(bundle, core::kIntelGenArl) == 0) {
                resolvedGenStr = "arl";
                gen = core::DimmFlexGen::ArlFlex2;
            } else {
                resolvedGenStr = "nvl";
                gen = core::DimmFlexGen::NvlFlex3;
            }
        } else {
            resolvedGenStr = "nvl";
            gen = core::DimmFlexGen::NvlFlex3;
        }
    } else {
        std::uint32_t wantMask = core::kIntelGenNvl;
        if (genStr == "adl") {
            gen = core::DimmFlexGen::AdlFlex1;
            wantMask = core::kIntelGenAdlRpl;
        } else if (genStr == "arl") {
            gen = core::DimmFlexGen::ArlFlex2;
            wantMask = core::kIntelGenArl;
        } else {
            gen = core::DimmFlexGen::NvlFlex3;
            wantMask = core::kIntelGenNvl;
        }
        std::string perGenDetail;
        const int perGenRc = core::r9RequireIntelLiveGen(bundle, wantMask, &perGenDetail);
        if (perGenRc != 0) {
            const std::string detail = perGenDetail.empty()
                ? ("DIMM Flex --gen " + genStr + " does not match host Intel generation")
                : ("DIMM Flex --gen " + genStr + " refused on host " + perGenDetail);
            return emitSubError(out, sub, 3, perGenRc, detail, {
                {"gen", quote(genStr)},
                {"hardware_accessed", boolean(false)}
            });
        }
    }

    if (isWrite) {
        core::DimmFlexStatus cur;
        if (opts.hasValue("--l1") != opts.hasValue("--l2")) {
            const int rdCurRc = core::readDimmFlexStatus(*bundle.ec, gen, boardProduct, cur);
            if (rdCurRc != 0) return emitSubError(out, sub, 3, rdCurRc, r9ErrnoMessage(rdCurRc));
            if (!opts.hasValue("--l1")) l1Val = cur.thresholdL1C;
            if (!opts.hasValue("--l2")) l2Val = cur.thresholdL2C;
        }
        if (opts.hasValue("--enable")) {
            const int enRc = core::setDimmFlexEnable(*bundle.ec, enableVal);
            if (enRc != 0) return emitSubError(out, sub, 3, enRc, r9ErrnoMessage(enRc));
        }
        if (opts.hasValue("--l1") || opts.hasValue("--l2")) {
            const int thRc = core::setDimmFlexThresholds(
                *bundle.ec, static_cast<std::uint8_t>(l1Val), static_cast<std::uint8_t>(l2Val));
            if (thRc != 0) return emitSubError(out, sub, 3, thRc, r9ErrnoMessage(thRc));
        }
    }

    core::DimmFlexStatus st;
    const int rdRc = core::readDimmFlexStatus(*bundle.ec, gen, boardProduct, st);
    if (rdRc != 0) {
        return emitSubError(out, sub, 3, rdRc, r9ErrnoMessage(rdRc));
    }

    const std::uint8_t tempReg = core::dimmFlexTempEcReg(gen, boardProduct);
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
        {"subcommand", quote(sub)},
        {"mode", quote(isWrite ? "write" : "read")},
        {"hardware_accessed", boolean(true)},
        {"gen", quote(resolvedGenStr)},
        {"temp_ec_reg", quote(r9HexString(tempReg, 1u))},
        {"enabled", boolean(st.enabled)},
        {"active_level", number(static_cast<double>(st.activeLevel))},
        {"temperature_c", number(static_cast<double>(st.temperatureC))},
        {"threshold_l1_c", number(static_cast<double>(st.thresholdL1C))},
        {"threshold_l2_c", number(static_cast<double>(st.thresholdL2C))}
    });
}

// ============================================================================
// 13. memtime (read + offline GNR formula/capture; write requires --apply)
// ============================================================================
int handleMemtime(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    const std::string sub = "memtime";
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--write", "--sagv-read", "--geardown"};
    const std::vector<std::string> keys = {
        "--capture", "--edits", "--platform", "--mchbar", "--mc-bar",
        "--bank", "--refresh-slot",
        "--sagv-set", "--reg", "--target", "--shift", "--mask", "--ui-index", "--value",
        "--trdpden", "--lo-reg", "--lo-target", "--lo-shift", "--lo-mask",
        "--hi-reg", "--hi-target", "--hi-shift", "--hi-mask", "--hi-value-shift",
        "--field", "--raw", "--cmd-rate"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if (!opts.positionals().empty()) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--edits") && !parseEditsMap(opts.getString("--edits"), edits, err)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        return runOfflineCapture(sub, opts.getString("--capture"), edits, out);
    }

    const std::string platform = opts.getString("--platform", "auto");
    if (platform != "auto" && platform != "amd" &&
        platform != "nvl" && platform != "arl" && platform != "gnr" && platform != "spr") {
        return emitSubError(
            out, sub, 2, -EINVAL,
            "Invalid --platform (expected auto, amd, nvl, arl, gnr, or spr): " + platform);
    }

    const bool isWrite = opts.hasFlag("--write") || opts.hasValue("--sagv-set") ||
                         opts.hasValue("--value") || opts.hasValue("--trdpden");

    // Offline GNR formula calculation (zero hardware access).
    if (platform == "gnr" && opts.hasValue("--field") && !isWrite && !opts.hasValue("--mc-bar")) {
        std::uint64_t rawVal = 0u;
        std::int64_t cmdRate = 2;
        if (!opts.getUInt64("--raw", rawVal, err, 0xFFFFFFFFULL, true) ||
            !opts.getInt64("--cmd-rate", cmdRate, err, 0, 8, false, 2)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        const std::string fieldName = opts.getString("--field");
        const std::uint64_t actual = core::computeGnrActualTiming(
            fieldName, rawVal, static_cast<int>(cmdRate));
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("offline-gnr-formula")},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"platform", quote("gnr")},
            {"field", quote(fieldName)},
            {"raw", number(static_cast<double>(rawVal))},
            {"cmd_rate", number(static_cast<double>(cmdRate))},
            {"actual_timing", number(static_cast<double>(actual))}
        });
    }

    if (isWrite) {
        const int applyRc = r9RequireApplyFlag(opts, "r9-ddr5-mem memtime write", err);
        if (applyRc != 0) {
            return emitSubError(out, sub, 2, applyRc, err, {
                {"hardware_accessed", boolean(false)}
            });
        }
        if (platform == "gnr") {
            return emitSubError(out, sub, 2, -EOPNOTSUPP,
                                "GNR-SP memory timings are read-only in S06", {
                {"hardware_accessed", boolean(false)}
            });
        }
        if (platform == "spr") {
            return emitSubError(out, sub, 2, -EOPNOTSUPP,
                                "SPR-WS/EMR IMC memory timings are read-only (topology only)", {
                {"hardware_accessed", boolean(false)}
            });
        }
        if (platform == "amd") {
            return emitSubError(out, sub, 2, -EOPNOTSUPP,
                                "AMD UMC memory timings are read-only", {
                {"hardware_accessed", boolean(false)}
            });
        }
    }

    const bool hasExplicitBank = opts.hasValue("--bank");
    const bool hasExplicitRefreshSlot = opts.hasValue("--refresh-slot");
    std::uint64_t bankVal = 0u;
    std::uint64_t refreshSlotVal = 0u;
    if (hasExplicitBank || hasExplicitRefreshSlot) {
        if (platform == "nvl" || platform == "arl" || platform == "gnr" || platform == "spr") {
            return emitSubError(out, sub, 2, -EINVAL,
                                "--bank and --refresh-slot are only valid for AMD UMC (--platform amd or auto)");
        }
        if (hasExplicitBank && !opts.getUInt64("--bank", bankVal, err, 22u, true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        if (hasExplicitRefreshSlot && !opts.getUInt64("--refresh-slot", refreshSlotVal, err, 15u, true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
    }

    std::uint64_t mchbar = 0u;
    if (opts.hasValue("--mchbar") && !opts.getUInt64("--mchbar", mchbar, err)) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }

    // Validate write/read parameters before acquiring hardware.
    std::uint64_t mcBar = 0u;
    std::uint64_t sagvSet = 0u;
    std::uint64_t regVal = 0u, targetVal = 0u, maskVal = 0xFFu, uiIndex = 0u, writeVal = 0u;
    std::int64_t shiftVal = 0;
    std::uint64_t trdpdenVal = 0u;
    std::uint64_t loReg = core::kTrdpdenLoReg, loTarget = 0u, loMask = core::kTrdpdenLoMask;
    std::uint64_t hiReg = core::kTrdpdenHiReg, hiTarget = 0u, hiMask = core::kTrdpdenHiMask;
    std::uint64_t hiValShift = core::kTrdpdenHiValShift;
    std::int64_t loShift = core::kTrdpdenLoShift, hiShift = core::kTrdpdenHiShift;

    if (isWrite) {
        if (opts.hasValue("--sagv-set")) {
            if (!opts.getUInt64("--sagv-set", sagvSet, err, 3u, true)) {
                return emitSubError(out, sub, 2, -EINVAL, err);
            }
        } else if (opts.hasValue("--trdpden")) {
            if (!opts.getUInt64("--trdpden", trdpdenVal, err, 0xFFFFFFFFULL, true) ||
                !opts.getUInt64("--lo-reg", loReg, err, 0xFFu, false, core::kTrdpdenLoReg) ||
                !opts.getUInt64("--lo-target", loTarget, err, 0xFFu, false, 0u) ||
                !opts.getInt64("--lo-shift", loShift, err, 0, 31, false, core::kTrdpdenLoShift) ||
                !opts.getUInt64("--lo-mask", loMask, err, 0xFFFFFFFFULL, false, core::kTrdpdenLoMask) ||
                !opts.getUInt64("--hi-reg", hiReg, err, 0xFFu, false, core::kTrdpdenHiReg) ||
                !opts.getUInt64("--hi-target", hiTarget, err, 0xFFu, false, 0u) ||
                !opts.getInt64("--hi-shift", hiShift, err, 0, 31, false, core::kTrdpdenHiShift) ||
                !opts.getUInt64("--hi-mask", hiMask, err, 0xFFFFFFFFULL, false, core::kTrdpdenHiMask) ||
                !opts.getUInt64("--hi-value-shift", hiValShift, err, 31u, false, core::kTrdpdenHiValShift)) {
                return emitSubError(out, sub, 2, -EINVAL, err);
            }
        } else {
            if (!opts.getUInt64("--reg", regVal, err, 0xFFu, true) ||
                !opts.getUInt64("--value", writeVal, err, 0xFFFFFFFFULL, true) ||
                !opts.getUInt64("--target", targetVal, err, 0xFFu, false, 0u) ||
                !opts.getInt64("--shift", shiftVal, err, 0, 31, false, 0) ||
                !opts.getUInt64("--mask", maskVal, err, 0xFFFFFFFFULL, false, 0xFFu) ||
                !opts.getUInt64("--ui-index", uiIndex, err, 255u, false, 0u)) {
                return emitSubError(out, sub, 2, -EINVAL, err);
            }
        }
    } else if (opts.hasValue("--mc-bar")) {
        if (!opts.getUInt64("--mc-bar", mcBar, err, ~static_cast<std::uint64_t>(0), true) ||
            mcBar == 0u) {
            return emitSubError(out, sub, 2, -EINVAL,
                                err.empty() ? "--mc-bar must be non-zero" : err);
        }
    } else if (opts.hasValue("--reg")) {
        if (!opts.getUInt64("--reg", regVal, err, 0xFFu, true) ||
            !opts.getUInt64("--target", targetVal, err, 0xFFu, false, 0u) ||
            !opts.getInt64("--shift", shiftVal, err, 0, 63, false, 0) ||
            !opts.getUInt64("--mask", maskVal, err, 0xFFFFFFFFULL, false, 0xFFu) ||
            !opts.getUInt64("--ui-index", uiIndex, err, 255u, false, 0u)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) {
        return emitSubError(out, sub, 3, acqRc, err.empty() ? r9ErrnoMessage(acqRc) : err);
    }

    // P0 CRITICAL: Always inspect PCI 0:0.0 vendor ID & CPUID leaf 1 BEFORE reading
    // Intel MCHBAR (0x48/0x4C) or issuing ANY MMIO/SAGV access.
    std::uint32_t hostPciId = 0u;
    std::uint16_t hostVendor = 0xFFFFu;
    const int pciRc = readHostPciIdentity(bundle, hostPciId, hostVendor);
    if (pciRc != 0) {
        return emitSubError(out, sub, 3, pciRc, r9ErrnoMessage(pciRc));
    }
    const bool isAmdHost = (hostPciId != 0xFFFFFFFFu && hostVendor == 0x1022u);
    const bool isIntelHost = (hostPciId != 0xFFFFFFFFu && hostVendor == 0x8086u);
    const bool hasLeaf1 = hasLiveCpuidLeaf1(bundle);
    std::string sprGenDetail;
    const bool isSprEmrHost = isIntelHost && isIntelSprEmrHost(bundle, &sprGenDetail);
    const bool isServerHedtPci = isIntelHost && isIntelServerHedtPciId(hostPciId);
    const bool wantsIntelOnlyOpt =
        opts.hasFlag("--sagv-read") || opts.hasValue("--sagv-set") ||
        opts.hasValue("--trdpden") || opts.hasValue("--mchbar") ||
        opts.hasValue("--mc-bar") || opts.hasValue("--reg") || opts.hasValue("--value");

    const char *const kNonIntelRefusal =
        "Intel MCHBAR timing read refused on non-Intel host; use --platform amd or auto";
    const char *const kSprClientRefusal =
        "Client MCHBAR/SAGV/GNR memtime is not supported on Xeon SPR-WS/EMR; use --platform spr or auto for IMC topology";

    std::string resolvedPlatform = platform;
    if (platform == "nvl" || platform == "arl") {
        if (!isIntelHost) {
            return emitSubError(out, sub, 3, -ENODEV, kNonIntelRefusal, {
                {"platform", quote(platform)},
                {"pci_identity", quote(r9HexString(hostPciId, 4u))},
                {"pci_vendor", quote(r9HexString(hostVendor, 2u))},
                {"hardware_accessed", boolean(true)}
            });
        }
        if (isSprEmrHost || isServerHedtPci) {
            return emitSubError(out, sub, 3, -ENODEV, kSprClientRefusal, {
                {"platform", quote(platform)},
                {"pci_identity", quote(r9HexString(hostPciId, 4u))},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else if (platform == "gnr") {
        if (!isIntelHost) {
            return emitSubError(out, sub, 3, -ENODEV, kNonIntelRefusal, {
                {"platform", quote(platform)},
                {"pci_identity", quote(r9HexString(hostPciId, 4u))},
                {"pci_vendor", quote(r9HexString(hostVendor, 2u))},
                {"hardware_accessed", boolean(true)}
            });
        }
        if (isSprEmrHost) {
            return emitSubError(out, sub, 3, -ENODEV, kSprClientRefusal, {
                {"platform", quote(platform)},
                {"pci_identity", quote(r9HexString(hostPciId, 4u))},
                {"hardware_accessed", boolean(false)}
            });
        }
        if (!opts.hasValue("--mc-bar") || mcBar == 0u) {
            return emitSubError(out, sub, 2, -EINVAL, "--mc-bar must be non-zero", {
                {"hardware_accessed", boolean(false)}
            });
        }
    } else if (platform == "spr") {
        if (!isIntelHost) {
            return emitSubError(out, sub, 3, -ENODEV,
                                "SPR-WS/EMR IMC topology refused on non-Intel host", {
                {"platform", quote("spr")},
                {"pci_identity", quote(r9HexString(hostPciId, 4u))},
                {"hardware_accessed", boolean(false)}
            });
        }
        if (hasLeaf1 && !isSprEmrHost) {
            return emitSubError(out, sub, 3, -ENODEV,
                                "SPR-WS/EMR IMC topology refused on non-SPR/EMR Intel generation", {
                {"platform", quote("spr")},
                {"pci_identity", quote(r9HexString(hostPciId, 4u))},
                {"hardware_accessed", boolean(false)}
            });
        }
        if (wantsIntelOnlyOpt) {
            return emitSubError(out, sub, 3, -ENODEV, kSprClientRefusal, {
                {"platform", quote("spr")},
                {"pci_identity", quote(r9HexString(hostPciId, 4u))},
                {"hardware_accessed", boolean(false)}
            });
        }
        resolvedPlatform = "spr";
    } else if (platform == "auto") {
        if (isAmdHost) {
            if (wantsIntelOnlyOpt) {
                return emitSubError(out, sub, 3, -ENODEV, kNonIntelRefusal, {
                    {"platform", quote("amd")},
                    {"pci_identity", quote(r9HexString(hostPciId, 4u))},
                    {"pci_vendor", quote(r9HexString(hostVendor, 2u))},
                    {"hardware_accessed", boolean(true)}
                });
            }
            if (isWrite) {
                return emitSubError(out, sub, 3, -EOPNOTSUPP,
                                    "AMD UMC memory timings are read-only", {
                    {"platform", quote("amd")},
                    {"hardware_accessed", boolean(true)}
                });
            }
            resolvedPlatform = "amd";
        } else if (isIntelHost) {
            if (hasExplicitBank || hasExplicitRefreshSlot) {
                return emitSubError(out, sub, 2, -EINVAL,
                                    "--bank and --refresh-slot are only valid on AMD UMC hosts");
            }
            if (isSprEmrHost || (isServerHedtPci && !hasLeaf1 && !opts.hasValue("--mc-bar"))) {
                if (wantsIntelOnlyOpt) {
                    return emitSubError(out, sub, 3, -ENODEV, kSprClientRefusal, {
                        {"platform", quote("spr")},
                        {"pci_identity", quote(r9HexString(hostPciId, 4u))},
                        {"hardware_accessed", boolean(false)}
                    });
                }
                if (isWrite) {
                    return emitSubError(out, sub, 3, -EOPNOTSUPP,
                                        "SPR-WS/EMR IMC memory timings are read-only (topology only)", {
                        {"platform", quote("spr")},
                        {"hardware_accessed", boolean(false)}
                    });
                }
                resolvedPlatform = "spr";
            } else {
                resolvedPlatform = opts.hasValue("--mc-bar") ? "gnr" : "nvl";
            }
        } else {
            return emitSubError(out, sub, 3, -ENODEV, kNonIntelRefusal, {
                {"platform", quote("auto")},
                {"pci_identity", quote(r9HexString(hostPciId, 4u))},
                {"pci_vendor", quote(r9HexString(hostVendor, 2u))},
                {"hardware_accessed", boolean(true)}
            });
        }
    } else { // platform == "amd"
        if (wantsIntelOnlyOpt) {
            return emitSubError(out, sub, 3, -ENODEV, kNonIntelRefusal, {
                {"platform", quote("amd")},
                {"pci_identity", quote(r9HexString(hostPciId, 4u))},
                {"pci_vendor", quote(r9HexString(hostVendor, 2u))},
                {"hardware_accessed", boolean(true)}
            });
        }
        if (!isAmdHost) {
            return emitSubError(out, sub, 3, -ENODEV,
                                "AMD UMC timing read refused on non-AMD host", {
                {"platform", quote("amd")},
                {"pci_identity", quote(r9HexString(hostPciId, 4u))},
                {"pci_vendor", quote(r9HexString(hostVendor, 2u))},
                {"hardware_accessed", boolean(true)}
            });
        }
    }

    if (resolvedPlatform == "amd") {
        core::AmdUmcMemtimeOptions umcOpts;
        umcOpts.explicitBank = hasExplicitBank;
        umcOpts.bank = static_cast<unsigned>(bankVal);
        umcOpts.explicitRefreshSlot = hasExplicitRefreshSlot;
        umcOpts.refreshSlot = static_cast<unsigned>(refreshSlotVal);
        const core::AmdUmcMemtimeSnapshot umc = core::readAmdUmcMemtime(*bundle.lowLevel, umcOpts);
        if (umc.error != 0) {
            const std::string msg = (umc.error == -ENODATA)
                                        ? "No active AMD UMC memory channels detected"
                                        : r9ErrnoMessage(umc.error);
            return emitSubError(out, sub, 3, umc.error, msg, {
                {"platform", quote("amd")},
                {"pci_identity", quote(r9HexString(umc.pciIdentity, 4u))},
                {"hardware_accessed", boolean(true)}
            });
        }
        std::vector<std::string> bankObjs;
        bankObjs.reserve(umc.banks.size());
        for (std::size_t i = 0; i < umc.banks.size(); ++i) {
            bankObjs.push_back(serializeAmdUmcBankTimings(umc.banks[i]));
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("live-amd-umc")},
            {"hardware_accessed", boolean(true)},
            {"platform", quote("amd")},
            {"pci_identity", quote(r9HexString(umc.pciIdentity, 4u))},
            {"primary_bank", number(static_cast<double>(umc.primaryBank))},
            {"refresh_slot", number(static_cast<double>(umc.refreshSlot))},
            {"refresh_slot_auto_detected", boolean(umc.refreshSlotAutoDetected)},
            {"active_bank_count", number(static_cast<double>(umc.banks.size()))},
            {"mclk_mhz", number(static_cast<double>(umc.mclkMhz))},
            {"mt_s", number(static_cast<double>(umc.mtS))},
            {"tcl", number(static_cast<double>(umc.tcl))},
            {"trcdrd", number(static_cast<double>(umc.trcdrd))},
            {"trcdwr", number(static_cast<double>(umc.trcdwr))},
            {"trp", number(static_cast<double>(umc.trp))},
            {"tras", number(static_cast<double>(umc.tras))},
            {"trc", number(static_cast<double>(umc.trc))},
            {"tfaw", number(static_cast<double>(umc.tfaw))},
            {"trfc", number(static_cast<double>(umc.trfc))},
            {"trfc2", number(static_cast<double>(umc.trfc2))},
            {"trfcsb", number(static_cast<double>(umc.trfcsb))},
            {"trfc_valid", boolean(umc.trfcValid)},
            {"trefi", number(static_cast<double>(umc.trefi))},
            {"twr", number(static_cast<double>(umc.twr))},
            {"trtp", number(static_cast<double>(umc.trtp))},
            {"trrd_l", number(static_cast<double>(umc.trrdL))},
            {"trrd_s", number(static_cast<double>(umc.trrdS))},
            {"twtr_l", number(static_cast<double>(umc.twtrL))},
            {"twtr_s", number(static_cast<double>(umc.twtrS))},
            {"tcwl", number(static_cast<double>(umc.tcwl))},
            {"gear_down_en", boolean(umc.gearDownEn)},
            {"cmd2t", boolean(umc.cmd2t)},
            {"unmapped_registers_skipped", number(static_cast<double>(umc.unmappedRegistersSkipped))},
            {"banks", array(bankObjs)}
        });
    }

    if (resolvedPlatform == "spr") {
        core::SprImcTopology topo;
        const int rc = core::readSprImcTopology(*bundle.lowLevel, topo);
        if (rc != 0) {
            return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc), {
                {"platform", quote("spr")},
                {"pci_identity", quote(r9HexString(hostPciId, 4u))},
                {"hardware_accessed", boolean(true)}
            });
        }
        std::vector<std::string> memBarObjs;
        memBarObjs.reserve(4u);
        for (std::size_t i = 0; i < 4u; ++i) {
            const core::SprImcController &c = topo.mcs[i];
            memBarObjs.push_back(object({
                {"mc", number(static_cast<double>(c.index))},
                {"enabled", boolean(c.enabled)},
                {"clock_gated", boolean(c.clockGated)},
                {"bar_reg", quote(r9HexString(c.barRegRaw, 4u))},
                {"mem_bar", quote(r9HexString(c.memBar, 8u))},
                {"mcmtr", quote(r9HexString(c.mcmtrRaw, 4u))},
                {"close_page", boolean(c.closePage)},
                {"ecc_enabled", boolean(c.eccEnabled)},
                {"normal_mode", boolean(c.normalMode)}
            }));
        }
        std::vector<std::string> dimmObjs;
        dimmObjs.reserve(topo.populatedDimms.size());
        for (std::size_t i = 0; i < topo.populatedDimms.size(); ++i) {
            const core::SprImcDimmSlot &d = topo.populatedDimms[i];
            dimmObjs.push_back(object({
                {"mc", number(static_cast<double>(d.mc))},
                {"channel", number(static_cast<double>(d.channel))},
                {"slot", number(static_cast<double>(d.slot))},
                {"ranks", number(static_cast<double>(d.ranks))},
                {"rank_label", quote(std::to_string(static_cast<unsigned>(d.ranks)) + "R")},
                {"dimmmtr", quote(r9HexString(d.dimmmtrRaw, 4u))}
            }));
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("live-spr-imc-topology")},
            {"hardware_accessed", boolean(true)},
            {"platform", quote("spr")},
            {"timings_supported", boolean(false)},
            {"note", quote("SPR-WS/EMR primary DRAM timing CSRs are not exposed via public uncore MMIO; reporting live UBOX 8086:3251 IMC BAR topology and DIMMMTR/MCMTR status only.")},
            {"pci_identity", quote(r9HexString(hostPciId, 4u))},
            {"ubox_bus", quote(r9HexString(topo.uboxBus, 1u))},
            {"ubox_pci_id", quote(r9HexString(topo.uboxPciId, 4u))},
            {"mmio_base_reg", quote(r9HexString(topo.mmioBaseReg, 4u))},
            {"mmio_base", quote(r9HexString(topo.mmioBase, 8u))},
            {"ecc_enabled", boolean(topo.eccEnabled)},
            {"mem_bars", array(memBarObjs)},
            {"populated_dimm_count", number(static_cast<double>(topo.populatedDimms.size()))},
            {"populated_dimms", array(dimmObjs)}
        });
    }

    const bool isNvl = (resolvedPlatform == "nvl");
    if (resolvedPlatform == "gnr") {
        core::GnrChannelTrainingRegs regs;
        const int rc = core::readGnrChannelTrainingRegs(*bundle.lowLevel, mcBar, regs);
        if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
        std::vector<std::string> rtlArr, iolArr, iocArr;
        for (std::size_t i = 0; i < 4u; ++i) {
            rtlArr.push_back(quote(r9HexString(regs.rtl[i], 4u)));
            iolArr.push_back(quote(r9HexString(regs.iol[i], 4u)));
            iocArr.push_back(quote(r9HexString(regs.iocomp[i], 4u)));
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("live-gnr")},
            {"hardware_accessed", boolean(true)},
            {"platform", quote("gnr")},
            {"mc_bar", quote(r9HexString(mcBar, 8u))},
            {"rtl", array(rtlArr)},
            {"iol", array(iolArr)},
            {"iocomp", array(iocArr)}
        });
    }

    if (isWrite) {
        if (opts.hasValue("--sagv-set")) {
            if (mchbar == 0u) {
                const int mRc = core::resolveIntelMchbar(*bundle.lowLevel, isNvl, mchbar);
                if (mRc != 0) return emitSubError(out, sub, 3, mRc, r9ErrnoMessage(mRc));
            }
            core::NvlSagvConfig sagvCfg;
            sagvCfg.mchbar = mchbar;
            const int rc = core::writeDynamicFreqSagv(
                *bundle.lowLevel, sagvCfg, core::S06ExecutionPolicy::SafeHardwareWrite,
                static_cast<std::uint8_t>(sagvSet));
            if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
            return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
                {"subcommand", quote(sub)},
                {"mode", quote("sagv-write")},
                {"hardware_accessed", boolean(true)},
                {"platform", quote(resolvedPlatform)},
                {"mchbar", quote(r9HexString(mchbar, 8u))},
                {"sagv_point", number(static_cast<double>(sagvSet))}
            });
        }

        const bool geardown = opts.hasFlag("--geardown");
        if (opts.hasValue("--trdpden")) {
            const int rc = core::writeSplitTrdpdenMailbox(
                *bundle.lowLevel, isNvl,
                static_cast<std::uint8_t>(loReg), static_cast<std::uint8_t>(loTarget),
                static_cast<int>(loShift), loMask,
                static_cast<std::uint8_t>(hiReg), static_cast<std::uint8_t>(hiTarget),
                static_cast<int>(hiShift), hiMask,
                static_cast<unsigned>(hiValShift), static_cast<std::uint32_t>(trdpdenVal),
                core::S06ExecutionPolicy::SafeHardwareWrite, 100u, geardown);
            if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
            return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
                {"subcommand", quote(sub)},
                {"mode", quote("split-trdpden-write")},
                {"hardware_accessed", boolean(true)},
                {"platform", quote(resolvedPlatform)},
                {"trdpden", number(static_cast<double>(trdpdenVal))},
                {"geardown", boolean(geardown)}
            });
        }

        bool skipped = false;
        const int rc = core::writeTimingMailbox(
            *bundle.lowLevel, isNvl, static_cast<unsigned>(uiIndex),
            static_cast<std::uint8_t>(regVal), static_cast<std::uint8_t>(targetVal),
            static_cast<int>(shiftVal), maskVal, static_cast<std::uint32_t>(writeVal),
            core::S06ExecutionPolicy::SafeHardwareWrite, skipped, 100u, geardown);
        if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("mailbox-write")},
            {"hardware_accessed", boolean(true)},
            {"platform", quote(resolvedPlatform)},
            {"ui_index", number(static_cast<double>(uiIndex))},
            {"reg", quote(r9HexString(regVal, 1u))},
            {"value", number(static_cast<double>(writeVal))},
            {"geardown", boolean(geardown)},
            {"skipped", boolean(skipped)}
        });
    }

    // Live Intel (NVL/ARL) read
    if (mchbar == 0u) {
        const int mRc = core::resolveIntelMchbar(*bundle.lowLevel, isNvl, mchbar);
        if (mRc != 0) return emitSubError(out, sub, 3, mRc, r9ErrnoMessage(mRc));
    }
    std::uint32_t freqReg = 0u;
    int rc = core::readIntelMemoryFreqReg(*bundle.lowLevel, mchbar, freqReg);
    std::uint64_t e088 = 0u;
    if (rc == 0) rc = core::r8MmioRead(*bundle.lowLevel, mchbar, 0xE088u, 4, e088);
    if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));

    const std::uint32_t e088Lo = static_cast<std::uint32_t>(e088 & 0xFFFFFFFFULL);
    Fields data = {
        {"subcommand", quote(sub)},
        {"mode", quote("live-read")},
        {"hardware_accessed", boolean(true)},
        {"platform", quote(resolvedPlatform)},
        {"mchbar", quote(r9HexString(mchbar, 8u))},
        {"mem_freq_reg", quote(r9HexString(freqReg, 4u))},
        {"mchbar_e088", quote(r9HexString(e088Lo, 4u))},
        {"odt_matrix_enabled", boolean(core::decodeOdtMatrixEnabled(e088Lo, isNvl))},
        {"geardown_enabled", boolean(core::decodeNvlGeardownEnabled(e088Lo))}
    };

    if (opts.hasFlag("--sagv-read")) {
        core::NvlSagvConfig sagvCfg;
        sagvCfg.mchbar = mchbar;
        std::uint8_t pt = 0u;
        rc = core::readDynamicFreqSagv(
            *bundle.lowLevel, sagvCfg, core::S06ExecutionPolicy::SafeHardwareWrite, pt);
        if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
        data.push_back(std::make_pair(std::string("sagv_point"), number(static_cast<double>(pt))));
    }

    if (opts.hasValue("--reg")) {
        core::NvlSagvConfig sagvCfg;
        sagvCfg.mchbar = mchbar;
        std::uint32_t timingVal = 0u;
        bool switched = false;
        rc = core::readNvlTimingMailbox(
            *bundle.lowLevel, sagvCfg,
            static_cast<std::uint8_t>(regVal), static_cast<std::uint8_t>(targetVal),
            static_cast<int>(shiftVal), maskVal,
            core::S06ExecutionPolicy::SafeHardwareWrite, timingVal, &switched);
        if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
        data.push_back(std::make_pair(std::string("mailbox_value"), number(static_cast<double>(timingVal))));
        data.push_back(std::make_pair(
            std::string("formatted_value"),
            quote(core::formatNvlTimingValue(static_cast<unsigned>(uiIndex), timingVal, true))));
        data.push_back(std::make_pair(std::string("sagv_switched"), boolean(switched)));
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ============================================================================
// 14. dram-tuners (offline meta/file/path + live read; write requires --apply)
// ============================================================================
int handleDramTuners(const std::vector<std::string> &args,
                     std::ostream &out,
                     const BackendFactory &factory) {
    const std::string sub = "dram-tuners";
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--meta", "--write", "--resolve-mchbar"
    };
    const std::vector<std::string> keys = {
        "--capture", "--file", "--path", "--platform",
        "--mchbar", "--offset", "--width", "--msr", "--cpu", "--value"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return emitSubError(out, sub, 2, -EINVAL, err);
    }
    if (!opts.positionals().empty()) {
        return emitSubError(out, sub, 2, -EINVAL,
                            "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCapture(sub, opts.getString("--capture"),
                                 std::map<std::string, std::string>(), out);
    }

    const bool isWrite = opts.hasFlag("--write") || opts.hasValue("--value");
    const bool isLiveTarget = opts.hasValue("--offset") || opts.hasValue("--msr");

    if (isWrite) {
        const int applyRc = r9RequireApplyFlag(opts, "r9-ddr5-mem dram-tuners write", err);
        if (applyRc != 0) {
            return emitSubError(out, sub, 2, applyRc, err, {
                {"hardware_accessed", boolean(false)}
            });
        }
        if (!isLiveTarget) {
            return emitSubError(out, sub, 2, -EINVAL,
                                "dram-tuners write requires --offset (MMIO) or --msr (MSR)");
        }
    }

    // Live MMIO or MSR read/write
    if (isLiveTarget) {
        if (opts.hasValue("--offset") && opts.hasValue("--msr")) {
            return emitSubError(out, sub, 2, -EINVAL, "Specify either --offset or --msr, not both");
        }
        const std::string platform = opts.getString("--platform", "nvl");
        if (platform != "nvl" && platform != "arl" && platform != "adl" && platform != "gnr") {
            return emitSubError(out, sub, 2, -EINVAL, "Invalid --platform: " + platform);
        }
        std::uint64_t writeVal = 0u;
        if (isWrite && !opts.getUInt64("--value", writeVal, err, ~static_cast<std::uint64_t>(0), true)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }

        if (opts.hasValue("--msr")) {
            std::uint64_t msrReg = 0u;
            std::uint64_t cpuIdx = 0u;
            if (!opts.getUInt64("--msr", msrReg, err, 0xFFFFFFFFULL, true) ||
                !opts.getUInt64("--cpu", cpuIdx, err, 1048575u, false, 0u)) {
                return emitSubError(out, sub, 2, -EINVAL, err);
            }
            R9CliLazyHardware hw(factory);
            core::R9LiveTransportBundle bundle;
            const int acqRc = hw.acquire(bundle, &err);
            if (acqRc != 0) {
                return emitSubError(out, sub, 3, acqRc, err.empty() ? r9ErrnoMessage(acqRc) : err);
            }
            std::string cpuVendor;
            const int intelRc = core::r9RequireIntelLiveHost(bundle, &cpuVendor);
            if (intelRc != 0) {
                const std::string detail = cpuVendor.empty()
                    ? std::string("Intel-only command refused on non-Intel host")
                    : ("Intel-only command refused on non-Intel host (" + cpuVendor + ")");
                return emitSubError(out, sub, 3, intelRc, detail, {
                    {"hardware_accessed", boolean(false)}
                });
            }
            if (isWrite) {
                const int rc = bundle.lowLevel->msrWrite(
                    static_cast<unsigned>(cpuIdx), static_cast<std::uint32_t>(msrReg), writeVal);
                if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
                return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
                    {"subcommand", quote(sub)},
                    {"mode", quote("live-msr-write")},
                    {"hardware_accessed", boolean(true)},
                    {"cpu", number(static_cast<double>(cpuIdx))},
                    {"msr", quote(r9HexString(msrReg, 4u))},
                    {"value", quote(r9HexString(writeVal, 8u))}
                });
            }
            std::uint64_t rdVal = 0u;
            const int rc = bundle.lowLevel->msrRead(
                static_cast<unsigned>(cpuIdx), static_cast<std::uint32_t>(msrReg), rdVal);
            if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
            return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
                {"subcommand", quote(sub)},
                {"mode", quote("live-msr-read")},
                {"hardware_accessed", boolean(true)},
                {"cpu", number(static_cast<double>(cpuIdx))},
                {"msr", quote(r9HexString(msrReg, 4u))},
                {"value", quote(r9HexString(rdVal, 8u))}
            });
        }

        // MMIO target
        std::uint64_t mchbar = 0u;
        std::uint64_t offset = 0u;
        std::uint64_t widthVal = 4u;
        if (opts.hasValue("--mchbar") && !opts.getUInt64("--mchbar", mchbar, err)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        if (!opts.hasValue("--mchbar") && !opts.hasFlag("--resolve-mchbar")) {
            return emitSubError(out, sub, 2, -EINVAL,
                                "MMIO access requires --mchbar HEX or --resolve-mchbar");
        }
        if (!opts.getUInt64("--offset", offset, err, ~static_cast<std::uint64_t>(0), true) ||
            !opts.getUInt64("--width", widthVal, err, 8u, false, 4u)) {
            return emitSubError(out, sub, 2, -EINVAL, err);
        }
        if (widthVal != 1u && widthVal != 2u && widthVal != 4u && widthVal != 8u) {
            return emitSubError(out, sub, 2, -EINVAL, "--width must be 1, 2, 4, or 8");
        }

        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        const int acqRc = hw.acquire(bundle, &err);
        if (acqRc != 0) {
            return emitSubError(out, sub, 3, acqRc, err.empty() ? r9ErrnoMessage(acqRc) : err);
        }
        std::string cpuVendor;
        const int intelRc = core::r9RequireIntelLiveHost(bundle, &cpuVendor);
        if (intelRc != 0) {
            const std::string detail = cpuVendor.empty()
                ? std::string("Intel-only command refused on non-Intel host")
                : ("Intel-only command refused on non-Intel host (" + cpuVendor + ")");
            return emitSubError(out, sub, 3, intelRc, detail, {
                {"hardware_accessed", boolean(false)}
            });
        }
        if (mchbar == 0u) {
            const int mRc = core::resolveIntelMchbar(*bundle.lowLevel, platform == "nvl", mchbar);
            if (mRc != 0) return emitSubError(out, sub, 3, mRc, r9ErrnoMessage(mRc));
        }

        if (isWrite) {
            const int rc = core::r8MmioWrite(
                *bundle.lowLevel, mchbar, offset, static_cast<int>(widthVal), writeVal);
            if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
            return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
                {"subcommand", quote(sub)},
                {"mode", quote("live-mmio-write")},
                {"hardware_accessed", boolean(true)},
                {"mchbar", quote(r9HexString(mchbar, 8u))},
                {"offset", quote(r9HexString(offset, 4u))},
                {"width", number(static_cast<double>(widthVal))},
                {"value", quote(r9HexString(writeVal, static_cast<unsigned>(widthVal)))}
            });
        }

        std::uint64_t rdVal = 0u;
        const int rc = core::r8MmioRead(
            *bundle.lowLevel, mchbar, offset, static_cast<int>(widthVal), rdVal);
        if (rc != 0) return emitSubError(out, sub, 3, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote(sub)},
            {"mode", quote("live-mmio-read")},
            {"hardware_accessed", boolean(true)},
            {"mchbar", quote(r9HexString(mchbar, 8u))},
            {"offset", quote(r9HexString(offset, 4u))},
            {"width", number(static_cast<double>(widthVal))},
            {"value", quote(r9HexString(rdVal, static_cast<unsigned>(widthVal)))}
        });
    }

    // Pure offline modes: path check, MRC defines parser, metadata catalog.
    Fields data = {
        {"subcommand", quote(sub)},
        {"mode", quote("offline")},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)}
    };

    if (opts.hasValue("--path")) {
        std::string normPath;
        const int pRc = core::normalizeDramTunerPathChecked(
            opts.getString("--path"), core::S06ExecutionPolicy::SafeHardwareWrite, normPath);
        if (pRc != 0) {
            return emitSubError(out, sub, 3, pRc,
                                "Rejected unsafe DRAM tuner path (absolute path or traversal forbidden)", {
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        data.push_back(std::make_pair(std::string("normalized_path"), quote(normPath)));
    }

    if (opts.hasValue("--file")) {
        std::string text;
        const int fRc = r9ReadCaptureFileText(opts.getString("--file"), text, err);
        if (fRc != 0) {
            return emitSubError(out, sub, 3, fRc, err, {
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        std::vector<core::MrcRegDefineEntry> defs;
        const int pRc = core::parseMrcRegDefines(text, defs);
        if (pRc != 0) {
            return emitSubError(out, sub, 3, pRc, "Failed to parse MRC register #define entries", {
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        std::vector<std::string> defObjs;
        defObjs.reserve(defs.size());
        for (std::size_t i = 0; i < defs.size(); ++i) {
            defObjs.push_back(object({
                {"name", quote(defs[i].name)},
                {"value", number(static_cast<double>(defs[i].value))},
                {"value_hex", quote(r9HexString(defs[i].value, 4u))}
            }));
        }
        data.push_back(std::make_pair(std::string("define_count"), number(static_cast<double>(defs.size()))));
        data.push_back(std::make_pair(std::string("defines"), array(defObjs)));
    }

    const std::vector<std::string> &gnrTabs = core::gnrDramTunerTabNames();
    const std::vector<std::string> &nvlTabs = core::nvlDramTunerTabNames();
    const std::vector<core::GnrTunerStringDelta> &deltas = core::gnrSpR8TunerStringDeltas();

    std::vector<std::string> gnrTabJson, nvlTabJson, deltaJson;
    for (std::size_t i = 0; i < gnrTabs.size(); ++i) gnrTabJson.push_back(quote(gnrTabs[i]));
    for (std::size_t i = 0; i < nvlTabs.size(); ++i) nvlTabJson.push_back(quote(nvlTabs[i]));
    for (std::size_t i = 0; i < deltas.size(); ++i) {
        deltaJson.push_back(object({
            {"old_label", quote(deltas[i].oldLabel)},
            {"new_r8_label", quote(deltas[i].newR8Label)},
            {"occurrences", number(static_cast<double>(deltas[i].occurrences))}
        }));
    }
    data.push_back(std::make_pair(std::string("gnr_tabs"), array(gnrTabJson)));
    data.push_back(std::make_pair(std::string("nvl_tabs"), array(nvlTabJson)));
    data.push_back(std::make_pair(std::string("gnr_r8_string_deltas"), array(deltaJson)));
    data.push_back(std::make_pair(
        std::string("s06_inventory_count"),
        number(static_cast<double>(core::r84S06ClassInventory().size()))));

    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

} // namespace

bool isR9D10Command(const std::string &name) {
    return name == kCmdName;
}

int runR9D10Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    if (args.empty() || args[0] != kCmdName) {
        return r9EmitEnvelope(out, args.empty() ? std::string() : args[0],
                              2, -EINVAL, "Unknown R9 D10 command", {});
    }
    if (args.size() < 2u) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Missing subcommand for r9-ddr5-mem", {});
    }

    const std::string &sub = args[1];
    if (sub == "spd-read")    return handleSpdRead(args, out, factory);
    if (sub == "spd-write")   return handleSpdWrite(args, out, factory);
    if (sub == "spd-decode")  return handleSpdDecode(args, out);
    if (sub == "pmic-read")   return handlePmicRead(args, out, factory);
    if (sub == "pmic-write")  return handlePmicWrite(args, out, factory);
    if (sub == "pmic-raw")    return handlePmicRaw(args, out, factory);
    if (sub == "ckd-read")    return handleCkdRead(args, out, factory);
    if (sub == "ckd-write")   return handleCkdWrite(args, out, factory);
    if (sub == "rcd-read")    return handleRcdRead(args, out, factory);
    if (sub == "rcd-write")   return handleRcdWrite(args, out, factory);
    if (sub == "rcd-errors")  return handleRcdErrors(args, out, factory);
    if (sub == "dimm-flex")   return handleDimmFlex(args, out, factory);
    if (sub == "memtime")     return handleMemtime(args, out, factory);
    if (sub == "dram-tuners") return handleDramTuners(args, out, factory);

    return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                          "Unknown r9-ddr5-mem subcommand: " + sub, {});
}

const char *r9D10HelpAppendix() {
    return "\nR9 D10 DDR5 memory subsystem commands (r84_s06_ddr5_mem):\n"
           "  r9-ddr5-mem spd-read    [--addr 0xA0|auto] [--bus auto|amd|amd-fch-smb|intel|mb-smb|ec-smbus|nvl-i2c|i2c-dev] [--out FILE] [--capture FILE]\n"
           "  r9-ddr5-mem spd-write   --file FILE --apply [--addr 0xA0] [--bus auto|amd|amd-fch-smb|intel|mb-smb|ec-smbus|nvl-i2c|i2c-dev] [--twr-us N]\n"
           "  r9-ddr5-mem spd-decode  --file FILE | --hex HEX | --capture FILE | --xmp-name NAME\n"
           "  r9-ddr5-mem pmic-read   [--addr 0x90|auto | --spd-addr 0xA0 | --addrs LIST] [--bus auto|amd|amd-fch-smb|intel|mb-smb|ec-smbus|nvl-i2c|i2c-dev] [--ren-hack] [--capture FILE]\n"
           "  r9-ddr5-mem pmic-write  --apply [--bus auto|amd|amd-fch-smb|intel|mb-smb|ec-smbus|nvl-i2c|i2c-dev] [--swa-mv N ...] [--ec-pmic2 [--hard-reset-cf9 --allow-hard-reset]]\n"
           "  r9-ddr5-mem pmic-raw    [--addr 0x90|auto] [--bus auto|amd|amd-fch-smb|intel|mb-smb|ec-smbus|nvl-i2c|i2c-dev] [--count 64] | --reg R --value V --apply\n"
           "  r9-ddr5-mem ckd-read    [--addr 0xB0 | --discover] [--bus auto|amd|amd-fch-smb|intel|mb-smb|ec-smbus|nvl-i2c|i2c-dev] [--capture FILE]\n"
           "  r9-ddr5-mem ckd-write   --apply [--addr 0xB0] [--bus auto|amd|amd-fch-smb|intel|mb-smb|ec-smbus|nvl-i2c|i2c-dev] (--regs BYTES | --file FILE | --offset OFF --value V)\n"
           "  r9-ddr5-mem rcd-read    [--addr 0xB0] [--bus auto|amd|amd-fch-smb|intel|mb-smb|ec-smbus|nvl-i2c|i2c-dev] [--discover] [--channel C --page P --reg R] [--dump-text]\n"
           "  r9-ddr5-mem rcd-write   --apply [--addr 0xB0] [--bus auto|amd|amd-fch-smb|intel|mb-smb|ec-smbus|nvl-i2c|i2c-dev] (--cmd C | --bytes B0..B3 | --field-val V | --file FILE)\n"
           "  r9-ddr5-mem rcd-errors  [--addr 0xB0] [--bus auto|amd|amd-fch-smb|intel|mb-smb|ec-smbus|nvl-i2c|i2c-dev] [--capture FILE]\n"
           "  r9-ddr5-mem dimm-flex   [--gen auto|nvl|arl|adl] [--enable BOOL --l1 N --l2 N --apply] [--file|--csv CSV]\n"
           "  r9-ddr5-mem memtime     [--platform auto|amd|nvl|arl|gnr|spr] [--bank N] [--refresh-slot S] [--sagv-read] [--sagv-set P --apply] [--capture FILE]\n"
           "  r9-ddr5-mem dram-tuners [--meta] [--path P] [--file FILE] [--offset OFF --mchbar H [--value V --apply]]\n";
}

} } // namespace octool::cli
