// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d05_cmd.h"

#include "json.h"
#include "r9_cli_common.h"
#include "core/board_panel.h"
#include "core/r84_s02b_board_eng.h"
#include "core/r9_parity_catalog.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <ostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifdef __linux__
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace octool { namespace cli {

namespace {

constexpr std::size_t kMaxBiosRomBytes = 64u * 1024u * 1024u;
constexpr std::size_t kMaxEcRomBytes = 1024u * 1024u;

int emitUsageError(std::ostream &out, const std::string &command, const std::string &msg) {
    return r9EmitEnvelope(out, command, 2, -EINVAL, msg, {});
}

int emitOpError(std::ostream &out,
                const std::string &command,
                int err,
                const std::string &msg,
                const Fields &extra = Fields()) {
    const int negErr = (err < 0) ? err : (err > 0 ? -err : -EIO);
    const std::string detail = msg.empty() ? r9ErrnoMessage(negErr) : msg;
    return r9EmitEnvelope(out, command, 3, negErr, detail, extra);
}

std::string trimString(const std::string &s) {
    const std::size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return std::string();
    const std::size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1u);
}

bool parseHexByteList(const std::string &csv,
                      std::size_t maxBytes,
                      std::vector<std::uint8_t> &out,
                      std::string &errorOut) {
    out.clear();
    const std::string t = trimString(csv);
    if (t.empty()) return true;
    std::istringstream iss(t);
    std::string token;
    while (std::getline(iss, token, ',')) {
        const std::string item = trimString(token);
        if (item.empty()) {
            errorOut = "Empty byte entry in hex list";
            out.clear();
            return false;
        }
        std::uint64_t val = 0u;
        if (!R9CliOptions::parseHex64(item, val, 0xFFu)) {
            errorOut = "Invalid hex byte in list: " + item;
            out.clear();
            return false;
        }
        if (out.size() >= maxBytes) {
            errorOut = "Byte list exceeds maximum length";
            out.clear();
            return false;
        }
        out.push_back(static_cast<std::uint8_t>(val));
    }
    return true;
}

bool parseDoubleCsv(const std::string &csv,
                    std::size_t maxItems,
                    std::vector<double> &out,
                    std::string &errorOut) {
    out.clear();
    const std::string t = trimString(csv);
    if (t.empty()) {
        errorOut = "Empty numeric CSV list";
        return false;
    }
    std::istringstream iss(t);
    std::string token;
    while (std::getline(iss, token, ',')) {
        const std::string item = trimString(token);
        double val = 0.0;
        if (item.empty() || !R9CliOptions::parseDouble(item, val, -1e12, 1e12)) {
            errorOut = "Invalid floating-point entry in CSV: " + item;
            out.clear();
            return false;
        }
        if (out.size() >= maxItems) {
            errorOut = "Numeric CSV list exceeds maximum length";
            out.clear();
            return false;
        }
        out.push_back(val);
    }
    if (out.empty()) {
        errorOut = "Empty numeric CSV list";
        return false;
    }
    return true;
}

std::string bytesToHexArrayJson(const std::vector<std::uint8_t> &bytes) {
    std::vector<std::string> items;
    items.reserve(bytes.size());
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        items.push_back(quote(r9HexString(bytes[i], 1u)));
    }
    return array(items);
}

std::string bytesToHexArrayJson(const std::uint8_t *data, std::size_t len) {
    std::vector<std::string> items;
    items.reserve(len);
    for (std::size_t i = 0; i < len; ++i) {
        items.push_back(quote(r9HexString(data[i], 1u)));
    }
    return array(items);
}

std::string stringsToJsonArray(const std::vector<std::string> &vals) {
    std::vector<std::string> items;
    items.reserve(vals.size());
    for (std::size_t i = 0; i < vals.size(); ++i) {
        items.push_back(quote(vals[i]));
    }
    return array(items);
}

int writeBinaryFileStrict(const std::string &path,
                          const std::vector<std::uint8_t> &data,
                          std::string &errorOut) {
    errorOut.clear();
    if (path.empty() || path.find('\0') != std::string::npos) {
        errorOut = "Invalid output file path";
        return -EINVAL;
    }
    std::ofstream ofs(path.c_str(), std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        errorOut = "Failed to open output file for writing: " + path;
        return -EACCES;
    }
    if (!data.empty()) {
        ofs.write(reinterpret_cast<const char *>(data.data()),
                  static_cast<std::streamsize>(data.size()));
    }
    ofs.flush();
    if (!ofs.good()) {
        errorOut = "I/O error while writing output file: " + path;
        return -EIO;
    }
    return 0;
}

int runOfflineCaptureSubcommand(const std::string &command,
                                const std::string &subcommand,
                                const std::string &capturePath,
                                const std::vector<std::string> &expectedActions,
                                std::ostream &out) {
    std::string rawJson;
    std::string ioErr;
    const int readRc = r9ReadCaptureFileText(capturePath, rawJson, ioErr, core::BoardPanelCaptureMaxBytes);
    if (readRc != 0) {
        return emitOpError(out, command, readRc, ioErr, {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    const core::BoardPanelResult decoded = core::decodeBoardPanelCapture(rawJson);
    if (decoded.error != 0) {
        return emitOpError(out, command, decoded.error, decoded.detail, {
            {"subcommand", quote(subcommand)},
            {"capture_file", quote(capturePath)},
            {"board", quote(decoded.board)},
            {"panel", quote(decoded.panel)},
            {"action", quote(decoded.action)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    bool actionAllowed = expectedActions.empty();
    for (std::size_t i = 0; i < expectedActions.size(); ++i) {
        if (decoded.action == expectedActions[i]) {
            actionAllowed = true;
            break;
        }
    }
    if (!actionAllowed) {
        return emitUsageError(out, command,
                              "Capture action '" + decoded.action +
                              "' does not match subcommand '" + subcommand + "'");
    }

    std::vector<std::string> fieldItems;
    fieldItems.reserve(decoded.fields.size());
    for (std::size_t i = 0; i < decoded.fields.size(); ++i) {
        const core::BoardPanelField &f = decoded.fields[i];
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
        {"capture_file", quote(capturePath)},
        {"board", quote(decoded.board)},
        {"panel", quote(decoded.panel)},
        {"action", quote(decoded.action)},
        {"field_count", number(static_cast<double>(decoded.fields.size()))},
        {"fields", array(fieldItems)}
    });
}

// ============================================================================
// Live Transport Adapters (bridging R9LiveTransportBundle -> r84_s02b_board_eng)
// ============================================================================

class LiveEcSmbusAdapter final : public core::IR84EcSmbusTransport {
public:
    explicit LiveEcSmbusAdapter(core::R8EcSmbusTransport &smbus) : smbus_(smbus) {}

    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out) override {
        return smbus_.readByte(addr, cmd, out);
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val) override {
        return smbus_.writeByte(addr, cmd, val);
    }
    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out) override {
        return smbus_.readWord(addr, cmd, out);
    }
    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val) override {
        return smbus_.writeWord(addr, cmd, val);
    }
    int readBlock(std::uint8_t addr, std::uint8_t cmd, std::uint8_t count,
                  std::vector<std::uint8_t> &out) override {
        out.clear();
        const std::size_t n = std::min<std::size_t>(count, 32u);
        if (n == 0u) return -EINVAL;
        std::uint8_t buf[32] = {};
        const int rc = smbus_.readSmbusBlock(addr, cmd, buf, n);
        if (rc == 0) out.assign(buf, buf + n);
        return rc;
    }
    int writeBlock(std::uint8_t addr, std::uint8_t cmd,
                   const std::vector<std::uint8_t> &data, std::uint8_t count) override {
        const std::size_t n = std::min<std::size_t>(std::min<std::size_t>(count, data.size()), 32u);
        if (n == 0u) return -EINVAL;
        return smbus_.writeSmbusBlock(addr, cmd, data.data(), n);
    }
    int readBlockProcess(std::uint8_t addr, std::uint8_t cmd,
                         const std::vector<std::uint8_t> &txData, std::uint8_t count,
                         std::vector<std::uint8_t> &rxOut) override {
        return core::r84EcSmbusBlockProcess(
            smbus_.ec(), smbus_.ec().clock(), addr, cmd, txData, count, rxOut);
    }
    int writeBlockProcess(std::uint8_t addr, std::uint8_t cmd,
                          const std::vector<std::uint8_t> &txData, std::uint8_t count,
                          std::vector<std::uint8_t> &rxOut) override {
        return core::r84EcSmbusBlockProcess(
            smbus_.ec(), smbus_.ec().clock(), addr, cmd, txData, count, rxOut);
    }
    int processCallRead(std::uint8_t addr, std::uint8_t cmd, std::uint16_t writeVal,
                        std::uint16_t &readOut) override {
        return core::r84EcSmbusProcessCall(
            smbus_.ec(), smbus_.ec().clock(), addr, cmd, writeVal, readOut);
    }
    int processCallWrite(std::uint8_t addr, std::uint8_t cmd, std::uint16_t writeVal,
                         std::uint16_t &readOut) override {
        return core::r84EcSmbusProcessCall(
            smbus_.ec(), smbus_.ec().clock(), addr, cmd, writeVal, readOut);
    }
    int quickRead(std::uint8_t addr) override {
        return core::r84EcSmbusQuickRead(smbus_.ec(), smbus_.ec().clock(), addr);
    }
    int quickWrite(std::uint8_t addr) override {
        return core::r84EcSmbusQuickWrite(smbus_.ec(), smbus_.ec().clock(), addr);
    }
    int receiveByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out) override {
        return core::r84EcSmbusReceiveByte(smbus_.ec(), smbus_.ec().clock(), addr, cmd, out);
    }
    int sendByte(std::uint8_t addr, std::uint8_t cmd) override {
        return core::r84EcSmbusSendByte(smbus_.ec(), smbus_.ec().clock(), addr, cmd);
    }

private:
    core::R8EcSmbusTransport &smbus_;
};

bool isAmdHostPlatform(const core::R9LiveTransportBundle &bundle) {
    if (!bundle.lowLevel) return false;
    std::uint32_t idReg = 0u;
    if (bundle.lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, idReg) != 0) {
        return false;
    }
    const std::uint16_t vendor = static_cast<std::uint16_t>(idReg & 0xFFFFu);
    return (vendor == 0x1022u || vendor == 0x1002u);
}

// Per ELF SIO::SIO (0x4c399f..0x4c3a33): auto-probe PCI 0:0.0 for AMD 1022:14B5 / 1022:14D8
// (and AM5 Phoenix 1022:14E8) to enable the Nuvoton SIO AMD HWM/LDN-0x0B quirk automatically.
bool detectAmdSioQuirk(core::R8LowLevelBus &bus) {
    std::uint32_t idReg = 0u;
    if (bus.pciRead(0u, 0u, 0u, 0x00u, 4, idReg) != 0) {
        return false;
    }
    const std::uint16_t vid = static_cast<std::uint16_t>(idReg & 0xFFFFu);
    const std::uint16_t did = static_cast<std::uint16_t>((idReg >> 16u) & 0xFFFFu);
    if (vid != 0x1022u || did == 0xFFFFu || did == 0x0000u) {
        return false;
    }
    return (did == 0x14B5u || did == 0x14D8u || did == 0x14E8u);
}

enum class PchSmbBusKind {
    Auto,
    Amd,
    AmdFchSmb,
    Pch,
    I2cDev
};

bool parsePchSmbBus(const std::string &raw, PchSmbBusKind &out) {
    std::string low(raw);
    for (std::size_t i = 0; i < low.size(); ++i) {
        low[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(low[i])));
    }
    if (low == "auto") { out = PchSmbBusKind::Auto; return true; }
    if (low == "amd") { out = PchSmbBusKind::Amd; return true; }
    if (low == "amd-fch-smb" || low == "amd-fch" || low == "fchsmb" || low == "fch-smb") {
        out = PchSmbBusKind::AmdFchSmb;
        return true;
    }
    if (low == "pch" || low == "mbsmb" || low == "mb-smb" || low == "intel" || low == "smbus") {
        out = PchSmbBusKind::Pch;
        return true;
    }
    if (low == "i2c-dev" || low == "i2c") { out = PchSmbBusKind::I2cDev; return true; }
    return false;
}

class LivePchSmbusAdapter final : public core::IR84PchSmbusTransport {
public:
    LivePchSmbusAdapter(core::R8LowLevelBus &bus,
                        core::R8MbSmbTransport &mbSmb,
                        std::uint16_t ioBase)
        : bus_(&bus),
          mbSmb_(&mbSmb),
          smbus_(&mbSmb),
          amdFch_(nullptr),
          ioBase_(ioBase),
          isIntelPch_(true) {}

    LivePchSmbusAdapter(core::R8SmbusI2cTransport &smbus,
                        core::R8AmdFchSmbTransport *amdFch,
                        std::uint16_t ioBase)
        : bus_(nullptr),
          mbSmb_(nullptr),
          smbus_(&smbus),
          amdFch_(amdFch),
          ioBase_(ioBase),
          isIntelPch_(false) {}

    int scanValidAddresses(std::vector<std::uint8_t> &addrsOut) override {
        addrsOut.clear();
        if (!smbus_) return -ENODEV;
        for (unsigned addr = 0x02u; addr <= 0xFEu; addr += 2u) {
            if (smbus_->probeAddress(static_cast<std::uint8_t>(addr)) == core::R8BusProbeStatus::Hit) {
                addrsOut.push_back(static_cast<std::uint8_t>(addr));
            }
        }
        return 0;
    }
    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out) override {
        return smbus_ ? smbus_->readByte(addr, cmd, out) : -ENODEV;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val) override {
        return smbus_ ? smbus_->writeByte(addr, cmd, val) : -ENODEV;
    }
    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out) override {
        return smbus_ ? smbus_->readWord(addr, cmd, out) : -ENODEV;
    }
    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val) override {
        return smbus_ ? smbus_->writeWord(addr, cmd, val) : -ENODEV;
    }
    int readBlock(std::uint8_t addr, std::uint8_t cmd, std::uint8_t count,
                  std::vector<std::uint8_t> &out) override {
        out.clear();
        if (!smbus_) return -ENODEV;
        const std::size_t n = std::min<std::size_t>(count, 32u);
        if (n == 0u) return -EINVAL;
        std::uint8_t buf[32] = {};
        const int rc = smbus_->readBlock(addr, &cmd, 1u, buf, n);
        if (rc == 0) out.assign(buf, buf + n);
        return rc;
    }
    int writeBlock(std::uint8_t addr, std::uint8_t cmd,
                   const std::vector<std::uint8_t> &data, std::uint8_t count) override {
        if (!smbus_) return -ENODEV;
        const std::size_t n = std::min<std::size_t>(std::min<std::size_t>(count, data.size()), 32u);
        if (n == 0u) return -EINVAL;
        return smbus_->writeBlock(addr, &cmd, 1u, data.data(), n);
    }
    int readBlockProcess(std::uint8_t addr, std::uint8_t cmd,
                         const std::vector<std::uint8_t> &txData, std::uint8_t count,
                         std::vector<std::uint8_t> &rxOut) override {
        rxOut.clear();
        if (!isIntelPch_ || !bus_) return -EOPNOTSUPP;
        return core::r84PchSmbusBlockProcess(*bus_, endpoint(), addr, cmd, txData, count, rxOut);
    }
    int writeBlockProcess(std::uint8_t addr, std::uint8_t cmd,
                          const std::vector<std::uint8_t> &txData, std::uint8_t count,
                          std::vector<std::uint8_t> &rxOut) override {
        rxOut.clear();
        if (!isIntelPch_ || !bus_) return -EOPNOTSUPP;
        return core::r84PchSmbusBlockProcess(*bus_, endpoint(), addr, cmd, txData, count, rxOut);
    }
    int processCallRead(std::uint8_t addr, std::uint8_t cmd, std::uint16_t writeVal,
                        std::uint16_t &readOut) override {
        readOut = 0u;
        if (!isIntelPch_ || !bus_) return -EOPNOTSUPP;
        return core::r84PchSmbusProcessCall(*bus_, endpoint(), addr, cmd, writeVal, readOut);
    }
    int processCallWrite(std::uint8_t addr, std::uint8_t cmd, std::uint16_t writeVal,
                         std::uint16_t &readOut) override {
        readOut = 0u;
        if (!isIntelPch_ || !bus_) return -EOPNOTSUPP;
        return core::r84PchSmbusProcessCall(*bus_, endpoint(), addr, cmd, writeVal, readOut);
    }
    int quickRead(std::uint8_t addr) override {
        if (isIntelPch_ && bus_) {
            return core::r84PchSmbusQuick(*bus_, endpoint(), addr, true);
        }
        if (!smbus_) return -ENODEV;
        core::R8BusStatus diag;
        const core::R8BusProbeStatus st = smbus_->probeAddress(addr, &diag);
        if (st == core::R8BusProbeStatus::Hit) return 0;
        if (st == core::R8BusProbeStatus::Miss) return -ENXIO;
        return (diag.error != 0) ? diag.error : -EIO;
    }
    int quickWrite(std::uint8_t addr) override {
        if (isIntelPch_ && bus_) {
            return core::r84PchSmbusQuick(*bus_, endpoint(), addr, false);
        }
        return -EOPNOTSUPP;
    }
    int receiveByte(std::uint8_t addr, std::uint8_t &out) override {
        out = 0u;
        if (isIntelPch_ && bus_) {
            return core::r84PchSmbusReceiveByte(*bus_, endpoint(), addr, out);
        }
        if (amdFch_) {
            return amdFch_->txRx(addr, nullptr, 0u, &out, 1u);
        }
        return -EOPNOTSUPP;
    }
    int sendByte(std::uint8_t addr, std::uint8_t cmd) override {
        if (isIntelPch_ && bus_) {
            return core::r84PchSmbusSendByte(*bus_, endpoint(), addr, cmd);
        }
        if (amdFch_) {
            return amdFch_->txRx(addr, &cmd, 1u, nullptr, 0u);
        }
        return smbus_ ? smbus_->writeBlock(addr, &cmd, 1u, nullptr, 0u) : -ENODEV;
    }
    int i2cRead(std::uint8_t addr, std::uint8_t cmd, std::uint16_t len,
                std::vector<std::uint8_t> &out) override {
        out.clear();
        if (isIntelPch_ && bus_) {
            return core::r84PchSmbusI2cReadBounded(*bus_, ioBase_, addr, cmd, len, out);
        }
        if (!amdFch_ && smbus_) {
            const std::uint8_t n = static_cast<std::uint8_t>(std::min<std::uint16_t>(len, 32u));
            return readBlock(addr, cmd, n, out);
        }
        return -EOPNOTSUPP;
    }

private:
    core::R84PchSmbusBusEndpoint endpoint() const {
        core::R84PchSmbusBusEndpoint ep;
        if (mbSmb_) {
            ep.useMmio = (mbSmb_->config().accessMode == core::R8MbSmbAccessMode::Mmio);
            ep.mmioBase = mbSmb_->config().mmioBase;
        }
        ep.ioBase = ioBase_;
        return ep;
    }

    core::R8LowLevelBus *bus_;
    core::R8MbSmbTransport *mbSmb_;
    core::R8SmbusI2cTransport *smbus_;
    core::R8AmdFchSmbTransport *amdFch_;
    std::uint16_t ioBase_;
    bool isIntelPch_;
};

class LiveLegacyVrmBackend final : public core::IR84LegacyVrmBackend {
public:
    LiveLegacyVrmBackend(core::IR84EcSmbusTransport &ecSmbus,
                         std::uint8_t addr,
                         core::R84LegacyVrmType vrmType,
                         int checkVrmCode,
                         std::size_t statusCount = 84u)
        : ecSmbus_(ecSmbus),
          addr_(addr),
          vrmType_(vrmType),
          checkVrmCode_(checkVrmCode),
          statusCount_(statusCount) {}

    int checkVrmCode() const override { return checkVrmCode_; }
    core::R84LegacyVrmType detectType() const override { return vrmType_; }

    int readStatusTable(std::vector<std::pair<std::string, std::uint32_t>> &out) override {
        out.clear();
        out.reserve(statusCount_);
        for (std::size_t i = 0; i < statusCount_; ++i) {
            std::uint8_t val = 0u;
            const int rc = ecSmbus_.readByte(addr_, static_cast<std::uint8_t>(i), val);
            if (rc != 0) {
                out.clear();
                return rc;
            }
            out.push_back(std::make_pair(
                "VRM_REG_" + std::to_string(static_cast<unsigned>(i)),
                static_cast<std::uint32_t>(val)));
        }
        return 0;
    }

    int writeStatusEntry(std::size_t index, std::uint32_t value) override {
        if (index >= statusCount_ || value > 0xFFu) return -EINVAL;
        return ecSmbus_.writeByte(addr_, static_cast<std::uint8_t>(index),
                                  static_cast<std::uint8_t>(value & 0xFFu));
    }

    int readSaTelemetry(core::R84VrmTelemetry &out) override {
        if (vrmType_ == core::R84LegacyVrmType::Vrm6926) {
            std::uint16_t r8b = 0u, r8c = 0u, r96 = 0u, r8d = 0u, r88 = 0u, r89 = 0u, r97 = 0u;
            int rc = ecSmbus_.readWord(addr_, 0x8Bu, r8b);
            if (rc == 0) rc = ecSmbus_.readWord(addr_, 0x8Cu, r8c);
            if (rc == 0) rc = ecSmbus_.readWord(addr_, 0x96u, r96);
            if (rc == 0) rc = ecSmbus_.readWord(addr_, 0x8Du, r8d);
            if (rc == 0) rc = ecSmbus_.readWord(addr_, 0x88u, r88);
            if (rc == 0) rc = ecSmbus_.readWord(addr_, 0x89u, r89);
            if (rc == 0) rc = ecSmbus_.readWord(addr_, 0x97u, r97);
            if (rc != 0) return rc;
            out = core::R84VrmReadSaController::computeVrm6926Telemetry(
                r8b, static_cast<std::int16_t>(r8c), r96, r8d, r88, r89, r97);
            return 0;
        }
        if (vrmType_ == core::R84LegacyVrmType::Vrm132) {
            // Matches ELF vrm132::get_{v,i,p,t,vin,iin,pin} (0x3be380..0x3be592): Page 7 regs
            // 0x16 (Vout), 0x18 (Iout), 0x2C (Pout), 0x1A (Temp), 0x10 (Vin), 0x12 (Iin), 0x2E (Pin).
            std::uint16_t rV = 0u, rI = 0u, rP = 0u, rT = 0u, rVin = 0u, rIin = 0u, rPin = 0u;
            int rc = ecSmbus_.writeByte(addr_, 0xFFu, 7u);
            if (rc == 0) rc = ecSmbus_.readWord(addr_, 0x16u, rV);
            if (rc == 0) rc = ecSmbus_.readWord(addr_, 0x18u, rI);
            if (rc == 0) rc = ecSmbus_.readWord(addr_, 0x2Cu, rP);
            if (rc == 0) rc = ecSmbus_.readWord(addr_, 0x1Au, rT);
            if (rc == 0) rc = ecSmbus_.readWord(addr_, 0x10u, rVin);
            if (rc == 0) rc = ecSmbus_.readWord(addr_, 0x12u, rIin);
            if (rc == 0) rc = ecSmbus_.readWord(addr_, 0x2Eu, rPin);
            if (rc != 0) return rc;
            out = core::R84VrmReadSaController::computeVrm132Telemetry(
                rV, rI, rP, rT, rVin, rIin, rPin);
            return 0;
        }
        std::uint8_t rawV = 0u, rawI = 0u, rawT = 0u, rawVin = 0u, rawIin = 0u;
        int rc = ecSmbus_.readByte(addr_, 0x8Bu, rawV);
        if (rc == 0) rc = ecSmbus_.readByte(addr_, 0x8Cu, rawI);
        if (rc == 0) rc = ecSmbus_.readByte(addr_, 0x8Du, rawT);
        if (rc == 0) rc = ecSmbus_.readByte(addr_, 0x88u, rawVin);
        if (rc == 0) rc = ecSmbus_.readByte(addr_, 0x89u, rawIin);
        if (rc != 0) return rc;
        out = core::R84VrmReadSaController::computeVrm1405Telemetry(
            rawV, rawI, rawT, rawVin, rawIin);
        return 0;
    }

    int mps2971SetLoadline(int) override { return -EOPNOTSUPP; }
    int mps2971SetVcoreMv(int) override { return -EOPNOTSUPP; }
    int mps2971DisableOcp() override { return -EOPNOTSUPP; }
    int mps2971DisableOtp() override { return -EOPNOTSUPP; }

private:
    core::IR84EcSmbusTransport &ecSmbus_;
    std::uint8_t addr_;
    core::R84LegacyVrmType vrmType_;
    int checkVrmCode_;
    std::size_t statusCount_;
};

// Safe Linux USB Oscilloscope (Artery AT32 VID 0x2E3C / PID 0x5740) probe.
// Never calls exit(0) (H03 fix); returns -ENODEV cleanly when absent.
class LiveUsbOscTransport final : public core::IR84UsbOscTransport {
public:
#ifdef __linux__
    LiveUsbOscTransport() : fd_(-1) {}
#else
    LiveUsbOscTransport() {}
#endif
    LiveUsbOscTransport(const LiveUsbOscTransport &) = delete;
    LiveUsbOscTransport &operator=(const LiveUsbOscTransport &) = delete;
    ~LiveUsbOscTransport() override { (void)closePort(); }

    int probeComPort(int &portOut) override {
        portOut = 0xFF;
#ifdef __linux__
        DIR *dir = ::opendir("/sys/class/tty");
        if (!dir) return -ENODEV;
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(dir)) != nullptr) {
            const std::string name(ent->d_name);
            if (name.compare(0u, 6u, "ttyACM") != 0) continue;
            const std::string base = "/sys/class/tty/" + name + "/device/../";
            std::ifstream vf((base + "idVendor").c_str());
            std::ifstream pf((base + "idProduct").c_str());
            std::string vidStr, pidStr;
            if (!vf || !pf || !(vf >> vidStr) || !(pf >> pidStr)) continue;
            std::uint64_t vid = 0u, pid = 0u;
            if (!R9CliOptions::parseHex64(vidStr, vid, 0xFFFFu) ||
                !R9CliOptions::parseHex64(pidStr, pid, 0xFFFFu)) {
                continue;
            }
            if (vid == kUsbVid && pid == kUsbPid) {
                std::uint64_t idx = 0u;
                if (R9CliOptions::parseUInt64(name.substr(6u), idx, 254u)) {
                    portOut = static_cast<int>(idx);
                    ::closedir(dir);
                    return 0;
                }
            }
        }
        ::closedir(dir);
#endif
        return -ENODEV;
    }

    int openPort(int port) override {
        if (port < 0 || port > 254) return -EINVAL;
#ifdef __linux__
        // SA-01 FIX: close any existing FD before opening a new one, and set O_CLOEXEC.
        (void)closePort();
        const std::string path = "/dev/ttyACM" + std::to_string(port);
        const int fd = ::open(path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return -errno;
        struct termios tio;
        if (::tcgetattr(fd, &tio) == 0) {
            ::cfmakeraw(&tio);
            ::cfsetispeed(&tio, B115200);
            ::cfsetospeed(&tio, B115200);
            (void)::tcsetattr(fd, TCSANOW, &tio);
        }
        fd_ = fd;
        return 0;
#else
        return -ENODEV;
#endif
    }

    int setSampleRate(double rate, std::uint32_t *prescalerOut) override {
        const std::uint32_t p = core::R84UsbOscController::prescalerForSampleRate(rate);
        if (prescalerOut) *prescalerOut = p;
#ifdef __linux__
        if (fd_ < 0) return -ENODEV;
        const std::array<std::uint8_t, 7> pkt =
            core::R84UsbOscController::buildPrescalerPacket(rate);
        const ssize_t wr = ::write(fd_, pkt.data(), pkt.size());
        return (wr == static_cast<ssize_t>(pkt.size())) ? 0 : -EIO;
#else
        return -ENODEV;
#endif
    }

    int readChannel1Mv(std::size_t sampleCount, std::vector<int> &samplesMv) override {
        samplesMv.clear();
        if (sampleCount == 0u || sampleCount > 65536u) return -EINVAL;
#ifdef __linux__
        if (fd_ < 0) return -ENODEV;
        std::vector<std::uint8_t> raw(sampleCount * 2u, 0u);
        const ssize_t got = ::read(fd_, raw.data(), raw.size());
        if (got < 2) return (got < 0) ? -errno : -EIO;
        const std::size_t count = static_cast<std::size_t>(got) / 2u;
        samplesMv.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint16_t adc = static_cast<std::uint16_t>(
                raw[i * 2u] | (static_cast<unsigned>(raw[i * 2u + 1u]) << 8u));
            samplesMv.push_back(static_cast<int>(core::R84UsbOscController::rawAdc12ToMv(adc)));
        }
        return 0;
#else
        return -ENODEV;
#endif
    }

    int closePort() override {
#ifdef __linux__
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
#endif
        return 0;
    }

private:
#ifdef __linux__
    int fd_;
#endif
};

// Minimal live platform adapter for R84GetAcLlEngine::run.
class LiveGetAcLlPlatform final : public core::IR84GetAcLlPlatform {
public:
    LiveGetAcLlPlatform(core::R8LowLevelBus &bus, unsigned cpu, int checkVrmCode)
        : bus_(bus), cpu_(cpu), checkVrmCode_(checkVrmCode) {}

    bool isAmdCpu() const override {
        const core::CpuIdReply r = bus_.cpuid(cpu_, 0u, 0u);
        if (r.error != 0) return false;
        // "AuthenticAMD": EBX=0x68747541, EDX=0x69746e65, ECX=0x444d4163
        return r.words[1] == 0x68747541u &&
               r.words[3] == 0x69746E65u &&
               r.words[2] == 0x444D4163u;
    }

    unsigned logicalCpuCount() const override { return 8u; }
    int checkVrmCode() const override { return checkVrmCode_; }

    int readVrmLoadlineCode(int &llCodeOut) override {
        llCodeOut = 0;
        return -EOPNOTSUPP;
    }

    int readMsr1AD(std::array<std::uint8_t, 8> &origOut) override {
        std::uint64_t val = 0u;
        const int rc = bus_.msrRead(cpu_, 0x1ADu, val);
        if (rc != 0) return rc;
        for (std::size_t i = 0; i < 8u; ++i) {
            origOut[i] = static_cast<std::uint8_t>((val >> (i * 8u)) & 0xFFu);
        }
        return 0;
    }

    int writeMsr1AD(const std::array<std::uint8_t, 8> &ratios) override {
        std::uint64_t val = 0u;
        for (std::size_t i = 0; i < 8u; ++i) {
            val |= (static_cast<std::uint64_t>(ratios[i]) << (i * 8u));
        }
        return bus_.msrWrite(cpu_, 0x1ADu, val);
    }

    int isVrmManualMode(bool &manualOut) override {
        manualOut = false;
        return -EOPNOTSUPP;
    }
    int readVrmVcoreMv(int &mvOut) override {
        mvOut = 0;
        return -EOPNOTSUPP;
    }
    int writeVrmVcoreMv(int) override { return -EOPNOTSUPP; }
    int setVrmOffsetMode() override { return -EOPNOTSUPP; }
    int readVrmCurrentA(double &ampsOut) override {
        ampsOut = 0.0;
        return -EOPNOTSUPP;
    }
    int readSioVcoreRawMv(int &rawMvOut) override {
        rawMvOut = 0;
        return -EOPNOTSUPP;
    }
    int runTransientBurst(unsigned, unsigned,
                          std::vector<int> &, std::vector<int> &,
                          std::vector<double> &) override {
        return -EOPNOTSUPP;
    }

private:
    core::R8LowLevelBus &bus_;
    unsigned cpu_;
    int checkVrmCode_;
};

// Strictly in-memory offline mock flash device used ONLY by `r9-flashec patch-offline --verify-mock`.
// NEVER touches real hardware SPI flash!
class OfflineMemoryFlashMock final : public core::IR84VirtualFlashDevice {
public:
    OfflineMemoryFlashMock() : image_(kEcFlashSizeBytes, 0xFFu) {}

    bool isOfflineMockDevice() const override { return true; }

    int readCurrentVersion(std::string &verOut, std::uint8_t &brdOut) override {
        const int rc = core::R84FlashEcEngine::findTargetVersion(image_, verOut);
        brdOut = image_[core::R84FlashEcEngine::kBrdTypeOffsetB];
        return rc;
    }

    int readImage128k(std::vector<std::uint8_t> &out) override {
        out = image_;
        return 0;
    }

    int eraseAndProgram128k(const std::vector<std::uint8_t> &image,
                            const std::string &,
                            int,
                            bool) override {
        if (image.size() != kEcFlashSizeBytes) return -EINVAL;
        image_ = image;
        return 0;
    }

private:
    std::vector<std::uint8_t> image_;
};

// ============================================================================
// Parsing helpers for enums
// ============================================================================

bool parseEcSmbusProtocol(const std::string &s, core::R84EcSmbusProtocol &out) {
    if (s == "byte") { out = core::R84EcSmbusProtocol::Byte; return true; }
    if (s == "word") { out = core::R84EcSmbusProtocol::Word; return true; }
    if (s == "block") { out = core::R84EcSmbusProtocol::Block; return true; }
    if (s == "block-process") { out = core::R84EcSmbusProtocol::BlockProcess; return true; }
    if (s == "process-call") { out = core::R84EcSmbusProtocol::ProcessCall; return true; }
    if (s == "quick") { out = core::R84EcSmbusProtocol::Quick; return true; }
    if (s == "send-rec") { out = core::R84EcSmbusProtocol::SendRecByte; return true; }
    return false;
}

bool parsePchSmbusProtocol(const std::string &s, core::R84PchSmbusProtocol &out) {
    if (s == "byte") { out = core::R84PchSmbusProtocol::Byte; return true; }
    if (s == "word") { out = core::R84PchSmbusProtocol::Word; return true; }
    if (s == "block") { out = core::R84PchSmbusProtocol::Block; return true; }
    if (s == "block-process") { out = core::R84PchSmbusProtocol::BlockProcess; return true; }
    if (s == "process-call") { out = core::R84PchSmbusProtocol::ProcessCall; return true; }
    if (s == "quick") { out = core::R84PchSmbusProtocol::Quick; return true; }
    if (s == "send-rec") { out = core::R84PchSmbusProtocol::SendRecByte; return true; }
    if (s == "i2c-read") { out = core::R84PchSmbusProtocol::I2cRead; return true; }
    return false;
}

bool parseSioSmbProtocol(const std::string &s, core::R84SioSmbProtocol &out) {
    if (s == "byte") { out = core::R84SioSmbProtocol::Byte; return true; }
    if (s == "word") { out = core::R84SioSmbProtocol::Word; return true; }
    if (s == "block") { out = core::R84SioSmbProtocol::Block; return true; }
    return false;
}

bool parsePeciPresetGroup(const std::string &s, core::R84PeciPresetGroup &out) {
    if (s == "pkg-config") { out = core::R84PeciPresetGroup::PkgConfig; return true; }
    if (s == "ia-msr") { out = core::R84PeciPresetGroup::IaMsr; return true; }
    if (s == "pci-local") { out = core::R84PeciPresetGroup::PciConfigLocal; return true; }
    if (s == "pci-config") { out = core::R84PeciPresetGroup::PciConfig; return true; }
    return false;
}

bool parseFivrDomain(const std::string &s, core::R84FivrDomain &out) {
    if (s == "sa1n2" || s == "0") { out = core::R84FivrDomain::Sa1n2; return true; }
    if (s == "vccu1n2" || s == "1") { out = core::R84FivrDomain::Vccu1n2; return true; }
    if (s == "ht31" || s == "2") { out = core::R84FivrDomain::Ht31; return true; }
    if (s == "ring" || s == "3") { out = core::R84FivrDomain::Ring; return true; }
    if (s == "core" || s == "4") { out = core::R84FivrDomain::Core; return true; }
    return false;
}

const char *slipstreamSigName(core::R84SlipstreamSignature sig) {
    switch (sig) {
    case core::R84SlipstreamSignature::None: return "none";
    case core::R84SlipstreamSignature::CortexMSigA: return "cortex_m_sig_a";
    case core::R84SlipstreamSignature::CortexMSigB: return "cortex_m_sig_b";
    case core::R84SlipstreamSignature::FallbackPrimary: return "fallback_primary";
    case core::R84SlipstreamSignature::FallbackSecondary: return "fallback_secondary";
    }
    return "unknown";
}

// ============================================================================
// r9-board-eng Subcommand Handlers (15 subcommands)
// ============================================================================

int handleEcSmb(const std::vector<std::string> &args,
                std::ostream &out,
                const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--hex"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--port", "--protocol", "--addr", "--cmd", "--count", "--value", "--data"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply")) {
            return emitUsageError(out, cmd, "--capture cannot be combined with --apply");
        }
        return runOfflineCaptureSubcommand(cmd, "ecsmb", opts.getString("--capture"), {"s02b-ecsmbus"}, out);
    }

    const std::string op = opts.getString("--op", "read");
    if (op != "read" && op != "write" && op != "scan") {
        return emitUsageError(out, cmd, "Invalid --op for ecsmb (expected read|write|scan): " + op);
    }
    std::uint64_t port = 1u;
    if (!opts.getUInt64("--port", port, err, 2u, false, 1u) || (port != 1u && port != 2u)) {
        return emitUsageError(out, cmd, err.empty() ? "Invalid --port (expected 1 or 2)" : err);
    }

    if (op == "write" && r9RequireApplyFlag(opts, "r9-board-eng ecsmb write", err) != 0) {
        return emitUsageError(out, cmd, err);
    }

    core::R84EcSmbusProtocol proto = core::R84EcSmbusProtocol::Byte;
    std::uint64_t addr = 0u, regCmd = 0u, count = 8u, value = 0u;
    std::vector<std::uint8_t> blockBytes;
    if (op != "scan") {
        const std::string protoStr = opts.getString("--protocol", "byte");
        if (!parseEcSmbusProtocol(protoStr, proto)) {
            return emitUsageError(out, cmd, "Invalid --protocol for ecsmb: " + protoStr);
        }
        if (!opts.getHex64("--addr", addr, err, 0xFFu, true)) return emitUsageError(out, cmd, err);
        if (!opts.getHex64("--cmd", regCmd, err, 0xFFu, false, 0u)) return emitUsageError(out, cmd, err);
        if (!opts.getUInt64("--count", count, err, 32u, false, 8u)) return emitUsageError(out, cmd, err);
        const bool needVal = (op == "write" &&
                              (proto == core::R84EcSmbusProtocol::Byte ||
                               proto == core::R84EcSmbusProtocol::Word ||
                               proto == core::R84EcSmbusProtocol::ProcessCall));
        if (!opts.getHex64("--value", value, err, 0xFFFFu, needVal, 0u)) return emitUsageError(out, cmd, err);
        if (opts.hasValue("--data") && !parseHexByteList(opts.getString("--data"), 32u, blockBytes, err)) {
            return emitUsageError(out, cmd, err);
        }
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, cmd, acqRc, err);

    LiveEcSmbusAdapter adapter(*bundle.ecSmbusConcrete);
    core::R84EcSmbusController ctrl(*bundle.ec, adapter);
    for (std::size_t i = 0; i < blockBytes.size(); ++i) {
        (void)ctrl.setBlockByte(static_cast<int>(i), blockBytes[i]);
    }

    if (op == "scan") {
        std::vector<std::uint8_t> addrs;
        const int rc = ctrl.populateValidAddresses(static_cast<int>(port), addrs);
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("ecsmb")},
            {"op", quote("scan")},
            {"port", number(static_cast<double>(port))},
            {"addresses", bytesToHexArrayJson(addrs)},
            {"count", number(static_cast<double>(addrs.size()))},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)}
        });
    }

    const core::R84EcSmbusTransferResult res =
        (op == "read")
            ? ctrl.readTransfer(static_cast<int>(port), proto, static_cast<std::uint8_t>(addr),
                                static_cast<std::uint8_t>(regCmd), static_cast<int>(count),
                                static_cast<std::uint16_t>(value), opts.hasFlag("--hex"))
            : ctrl.writeTransfer(static_cast<int>(port), proto, static_cast<std::uint8_t>(addr),
                                 static_cast<std::uint8_t>(regCmd), static_cast<int>(count),
                                 static_cast<std::uint16_t>(value));
    if (res.error != 0) {
        return emitOpError(out, cmd, res.error, res.statusText, {
            {"subcommand", quote("ecsmb")},
            {"op", quote(op)},
            {"status_text", quote(res.statusText)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)}
        });
    }
    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote("ecsmb")},
        {"op", quote(op)},
        {"port", number(static_cast<double>(port))},
        {"addr", quote(r9HexString(addr, 1u))},
        {"cmd", quote(r9HexString(regCmd, 1u))},
        {"value", number(static_cast<double>(res.value))},
        {"value_hex", quote(r9HexString(res.value))},
        {"formatted_value", quote(res.formattedValue)},
        {"block_bytes", bytesToHexArrayJson(res.blockBytes)},
        {"status_text", quote(res.statusText)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)}
    });
}

int handlePchSmb(const std::vector<std::string> &args,
                 std::ostream &out,
                 const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--hex"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--bus", "--protocol", "--addr", "--cmd", "--count", "--value", "--data", "--io-base"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply")) {
            return emitUsageError(out, cmd, "--capture cannot be combined with --apply");
        }
        return runOfflineCaptureSubcommand(cmd, "pchsmb", opts.getString("--capture"), {"s02b-pch-smbus"}, out);
    }

    const std::string op = opts.getString("--op", "read");
    if (op != "read" && op != "write" && op != "scan") {
        return emitUsageError(out, cmd, "Invalid --op for pchsmb (expected read|write|scan): " + op);
    }
    if (op == "write" && r9RequireApplyFlag(opts, "r9-board-eng pchsmb write", err) != 0) {
        return emitUsageError(out, cmd, err);
    }

    const bool hasExplicitIoBase = opts.hasValue("--io-base");
    PchSmbBusKind busKind = hasExplicitIoBase ? PchSmbBusKind::Pch : PchSmbBusKind::Auto;
    if (opts.hasValue("--bus")) {
        if (!parsePchSmbBus(opts.getString("--bus"), busKind)) {
            return emitUsageError(
                out, cmd,
                "Invalid --bus for pchsmb (expected auto|amd|amd-fch-smb|pch|i2c-dev): " +
                opts.getString("--bus"));
        }
    }
    if (busKind == PchSmbBusKind::I2cDev && hasExplicitIoBase) {
        return emitUsageError(out, cmd, "--io-base cannot be combined with --bus i2c-dev");
    }

    std::uint64_t ioBase = core::R8MbSmbConfig::DefaultIoBase;
    if (!opts.getHex64("--io-base", ioBase, err, 0xFFFFu, false, core::R8MbSmbConfig::DefaultIoBase)) {
        return emitUsageError(out, cmd, err);
    }
    if (hasExplicitIoBase && (ioBase == 0u || ioBase > 0xFF00u)) {
        return emitUsageError(out, cmd, "Invalid --io-base: out of valid 16-bit I/O window");
    }

    core::R84PchSmbusProtocol proto = core::R84PchSmbusProtocol::Byte;
    std::uint64_t addr = 0u, regCmd = 0u, count = 8u, value = 0u;
    std::vector<std::uint8_t> blockBytes;
    if (op != "scan") {
        const std::string protoStr = opts.getString("--protocol", "byte");
        if (!parsePchSmbusProtocol(protoStr, proto)) {
            return emitUsageError(out, cmd, "Invalid --protocol for pchsmb: " + protoStr);
        }
        if (!opts.getHex64("--addr", addr, err, 0xFFu, true)) return emitUsageError(out, cmd, err);
        if (!opts.getHex64("--cmd", regCmd, err, 0xFFu, false, 0u)) return emitUsageError(out, cmd, err);
        if (!opts.getUInt64("--count", count, err, 32u, false, 8u)) return emitUsageError(out, cmd, err);
        const bool needVal = (op == "write" &&
                              (proto == core::R84PchSmbusProtocol::Byte ||
                               proto == core::R84PchSmbusProtocol::Word ||
                               proto == core::R84PchSmbusProtocol::ProcessCall));
        if (!opts.getHex64("--value", value, err, 0xFFFFu, needVal, 0u)) return emitUsageError(out, cmd, err);
        if (opts.hasValue("--data") && !parseHexByteList(opts.getString("--data"), 32u, blockBytes, err)) {
            return emitUsageError(out, cmd, err);
        }
    }

    core::R9LiveTransportConfig cfg;
    cfg.mbSmbConfig.ioBase = static_cast<std::uint16_t>(ioBase);
    if (hasExplicitIoBase && (busKind == PchSmbBusKind::Amd || busKind == PchSmbBusKind::AmdFchSmb)) {
        cfg.amdFchSmbConfig.ioBase = static_cast<std::uint16_t>(ioBase);
        cfg.enableAmdFchSmb = true;
    }

    R9CliLazyHardware hw(factory, cfg);
    core::R9LiveTransportBundle bundle;
    std::unique_ptr<LivePchSmbusAdapter> adapter;
    std::string resolvedBus = "pch";
    std::uint16_t resolvedIoBase = static_cast<std::uint16_t>(ioBase);
    bool resolvedUseMmio = false;
    std::uint64_t resolvedMmioBase = 0u;

    if (busKind == PchSmbBusKind::I2cDev) {
        bundle.clock.reset(new core::R8SystemClock());
        hw.attachOsDevicesOnly(bundle);
        resolvedBus = "i2c-dev";
        resolvedIoBase = 0u;
        if (!bundle.i2cDev) {
            return emitOpError(out, cmd, -EOPNOTSUPP,
                               "Linux /dev/i2c-N transport is unavailable on this platform", {
                                   {"subcommand", quote("pchsmb")},
                                   {"op", quote(op)},
                                   {"bus", quote(resolvedBus)},
                                   {"offline", boolean(false)},
                                   {"hardware_accessed", boolean(false)}
                               });
        }
        adapter.reset(new LivePchSmbusAdapter(*bundle.i2cDev, nullptr, 0u));
    } else {
        const int acqRc = hw.acquire(bundle, &err);
        if (acqRc != 0) return emitOpError(out, cmd, acqRc, err);

        const bool useAmdFch =
            (busKind == PchSmbBusKind::Amd || busKind == PchSmbBusKind::AmdFchSmb) ||
            (busKind == PchSmbBusKind::Auto && isAmdHostPlatform(bundle));

        if (useAmdFch) {
            resolvedBus = "amd-fch-smb";
            int fchErr = 0;
            if (!bundle.amdFchSmb && !core::ensureAmdFchSmb(bundle, &fchErr)) {
                return emitOpError(out, cmd, (fchErr != 0) ? fchErr : -ENODEV,
                                   "AMD FCH SMBus controller not detected", {
                                       {"subcommand", quote("pchsmb")},
                                       {"op", quote(op)},
                                       {"bus", quote(resolvedBus)},
                                       {"offline", boolean(false)},
                                       {"hardware_accessed", boolean(true)}
                                   });
            }
            resolvedIoBase = bundle.amdFchSmbConcrete
                                 ? bundle.amdFchSmbConcrete->config().ioBase
                                 : core::R8AmdFchSmbConfig::DefaultIoBase;
            adapter.reset(new LivePchSmbusAdapter(
                *bundle.amdFchSmb, bundle.amdFchSmbConcrete.get(), resolvedIoBase));
        } else {
            resolvedBus = "pch";
            if (!hasExplicitIoBase) {
                (void)core::ensureMbSmb(bundle);
            }
            if (!hasExplicitIoBase && bundle.mbSmbConcrete) {
                if (bundle.mbSmbConcrete->config().accessMode == core::R8MbSmbAccessMode::Mmio) {
                    resolvedIoBase = 0u;
                    resolvedUseMmio = true;
                    resolvedMmioBase = bundle.mbSmbConcrete->config().mmioBase;
                } else {
                    resolvedIoBase = bundle.mbSmbConcrete->config().ioBase;
                }
            } else {
                resolvedIoBase = static_cast<std::uint16_t>(ioBase);
            }
            adapter.reset(new LivePchSmbusAdapter(
                *bundle.lowLevel, *bundle.mbSmbConcrete, resolvedIoBase));
        }
    }

    core::R84PchSmbusController ctrl(*adapter);
    for (std::size_t i = 0; i < blockBytes.size(); ++i) {
        (void)ctrl.setBlockByte(static_cast<int>(i), blockBytes[i]);
    }

    if (op == "scan") {
        std::vector<std::uint8_t> addrs;
        const int rc = ctrl.populateValidAddresses(addrs);
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        Fields scanFields = {
            {"subcommand", quote("pchsmb")},
            {"op", quote("scan")},
            {"bus", quote(resolvedBus)},
            {"io_base", quote(r9HexString(resolvedIoBase, 2u))},
            {"addresses", bytesToHexArrayJson(addrs)},
            {"count", number(static_cast<double>(addrs.size()))},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)}
        };
        if (resolvedUseMmio) {
            scanFields.push_back(std::make_pair("mmio_base", quote(r9HexString(resolvedMmioBase, 8u))));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", scanFields);
    }

    const core::R84PchSmbusTransferResult res =
        (op == "read")
            ? ctrl.readTransfer(proto, static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(regCmd),
                                static_cast<int>(count), static_cast<std::uint16_t>(value),
                                opts.hasFlag("--hex"))
            : ctrl.writeTransfer(proto, static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(regCmd),
                                 static_cast<int>(count), static_cast<std::uint16_t>(value));
    if (res.error != 0) {
        Fields errFields = {
            {"subcommand", quote("pchsmb")},
            {"op", quote(op)},
            {"bus", quote(resolvedBus)},
            {"io_base", quote(r9HexString(resolvedIoBase, 2u))},
            {"executed_ops", stringsToJsonArray(res.executedOps)},
            {"status_text", quote(res.statusText)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)}
        };
        if (resolvedUseMmio) {
            errFields.push_back(std::make_pair("mmio_base", quote(r9HexString(resolvedMmioBase, 8u))));
        }
        return emitOpError(out, cmd, res.error, res.statusText, errFields);
    }
    Fields okFields = {
        {"subcommand", quote("pchsmb")},
        {"op", quote(op)},
        {"bus", quote(resolvedBus)},
        {"io_base", quote(r9HexString(resolvedIoBase, 2u))},
        {"addr", quote(r9HexString(addr, 1u))},
        {"cmd", quote(r9HexString(regCmd, 1u))},
        {"value", number(static_cast<double>(res.value))},
        {"value_hex", quote(r9HexString(res.value))},
        {"formatted_value", quote(res.formattedValue)},
        {"block_bytes", bytesToHexArrayJson(res.blockBytes)},
        {"executed_ops", stringsToJsonArray(res.executedOps)},
        {"status_text", quote(res.statusText)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)}
    };
    if (resolvedUseMmio) {
        okFields.push_back(std::make_pair("mmio_base", quote(r9HexString(resolvedMmioBase, 8u))));
    }
    return r9EmitEnvelope(out, cmd, 0, 0, "", okFields);
}

int handleNctSio(const std::vector<std::string> &args,
                 std::ostream &out,
                 const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--nvl", "--ec-present", "--koop", "--asus",
        "--amd-quirk", "--no-amd-quirk", "--skip-gate"
    };
    const std::vector<std::string> keys = {
        "--capture", "--op", "--ldn", "--bank", "--reg", "--offset", "--addr", "--proto", "--value"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasFlag("--amd-quirk") && opts.hasFlag("--no-amd-quirk")) {
        return emitUsageError(out, cmd, "Conflicting options: --amd-quirk and --no-amd-quirk");
    }
    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply")) {
            return emitUsageError(out, cmd, "--capture cannot be combined with --apply");
        }
        return runOfflineCaptureSubcommand(cmd, "nct-sio", opts.getString("--capture"), {"s02b-nct-sio"}, out);
    }

    const std::string op = opts.getString("--op", "poll");
    if (op == "smb-table") {
        const auto &tbl = core::R84NctSioController::smbCommandTable();
        std::vector<std::string> items;
        items.reserve(tbl.size());
        for (std::size_t i = 0; i < tbl.size(); ++i) {
            items.push_back(object({
                {"offset", quote(r9HexString(tbl[i].offset, 1u))},
                {"name", quote(tbl[i].name)}
            }));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("nct-sio")},
            {"op", quote("smb-table")},
            {"count", number(static_cast<double>(tbl.size()))},
            {"commands", array(items)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    const bool isWrite = (op == "cfg-write" || op == "hwm-write" ||
                          op == "smb-cfg-write" || op == "smb-write");
    const bool isKnown = isWrite || op == "gate" || op == "poll" ||
                         op == "cfg-read" || op == "hwm-read" ||
                         op == "smb-cfg-read" || op == "smb-read" || op == "smb-scan";
    if (!isKnown) {
        return emitUsageError(out, cmd, "Invalid --op for nct-sio: " + op);
    }
    if (isWrite && r9RequireApplyFlag(opts, "r9-board-eng nct-sio " + op, err) != 0) {
        return emitUsageError(out, cmd, err);
    }

    std::uint64_t ldn = 0x0Bu, bank = 0u, reg = 0u, offset = 0u, addr = 0u, value = 0u;
    core::R84SioSmbProtocol smbProto = core::R84SioSmbProtocol::Byte;
    if (op == "cfg-read" || op == "cfg-write") {
        if (!opts.getHex64("--ldn", ldn, err, 0xFFu, true)) return emitUsageError(out, cmd, err);
        if (!opts.getHex64("--reg", reg, err, 0xFFu, true)) return emitUsageError(out, cmd, err);
        if (op == "cfg-write" && !opts.getHex64("--value", value, err, 0xFFu, true)) {
            return emitUsageError(out, cmd, err);
        }
    } else if (op == "hwm-read" || op == "hwm-write") {
        if (!opts.getUInt64("--bank", bank, err, 7u, true)) return emitUsageError(out, cmd, err);
        if (!opts.getHex64("--reg", reg, err, 0xFFu, true)) return emitUsageError(out, cmd, err);
        if (op == "hwm-write" && !opts.getHex64("--value", value, err, 0xFFu, true)) {
            return emitUsageError(out, cmd, err);
        }
    } else if (op == "smb-cfg-read" || op == "smb-cfg-write") {
        if (!opts.getHex64("--offset", offset, err, 0x3Fu, true)) return emitUsageError(out, cmd, err);
        if (op == "smb-cfg-write" && !opts.getHex64("--value", value, err, 0xFFu, true)) {
            return emitUsageError(out, cmd, err);
        }
    } else if (op == "smb-read" || op == "smb-write") {
        const std::string pStr = opts.getString("--proto", "byte");
        if (!parseSioSmbProtocol(pStr, smbProto)) {
            return emitUsageError(out, cmd, "Invalid --proto for nct-sio: " + pStr);
        }
        if (!opts.getHex64("--addr", addr, err, 0xFFu, true)) return emitUsageError(out, cmd, err);
        if (!opts.getHex64("--reg", reg, err, 0xFFu, true)) return emitUsageError(out, cmd, err);
        if (op == "smb-write" && !opts.getHex64("--value", value, err, 0xFFFFu, true)) {
            return emitUsageError(out, cmd, err);
        }
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, cmd, acqRc, err);

    const bool amdQuirkAuto = detectAmdSioQuirk(*bundle.lowLevel);
    const bool amdQuirk = opts.hasFlag("--no-amd-quirk")
                              ? false
                              : (opts.hasFlag("--amd-quirk") ? true : amdQuirkAuto);
    core::R84SioLowLevelTransport sio(*bundle.lowLevel);
    const int initRc = sio.initialize(amdQuirk);
    if (initRc != 0) return emitOpError(out, cmd, initRc, "SIO initialization failed");

    core::R84NctSioController ctrl(sio, bundle.ec.get());
    if (op == "gate") {
        std::string gateMsg;
        const int rc = ctrl.checkEntryGate(&gateMsg);
        if (rc != 0) return emitOpError(out, cmd, rc, gateMsg);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("nct-sio")},
            {"op", quote("gate")},
            {"supported", boolean(true)},
            {"amd_quirk", boolean(amdQuirk)},
            {"amd_quirk_auto_detected", boolean(amdQuirkAuto)},
            {"hwm_base", quote(r9HexString(sio.hwmBase(), 2u))},
            {"smb_base", quote(r9HexString(sio.smbBase(), 2u))},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "poll") {
        if (!opts.hasFlag("--skip-gate")) {
            std::string gateMsg;
            const int gateRc = ctrl.checkEntryGate(&gateMsg);
            if (gateRc != 0) return emitOpError(out, cmd, gateRc, gateMsg);
        }
        const core::R84NctSioSnapshot snap = ctrl.pollTelemetry(
            opts.hasFlag("--nvl"), opts.hasFlag("--ec-present"),
            opts.hasFlag("--koop"), opts.hasFlag("--asus"));
        if (snap.error != 0) return emitOpError(out, cmd, snap.error, r9ErrnoMessage(snap.error));
        std::vector<std::string> volts;
        volts.reserve(snap.voltages.size());
        for (std::size_t i = 0; i < snap.voltages.size(); ++i) {
            const core::R84SioVoltageReading &v = snap.voltages[i];
            volts.push_back(object({
                {"name", quote(v.name)},
                {"reg", quote(r9HexString(v.bank4Reg, 1u))},
                {"raw", number(static_cast<double>(v.raw))},
                {"mv", number(static_cast<double>(v.mv))},
                {"nvl_only", boolean(v.nvlOnly)}
            }));
        }
        std::vector<std::string> temps;
        temps.reserve(snap.temps.size());
        for (std::size_t i = 0; i < snap.temps.size(); ++i) {
            const core::R84SioTempReading &t = snap.temps[i];
            temps.push_back(object({
                {"name", quote(t.name)},
                {"reg", quote(r9HexString(t.bank4Reg, 1u))},
                {"temp_c", number(static_cast<double>(t.tempC))}
            }));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("nct-sio")},
            {"op", quote("poll")},
            {"amd_quirk", boolean(amdQuirk)},
            {"amd_quirk_auto_detected", boolean(amdQuirkAuto)},
            {"smb_base", quote(snap.smbBaseHex)},
            {"voltages", array(volts)},
            {"temps", array(temps)},
            {"has_ec_cpu_temp", boolean(snap.hasEcCpuTemp)},
            {"ec_cpu_temp_c", number(static_cast<double>(snap.ecCpuTempC))},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "cfg-read") {
        std::uint8_t outByte = 0u;
        const int rc = ctrl.readConfig(static_cast<std::uint8_t>(ldn), static_cast<std::uint8_t>(reg), outByte);
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("nct-sio")}, {"op", quote(op)},
            {"amd_quirk", boolean(amdQuirk)},
            {"amd_quirk_auto_detected", boolean(amdQuirkAuto)},
            {"ldn", quote(r9HexString(ldn, 1u))}, {"reg", quote(r9HexString(reg, 1u))},
            {"value", number(static_cast<double>(outByte))},
            {"value_hex", quote(r9HexString(outByte, 1u))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "cfg-write") {
        const int rc = ctrl.writeConfig(static_cast<std::uint8_t>(ldn), static_cast<std::uint8_t>(reg),
                                        static_cast<std::uint8_t>(value));
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("nct-sio")}, {"op", quote(op)},
            {"amd_quirk", boolean(amdQuirk)},
            {"amd_quirk_auto_detected", boolean(amdQuirkAuto)},
            {"ldn", quote(r9HexString(ldn, 1u))}, {"reg", quote(r9HexString(reg, 1u))},
            {"value_hex", quote(r9HexString(value, 1u))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "hwm-read") {
        std::uint8_t outByte = 0u;
        const int rc = ctrl.readHwm(static_cast<std::uint8_t>(bank), static_cast<std::uint8_t>(reg), outByte);
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("nct-sio")}, {"op", quote(op)},
            {"amd_quirk", boolean(amdQuirk)},
            {"amd_quirk_auto_detected", boolean(amdQuirkAuto)},
            {"bank", number(static_cast<double>(bank))}, {"reg", quote(r9HexString(reg, 1u))},
            {"value", number(static_cast<double>(outByte))},
            {"value_hex", quote(r9HexString(outByte, 1u))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "hwm-write") {
        const int rc = ctrl.writeHwm(static_cast<std::uint8_t>(bank), static_cast<std::uint8_t>(reg),
                                     static_cast<std::uint8_t>(value));
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("nct-sio")}, {"op", quote(op)},
            {"amd_quirk", boolean(amdQuirk)},
            {"amd_quirk_auto_detected", boolean(amdQuirkAuto)},
            {"bank", number(static_cast<double>(bank))}, {"reg", quote(r9HexString(reg, 1u))},
            {"value_hex", quote(r9HexString(value, 1u))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "smb-cfg-read") {
        std::uint8_t outByte = 0u;
        const int rc = ctrl.readSmbCfg(static_cast<std::uint8_t>(offset), outByte);
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("nct-sio")}, {"op", quote(op)},
            {"amd_quirk", boolean(amdQuirk)},
            {"amd_quirk_auto_detected", boolean(amdQuirkAuto)},
            {"offset", quote(r9HexString(offset, 1u))},
            {"value", number(static_cast<double>(outByte))},
            {"value_hex", quote(r9HexString(outByte, 1u))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "smb-cfg-write") {
        const int rc = ctrl.writeSmbCfg(static_cast<std::uint8_t>(offset), static_cast<std::uint8_t>(value));
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("nct-sio")}, {"op", quote(op)},
            {"amd_quirk", boolean(amdQuirk)},
            {"amd_quirk_auto_detected", boolean(amdQuirkAuto)},
            {"offset", quote(r9HexString(offset, 1u))},
            {"value_hex", quote(r9HexString(value, 1u))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "smb-read") {
        std::uint32_t outVal = 0u;
        std::string msg;
        const int rc = ctrl.readSmb(smbProto, static_cast<std::uint8_t>(addr),
                                    static_cast<std::uint8_t>(reg), outVal, &msg);
        if (rc != 0) return emitOpError(out, cmd, rc, msg);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("nct-sio")}, {"op", quote(op)},
            {"amd_quirk", boolean(amdQuirk)},
            {"amd_quirk_auto_detected", boolean(amdQuirkAuto)},
            {"addr", quote(r9HexString(addr, 1u))}, {"reg", quote(r9HexString(reg, 1u))},
            {"value", number(static_cast<double>(outVal))},
            {"value_hex", quote(r9HexString(outVal))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "smb-write") {
        std::string msg;
        const int rc = ctrl.writeSmb(smbProto, static_cast<std::uint8_t>(addr),
                                     static_cast<std::uint8_t>(reg),
                                     static_cast<std::uint16_t>(value), &msg);
        if (rc != 0) return emitOpError(out, cmd, rc, msg);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("nct-sio")}, {"op", quote(op)},
            {"amd_quirk", boolean(amdQuirk)},
            {"amd_quirk_auto_detected", boolean(amdQuirkAuto)},
            {"addr", quote(r9HexString(addr, 1u))}, {"reg", quote(r9HexString(reg, 1u))},
            {"value_hex", quote(r9HexString(value))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    std::vector<std::uint8_t> addrs;
    const int rc = ctrl.populateValidSmbAddresses(addrs);
    if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote("nct-sio")}, {"op", quote("smb-scan")},
        {"amd_quirk", boolean(amdQuirk)},
        {"amd_quirk_auto_detected", boolean(amdQuirkAuto)},
        {"addresses", bytesToHexArrayJson(addrs)},
        {"count", number(static_cast<double>(addrs.size()))},
        {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
    });
}

int handlePeci(const std::vector<std::string> &args,
               std::ostream &out,
               const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--addr", "--cmd", "--wr-len", "--rd-len", "--wr-data",
        "--cc", "--fcs", "--host-id", "--group", "--is-write", "--start-msr", "--end-msr"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply")) {
            return emitUsageError(out, cmd, "--capture cannot be combined with --apply");
        }
        return runOfflineCaptureSubcommand(cmd, "peci", opts.getString("--capture"), {"s02b-peci"}, out);
    }

    const std::string op = opts.getString("--op", "get-dib");
    if (op == "decode") {
        std::uint64_t cc = 0x40u, fcs = 0x80u, hostId = 0x00u;
        if (!opts.getHex64("--cc", cc, err, 0xFFu, false, 0x40u)) return emitUsageError(out, cmd, err);
        if (!opts.getHex64("--fcs", fcs, err, 0xFFu, false, 0x80u)) return emitUsageError(out, cmd, err);
        if (!opts.getHex64("--host-id", hostId, err, 0xFFu, false, 0x00u)) return emitUsageError(out, cmd, err);
        const core::R84PeciFcsDecoded dec = core::R84PeciController::decodeFcsStatus(static_cast<std::uint8_t>(fcs));
        const std::uint8_t encHost = core::R84SioPeciTransport::encodeHostIdByte(static_cast<std::uint8_t>(hostId));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("peci")},
            {"op", quote("decode")},
            {"completion_code", quote(r9HexString(cc, 1u))},
            {"completion_text", quote(core::R84PeciController::decodeCompletionCode(static_cast<std::uint8_t>(cc)))},
            {"fcs_raw", quote(r9HexString(dec.raw, 1u))},
            {"fcs_host_err", boolean(dec.hostFcsErr)},
            {"fcs_client_err", boolean(dec.clientFcsErr)},
            {"fcs_busy", boolean(dec.busy)},
            {"fcs_done", boolean(dec.done)},
            {"fcs_summary", quote(dec.summary)},
            {"encoded_host_id", quote(r9HexString(encHost, 1u))},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }
    if (op == "preset") {
        core::R84PeciPresetGroup grp = core::R84PeciPresetGroup::PkgConfig;
        const std::string gStr = opts.getString("--group", "pkg-config");
        if (!parsePeciPresetGroup(gStr, grp)) {
            return emitUsageError(out, cmd, "Invalid --group for peci preset: " + gStr);
        }
        bool isWr = false;
        if (!opts.getBool("--is-write", isWr, err, false, false)) return emitUsageError(out, cmd, err);
        const core::R84PeciPresetParams p = core::R84PeciController::presetParams(grp, isWr);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("peci")},
            {"op", quote("preset")},
            {"group", quote(gStr)},
            {"is_write", boolean(isWr)},
            {"cmd", quote(r9HexString(p.cmd, 1u))},
            {"wr_len", number(static_cast<double>(p.wrLen))},
            {"rd_len", number(static_cast<double>(p.rdLen))},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    const bool isWrite = (op == "init" || op == "write");
    const bool isKnown = isWrite || op == "get-dib" || op == "get-temp" ||
                         op == "read" || op == "fcs" || op == "scan-msrs";
    if (!isKnown) return emitUsageError(out, cmd, "Invalid --op for peci: " + op);
    if (isWrite && r9RequireApplyFlag(opts, "r9-board-eng peci " + op, err) != 0) {
        return emitUsageError(out, cmd, err);
    }

    std::uint64_t addr = core::R84SioPeciTransport::kDefaultClientAddr;
    std::uint64_t peciCmd = 0xA1u, rdLen = 5u, startMsr = 0u, endMsr = 0u;
    int explicitWrLen = -1;
    std::vector<std::uint8_t> wrData;
    if (!opts.getHex64("--addr", addr, err, 0xFFu, false, core::R84SioPeciTransport::kDefaultClientAddr)) {
        return emitUsageError(out, cmd, err);
    }
    if (op == "read" || op == "write") {
        if (!opts.getHex64("--cmd", peciCmd, err, 0xFFu, true)) return emitUsageError(out, cmd, err);
        const std::uint64_t defaultRdLen = (op == "write") ? 1u : 5u;
        if (!opts.getUInt64("--rd-len", rdLen, err, core::R84SioPeciTransport::kMaxRdLen, false, defaultRdLen)) {
            return emitUsageError(out, cmd, err);
        }
        if (opts.hasValue("--wr-len")) {
            std::uint64_t parsedWrLen = 0u;
            if (!opts.getUInt64("--wr-len", parsedWrLen, err, core::R84SioPeciTransport::kMaxWrLen, true)) {
                return emitUsageError(out, cmd, err);
            }
            explicitWrLen = static_cast<int>(parsedWrLen);
        }
        if (opts.hasValue("--wr-data") && !parseHexByteList(opts.getString("--wr-data"), 12u, wrData, err)) {
            return emitUsageError(out, cmd, err);
        }
    } else if (op == "scan-msrs") {
        if (!opts.getHex64("--start-msr", startMsr, err, 0xFFFFu, true)) return emitUsageError(out, cmd, err);
        if (!opts.getHex64("--end-msr", endMsr, err, 0xFFFFu, true)) return emitUsageError(out, cmd, err);
        if (startMsr > endMsr) return emitUsageError(out, cmd, "--start-msr must be <= --end-msr");
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, cmd, acqRc, err);

    std::string cpuVendor;
    const int intelRc = core::r9RequireIntelLiveHost(bundle, &cpuVendor);
    if (intelRc != 0) {
        return emitOpError(
            out, cmd, intelRc,
            "Intel-only command refused on non-Intel host (" +
                (cpuVendor.empty() ? std::string("unknown") : cpuVendor) + ")",
            {
                {"subcommand", quote("peci")},
                {"op", quote(op)},
                {"cpu_vendor", quote(cpuVendor)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
    }

    core::R84SioLowLevelTransport sio(*bundle.lowLevel);
    const int sioRc = sio.initialize();
    if (sioRc != 0) return emitOpError(out, cmd, sioRc, "SIO initialization failed");
    core::R84SioPeciTransport peciTx(sio, bundle.ec.get(), *bundle.clock);
    core::R84PeciController ctrl(peciTx);

    if (op == "init") {
        const int rc = ctrl.initialize();
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("peci")}, {"op", quote("init")},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "fcs") {
        std::uint8_t rawFcs = 0u;
        const int rc = peciTx.readFcsStatus(rawFcs);
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        const core::R84PeciFcsDecoded dec = core::R84PeciController::decodeFcsStatus(rawFcs);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("peci")}, {"op", quote("fcs")},
            {"fcs_raw", quote(r9HexString(dec.raw, 1u))},
            {"fcs_summary", quote(dec.summary)},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "get-temp") {
        int tempC = 0;
        unsigned shots = 0u;
        const int rc = ctrl.getTempC(static_cast<std::uint8_t>(addr), tempC, &shots);
        if (rc != 0) {
            std::uint8_t fcsRaw = 0u;
            (void)peciTx.readFcsStatus(fcsRaw);
            const std::string detail =
                (rc == -ETIMEDOUT) ? "PECI GetTemp timed out waiting for manual command completion"
                : (rc == -ENODEV) ? "PECI GetTemp failed: no valid PECI temperature response"
                                  : ("PECI GetTemp failed: " + r9ErrnoMessage(rc));
            return emitOpError(out, cmd, rc, detail, {
                {"subcommand", quote("peci")},
                {"op", quote("get-temp")},
                {"addr", quote(r9HexString(addr, 1u))},
                {"fcs_status", quote(r9HexString(fcsRaw, 1u))},
                {"shots_executed", number(static_cast<double>(shots))},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("peci")}, {"op", quote("get-temp")},
            {"addr", quote(r9HexString(addr, 1u))},
            {"temp_c", number(static_cast<double>(tempC))},
            {"shots_executed", number(static_cast<double>(shots))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "scan-msrs") {
        std::vector<std::uint16_t> hits;
        const int rc = ctrl.scanSupportedMsrs(static_cast<std::uint8_t>(addr),
                                              static_cast<std::uint16_t>(startMsr),
                                              static_cast<std::uint16_t>(endMsr), hits);
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        std::vector<std::string> items;
        items.reserve(hits.size());
        for (std::size_t i = 0; i < hits.size(); ++i) items.push_back(quote(r9HexString(hits[i], 2u)));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("peci")}, {"op", quote("scan-msrs")},
            {"supported_msrs", array(items)},
            {"count", number(static_cast<double>(hits.size()))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }

    const core::R84PeciReply r =
        (op == "get-dib") ? ctrl.getDib(static_cast<std::uint8_t>(addr))
        : (op == "read") ? ctrl.customRead(static_cast<std::uint8_t>(addr),
                                           static_cast<std::uint8_t>(peciCmd),
                                           wrData, static_cast<std::uint8_t>(rdLen),
                                           explicitWrLen)
                         : ctrl.customWrite(static_cast<std::uint8_t>(addr),
                                            static_cast<std::uint8_t>(peciCmd), wrData,
                                            explicitWrLen, static_cast<std::uint8_t>(rdLen));
    const char *ccText = core::R84PeciController::decodeCompletionCode(r.completionCode);
    if (r.error != 0) {
        std::string errMsg;
        if (r.error == -ETIMEDOUT && r.shotsExecuted == 0u) {
            errMsg = "PECI command timed out waiting for SIO manual command completion";
        } else if (core::R84PeciController::hasFcsError(r.fcsStatus)) {
            errMsg = "PECI command failed: FCS error (" + r9HexString(r.fcsStatus, 1u) +
                     "), CC=" + r9HexString(r.completionCode, 1u) + " (" + ccText + ")";
        } else {
            errMsg = "PECI command failed: CC=" + r9HexString(r.completionCode, 1u) +
                     " (" + ccText + ")";
        }
        return emitOpError(out, cmd, r.error, errMsg, {
            {"subcommand", quote("peci")}, {"op", quote(op)},
            {"addr", quote(r9HexString(addr, 1u))},
            {"completion_code", quote(r9HexString(r.completionCode, 1u))},
            {"completion_text", quote(ccText)},
            {"eax", quote(r9HexString(r.eax, 4u))},
            {"edx", quote(r9HexString(r.edx, 4u))},
            {"fcs_status", quote(r9HexString(r.fcsStatus, 1u))},
            {"shots_executed", number(static_cast<double>(r.shotsExecuted))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    Fields okFields = {
        {"subcommand", quote("peci")}, {"op", quote(op)},
        {"addr", quote(r9HexString(addr, 1u))},
        {"completion_code", quote(r9HexString(r.completionCode, 1u))},
        {"completion_text", quote(ccText)},
        {"eax", quote(r9HexString(r.eax, 4u))},
        {"edx", quote(r9HexString(r.edx, 4u))},
        {"fcs_status", quote(r9HexString(r.fcsStatus, 1u))},
        {"shots_executed", number(static_cast<double>(r.shotsExecuted))},
        {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
    };
    if (op == "get-dib") {
        const std::uint8_t dibDomains = static_cast<std::uint8_t>(r.eax & 0xFFu);
        const std::uint8_t dibRevision = static_cast<std::uint8_t>((r.eax >> 8u) & 0xFFu);
        okFields.push_back(std::make_pair("dib_domains", number(static_cast<double>(dibDomains))));
        okFields.push_back(std::make_pair("dib_revision", quote(r9HexString(dibRevision, 1u))));
    }
    return r9EmitEnvelope(out, cmd, 0, 0, "", okFields);
}

int handleSbRmi(const std::vector<std::string> &args,
                std::ostream &out,
                const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--addr", "--reg", "--value", "--cmd", "--data", "--mask", "--status"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply")) {
            return emitUsageError(out, cmd, "--capture cannot be combined with --apply");
        }
        return runOfflineCaptureSubcommand(cmd, "sbrmi", opts.getString("--capture"), {"s02b-sbrmi"}, out);
    }

    const std::string op = opts.getString("--op", "read");
    if (op == "decode") {
        std::uint64_t st = 0u;
        if (!opts.getHex64("--status", st, err, 0xFFu, true)) return emitUsageError(out, cmd, err);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("sbrmi")}, {"op", quote("decode")},
            {"status_code", quote(r9HexString(st, 1u))},
            {"status_text", quote(core::R84SbRmiController::decodeStatusCode(static_cast<std::uint8_t>(st)))},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }
    if (op == "presets") {
        const auto &pc = core::R84SbRmiController::processCallPresets();
        const auto &mb = core::R84SbRmiController::mailboxPresets();
        std::vector<std::string> pcArr, mbArr;
        for (std::size_t i = 0; i < pc.size(); ++i) {
            pcArr.push_back(object({
                {"name", quote(pc[i].name)}, {"cmd", quote(r9HexString(pc[i].cmd, 1u))},
                {"wr_len", number(static_cast<double>(pc[i].wrLen))},
                {"rd_len", number(static_cast<double>(pc[i].rdLen))},
                {"op", quote(r9HexString(pc[i].op, 1u))}
            }));
        }
        for (std::size_t i = 0; i < mb.size(); ++i) {
            mbArr.push_back(object({
                {"name", quote(mb[i].name)}, {"cmd", quote(r9HexString(mb[i].cmd, 1u))}
            }));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("sbrmi")}, {"op", quote("presets")},
            {"process_call_presets", array(pcArr)},
            {"mailbox_presets", array(mbArr)},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }

    const bool isWrite = (op == "init" || op == "toggle-tsi" || op == "write" ||
                          op == "mailbox" || op == "process-call");
    const bool isKnown = isWrite || op == "read" || op == "scan-addrs";
    if (!isKnown) return emitUsageError(out, cmd, "Invalid --op for sbrmi: " + op);
    if (isWrite && r9RequireApplyFlag(opts, "r9-board-eng sbrmi " + op, err) != 0) {
        return emitUsageError(out, cmd, err);
    }

    std::uint64_t addr = core::R84SbRmiController::kDefaultAddr;
    std::uint64_t reg = 0u, val = 0u, mbCmd = 0u, mask = 0u;
    std::vector<std::uint8_t> dataBytes;
    if (!opts.getHex64("--addr", addr, err, 0xFFu, false, core::R84SbRmiController::kDefaultAddr)) {
        return emitUsageError(out, cmd, err);
    }
    if (op == "read" || op == "write") {
        if (!opts.getHex64("--reg", reg, err, 0xFFu, true)) return emitUsageError(out, cmd, err);
        if (op == "write" && !opts.getHex64("--value", val, err, 0xFFu, true)) {
            return emitUsageError(out, cmd, err);
        }
    } else if (op == "toggle-tsi") {
        if (!opts.getUInt64("--mask", mask, err, 3u, true)) return emitUsageError(out, cmd, err);
    } else if (op == "mailbox" || op == "process-call") {
        if (!opts.getHex64("--cmd", mbCmd, err, 0xFFu, true)) return emitUsageError(out, cmd, err);
        if (opts.hasValue("--data") && !parseHexByteList(opts.getString("--data"), 32u, dataBytes, err)) {
            return emitUsageError(out, cmd, err);
        }
        if (op == "mailbox" && dataBytes.size() > 4u) {
            return emitUsageError(out, cmd, "SB-RMI mailbox accepts at most 4 data bytes");
        }
        if (op == "process-call" && dataBytes.empty()) {
            return emitUsageError(out, cmd, "SB-RMI process-call requires non-empty --data");
        }
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, cmd, acqRc, err);

    std::string cpuVendor;
    const int amdRc = core::r9RequireAmdLiveHost(bundle, &cpuVendor);
    if (amdRc != 0) {
        return emitOpError(
            out, cmd, amdRc,
            "AMD-only command refused on non-AMD host (" +
                (cpuVendor.empty() ? std::string("unknown") : cpuVendor) + ")",
            {
                {"subcommand", quote("sbrmi")},
                {"op", quote(op)},
                {"cpu_vendor", quote(cpuVendor)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
    }

    core::R84SioLowLevelTransport sio(*bundle.lowLevel);
    int rc = sio.initialize();
    if (rc != 0) return emitOpError(out, cmd, rc, "SIO initialization failed");
    core::R84SioSbRmiTransport tx(*bundle.lowLevel, sio);
    rc = tx.initialize();
    if (rc != 0) return emitOpError(out, cmd, rc, "SB-RMI initialization failed");
    core::R84SbRmiController ctrl(tx, bundle.ec.get());

    if (op == "init") {
        rc = ctrl.initialize();
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("sbrmi")}, {"op", quote("init")},
            {"smb_base", quote(r9HexString(tx.smbBase(), 2u))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "toggle-tsi") {
        rc = ctrl.toggleTsiAgents(static_cast<std::uint8_t>(mask));
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("sbrmi")}, {"op", quote("toggle-tsi")},
            {"mask", number(static_cast<double>(mask))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "read") {
        std::uint8_t outByte = 0u;
        rc = ctrl.readByte(static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(reg), outByte);
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("sbrmi")}, {"op", quote("read")},
            {"addr", quote(r9HexString(addr, 1u))}, {"reg", quote(r9HexString(reg, 1u))},
            {"value", number(static_cast<double>(outByte))},
            {"value_hex", quote(r9HexString(outByte, 1u))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "write") {
        rc = ctrl.writeByte(static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(reg),
                            static_cast<std::uint8_t>(val));
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("sbrmi")}, {"op", quote("write")},
            {"addr", quote(r9HexString(addr, 1u))}, {"reg", quote(r9HexString(reg, 1u))},
            {"value_hex", quote(r9HexString(val, 1u))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "scan-addrs") {
        std::vector<std::uint8_t> addrs;
        rc = ctrl.populateValidAddresses(addrs);
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("sbrmi")}, {"op", quote("scan-addrs")},
            {"addresses", bytesToHexArrayJson(addrs)},
            {"count", number(static_cast<double>(addrs.size()))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }

    core::R84SbRmiReply rep;
    if (op == "mailbox") {
        std::array<std::uint8_t, 4> in4 = {{0u, 0u, 0u, 0u}};
        for (std::size_t i = 0; i < dataBytes.size() && i < 4u; ++i) in4[i] = dataBytes[i];
        rep = ctrl.sendMailbox(static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(mbCmd), in4);
    } else {
        rep = ctrl.sendProcessCall(static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(mbCmd), dataBytes);
    }
    if (rep.error != 0) {
        return emitOpError(out, cmd, rep.error, rep.statusText, {
            {"subcommand", quote("sbrmi")}, {"op", quote(op)},
            {"status_code", quote(r9HexString(rep.statusCode, 1u))},
            {"status_text", quote(rep.statusText)},
            {"attempts", number(static_cast<double>(rep.attempts))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote("sbrmi")}, {"op", quote(op)},
        {"addr", quote(r9HexString(addr, 1u))},
        {"cmd", quote(r9HexString(mbCmd, 1u))},
        {"status_code", quote(r9HexString(rep.statusCode, 1u))},
        {"status_text", quote(rep.statusText)},
        {"attempts", number(static_cast<double>(rep.attempts))},
        {"payload", bytesToHexArrayJson(rep.payload)},
        {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
    });
}

int handleClkGen(const std::vector<std::string> &args,
                 std::ostream &out,
                 const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--adl", "--immediate"};
    const std::vector<std::string> keys = {"--capture", "--op", "--n", "--div", "--div-code"};
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply")) {
            return emitUsageError(out, cmd, "--capture cannot be combined with --apply");
        }
        return runOfflineCaptureSubcommand(cmd, "clkgen", opts.getString("--capture"), {"s02b-clkgen"}, out);
    }

    const std::string op = opts.getString("--op", "read");
    const bool isAdl = opts.hasFlag("--adl");
    if (op == "calc") {
        if (isAdl) {
            double div = 100.0;
            if (!opts.getDouble("--div", div, err, 1e-6, 255.999999, true)) {
                return emitUsageError(out, cmd, err);
            }
            std::array<std::uint8_t, 8> payload = {{0, 0, 0, 0, 0, 0, 0, 0}};
            const int rc = core::R84ClkGenController::encodeAdlDivPayload(div, payload);
            if (rc != 0) return emitOpError(out, cmd, rc, "Invalid ADL ClockGen divider");
            const double dec = core::R84ClkGenController::decodeAdlDivPayload(payload);
            return r9EmitEnvelope(out, cmd, 0, 0, "", {
                {"subcommand", quote("clkgen")}, {"op", quote("calc")},
                {"is_adl", boolean(true)},
                {"div", number(dec)},
                {"bclk_mhz", number(10000.0 / dec)},
                {"payload", bytesToHexArrayJson(payload.data(), payload.size())},
                {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
            });
        }
        std::uint64_t n = 1000u;
        if (!opts.getUInt64("--n", n, err, 4095u, false, 1000u)) return emitUsageError(out, cmd, err);
        std::uint8_t divCode = 9u;
        if (opts.hasValue("--div-code")) {
            std::uint64_t c = 0u;
            if (!opts.getUInt64("--div-code", c, err, 15u, true)) return emitUsageError(out, cmd, err);
            divCode = static_cast<std::uint8_t>(c);
        } else if (opts.hasValue("--div")) {
            double d = 10.0;
            if (!opts.getDouble("--div", d, err, 1.0, 18.0, true)) return emitUsageError(out, cmd, err);
            divCode = core::R84ClkGenController::divCalBack(static_cast<int>(std::floor(d + 0.5)));
        }
        const int divVal = core::R84ClkGenController::divCal(divCode);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("clkgen")}, {"op", quote("calc")},
            {"is_adl", boolean(false)},
            {"n", number(static_cast<double>(n))},
            {"div_code", number(static_cast<double>(divCode))},
            {"div", number(static_cast<double>(divVal))},
            {"bclk_mhz", number(static_cast<double>(n) / static_cast<double>(divVal))},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }

    if (op != "read" && op != "apply-n" && op != "apply-div") {
        return emitUsageError(out, cmd, "Invalid --op for clkgen: " + op);
    }
    const bool isWrite = (op == "apply-n" || op == "apply-div");
    if (isWrite && r9RequireApplyFlag(opts, "r9-board-eng clkgen " + op, err) != 0) {
        return emitUsageError(out, cmd, err);
    }

    std::uint64_t nVal = 0u;
    double divVal = 0.0;
    if (op == "apply-n" && !opts.getUInt64("--n", nVal, err, 4095u, true)) {
        return emitUsageError(out, cmd, err);
    }
    if (op == "apply-div" && !opts.getDouble("--div", divVal, err, 1e-6, 255.999999, true)) {
        return emitUsageError(out, cmd, err);
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, cmd, acqRc, err);

    core::R84ClkGenController ctrl(*bundle.ec, isAdl);
    if (op == "read") {
        const core::R84ClkGenState st = ctrl.readState();
        if (st.error != 0) return emitOpError(out, cmd, st.error, st.detail);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("clkgen")}, {"op", quote("read")},
            {"is_adl", boolean(st.isAdlMode)},
            {"n", number(st.nValue)},
            {"div", number(st.divValue)},
            {"raw_div_code", number(static_cast<double>(st.rawDivCode))},
            {"bclk_mhz", number(st.bclkMhz)},
            {"raw_adl_bytes", bytesToHexArrayJson(st.rawAdlBytes.data(), st.rawAdlBytes.size())},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "apply-n") {
        bool wasNoOp = false;
        const int rc = ctrl.applyN(static_cast<std::uint16_t>(nVal), opts.hasFlag("--immediate"), &wasNoOp);
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("clkgen")}, {"op", quote("apply-n")},
            {"is_adl", boolean(isAdl)},
            {"n", number(static_cast<double>(nVal))},
            {"immediate", boolean(opts.hasFlag("--immediate"))},
            {"was_noop", boolean(wasNoOp)},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    const int rc = ctrl.applyDiv(divVal, opts.hasFlag("--immediate"));
    if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote("clkgen")}, {"op", quote("apply-div")},
        {"is_adl", boolean(isAdl)},
        {"div", number(divVal)},
        {"immediate", boolean(opts.hasFlag("--immediate"))},
        {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
    });
}

int handleFivr(const std::vector<std::string> &args,
               std::ostream &out,
               const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--reset-reg"};
    const std::vector<std::string> keys = {"--capture", "--op", "--domain", "--mv", "--raw"};
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply")) {
            return emitUsageError(out, cmd, "--capture cannot be combined with --apply");
        }
        return runOfflineCaptureSubcommand(cmd, "fivr", opts.getString("--capture"), {"s02b-fivr-vtargets"}, out);
    }

    const std::string op = opts.getString("--op", "refresh");
    if (op == "spec") {
        const auto &doms = core::R84FivrVTargetsController::domainNames();
        const auto &adcs = core::R84FivrVTargetsController::adcChannelSpecs();
        std::vector<std::string> domArr, adcArr;
        for (std::size_t i = 0; i < doms.size(); ++i) domArr.push_back(quote(doms[i]));
        for (std::size_t i = 0; i < adcs.size(); ++i) {
            adcArr.push_back(object({
                {"label", quote(adcs[i].label)}, {"rail", quote(adcs[i].rail)},
                {"hi_reg", quote(r9HexString(adcs[i].hiReg, 1u))},
                {"lo_reg", quote(r9HexString(adcs[i].loReg, 1u))}
            }));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("fivr")}, {"op", quote("spec")},
            {"mv_per_lsb", number(core::R84FivrVTargetsController::kMvPerLsb)},
            {"domains", array(domArr)}, {"adc_channels", array(adcArr)},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }
    if (op == "encode") {
        double mv = 0.0;
        if (!opts.getDouble("--mv", mv, err, 0.0, 5000.0, true)) return emitUsageError(out, cmd, err);
        const std::uint16_t word = core::R84FivrVTargetsController::encodeVoltageWord(mv);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("fivr")}, {"op", quote("encode")},
            {"input_mv", number(mv)},
            {"encoded_word", quote(r9HexString(word, 2u))},
            {"decoded_mv", number(core::R84FivrVTargetsController::decodeVoltageWord(word))},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }
    if (op == "decode") {
        std::uint64_t raw = 0u;
        if (!opts.getHex64("--raw", raw, err, 0xFFFFu, true)) return emitUsageError(out, cmd, err);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("fivr")}, {"op", quote("decode")},
            {"raw_word", quote(r9HexString(raw, 2u))},
            {"mv", number(core::R84FivrVTargetsController::decodeVoltageWord(static_cast<std::uint16_t>(raw)))},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }

    if (op != "refresh" && op != "apply") {
        return emitUsageError(out, cmd, "Invalid --op for fivr: " + op);
    }
    core::R84FivrDomain domain = core::R84FivrDomain::Core;
    double targetMv = 0.0;
    if (op == "apply") {
        if (r9RequireApplyFlag(opts, "r9-board-eng fivr apply", err) != 0) {
            return emitUsageError(out, cmd, err);
        }
        const std::string domStr = opts.getString("--domain");
        if (domStr.empty() || !parseFivrDomain(domStr, domain)) {
            return emitUsageError(out, cmd, "Invalid or missing --domain (sa1n2|vccu1n2|ht31|ring|core|0..4)");
        }
        if (!opts.getDouble("--mv", targetMv, err, 0.0, 5000.0, true)) return emitUsageError(out, cmd, err);
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, cmd, acqRc, err);

    std::string cpuVendor;
    const int intelRc = core::r9RequireIntelLiveHost(bundle, &cpuVendor);
    if (intelRc != 0) {
        return emitOpError(
            out, cmd, intelRc,
            "Intel-only command refused on non-Intel host (" +
                (cpuVendor.empty() ? std::string("unknown") : cpuVendor) + ")",
            {
                {"subcommand", quote("fivr")},
                {"op", quote(op)},
                {"cpu_vendor", quote(cpuVendor)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
    }

    core::R84FivrVTargetsController ctrl(*bundle.ec);
    if (op == "apply") {
        const int rc = ctrl.applyDomainTarget(domain, targetMv, opts.hasFlag("--reset-reg"));
        if (rc != 0) {
            const std::string detail =
                (rc == -ENODEV)
                    ? "FIVR VTargets EC hardware not populated (all 13 Bank-3 ADC channels read 0xFFFF)"
                    : r9ErrnoMessage(rc);
            return emitOpError(out, cmd, rc, detail);
        }
        const std::uint16_t word = core::R84FivrVTargetsController::encodeVoltageWord(targetMv);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("fivr")}, {"op", quote("apply")},
            {"domain", quote(core::R84FivrVTargetsController::domainNames()[static_cast<std::size_t>(domain)])},
            {"target_mv", number(targetMv)},
            {"encoded_word", quote(r9HexString(word, 2u))},
            {"reset_register", boolean(opts.hasFlag("--reset-reg"))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }

    const core::R84FivrSnapshot snap = ctrl.refresh();
    if (snap.error != 0) {
        const std::string detail =
            (snap.error == -ENODEV)
                ? "FIVR VTargets EC hardware not populated (all 13 Bank-3 ADC channels read 0xFFFF)"
                : r9ErrnoMessage(snap.error);
        return emitOpError(out, cmd, snap.error, detail);
    }
    const auto &doms = core::R84FivrVTargetsController::domainNames();
    const auto &adcs = core::R84FivrVTargetsController::adcChannelSpecs();
    std::vector<std::string> domArr, adcArr;
    for (std::size_t i = 0; i < 5u; ++i) {
        domArr.push_back(object({
            {"name", quote(doms[i])},
            {"normal_mv", number(snap.domainNormalMv[i])},
            {"reset_mv", number(snap.domainResetMv[i])}
        }));
    }
    for (std::size_t i = 0; i < 13u; ++i) {
        adcArr.push_back(object({
            {"rail", quote(adcs[i].rail)},
            {"mv", number(snap.adcMv[i])}
        }));
    }
    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote("fivr")}, {"op", quote("refresh")},
        {"domains", array(domArr)}, {"adc", array(adcArr)},
        {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
    });
}

int handleEzValues(const std::vector<std::string> &args, std::ostream &out) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--dword", "--start", "--end", "--width", "--value"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCaptureSubcommand(cmd, "ezvalues", opts.getString("--capture"), {"s02b-ezvalues"}, out);
    }

    const std::string op = opts.getString("--op", "extract");
    if (op != "extract" && op != "insert") {
        return emitUsageError(out, cmd, "Invalid --op for ezvalues (expected extract|insert): " + op);
    }
    std::uint64_t dword = 0u, start = 0u, endOrW = 0u, insertVal = 0u;
    if (!opts.getHex64("--dword", dword, err, 0xFFFFFFFFu, true)) return emitUsageError(out, cmd, err);
    if (!opts.getUInt64("--start", start, err, 31u, true)) return emitUsageError(out, cmd, err);
    const bool hasEnd = opts.hasValue("--end");
    const bool hasWidth = opts.hasValue("--width");
    if (hasEnd == hasWidth) {
        return emitUsageError(out, cmd, "Specify exactly one of --end or --width");
    }
    if (hasWidth) {
        if (!opts.getUInt64("--width", endOrW, err, 32u, true)) return emitUsageError(out, cmd, err);
    } else {
        if (!opts.getUInt64("--end", endOrW, err, 31u, true)) return emitUsageError(out, cmd, err);
    }

    if (op == "extract") {
        std::uint32_t outVal = 0u;
        const int rc = core::R84EzValues::extractBitfield(
            static_cast<std::uint32_t>(dword), static_cast<unsigned>(start),
            static_cast<unsigned>(endOrW), hasWidth, outVal);
        if (rc != 0) return emitUsageError(out, cmd, "Invalid bitfield range");
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("ezvalues")}, {"op", quote("extract")},
            {"dword", quote(r9HexString(dword, 4u))},
            {"start", number(static_cast<double>(start))},
            {"end_or_width", number(static_cast<double>(endOrW))},
            {"use_width", boolean(hasWidth)},
            {"value", number(static_cast<double>(outVal))},
            {"value_hex", quote(r9HexString(outVal))},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }

    if (!opts.getHex64("--value", insertVal, err, 0xFFFFFFFFu, true)) return emitUsageError(out, cmd, err);
    std::uint32_t outDword = 0u;
    const int rc = core::R84EzValues::insertBitfield(
        static_cast<std::uint32_t>(dword), static_cast<std::uint32_t>(insertVal),
        static_cast<unsigned>(start), static_cast<unsigned>(endOrW), hasWidth, outDword);
    if (rc != 0) return emitUsageError(out, cmd, "Invalid bitfield range");
    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote("ezvalues")}, {"op", quote("insert")},
        {"orig_dword", quote(r9HexString(dword, 4u))},
        {"insert_value", quote(r9HexString(insertVal))},
        {"result_dword", number(static_cast<double>(outDword))},
        {"result_hex", quote(r9HexString(outDword, 4u))},
        {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
    });
}

int handleBiosCap(const std::vector<std::string> &args, std::ostream &out) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json"};
    const std::vector<std::string> keys = {"--capture", "--header", "--bios", "--output"};
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCaptureSubcommand(cmd, "bios-cap", opts.getString("--capture"), {"s02b-bios-cap"}, out);
    }

    const std::string headerPath = opts.getString("--header");
    const std::string biosPath = opts.getString("--bios");
    const std::string outputPath = opts.getString("--output");
    if (headerPath.empty() || biosPath.empty() || outputPath.empty()) {
        return emitUsageError(out, cmd, "bios-cap requires --header FILE, --bios FILE, and --output FILE");
    }
    if (outputPath == headerPath || outputPath == biosPath) {
        return emitUsageError(out, cmd, "--output must not overwrite an input file");
    }

    std::vector<std::uint8_t> hdrBytes, biosBytes;
    int rc = r9ReadCaptureFileBytes(headerPath, hdrBytes, err, kR9MaxCaptureFileBytes);
    if (rc != 0) return emitOpError(out, cmd, rc, err);
    rc = r9ReadCaptureFileBytes(biosPath, biosBytes, err, kMaxBiosRomBytes);
    if (rc != 0) return emitOpError(out, cmd, rc, err);

    core::R84BiosCapBuilder builder;
    builder.selectFilePath(biosPath);
    std::size_t written = 0u;
    rc = builder.convertFilesToCap(headerPath, outputPath, &written);
    if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));

    std::vector<std::uint8_t> combined;
    (void)core::R84BiosCapBuilder::buildCapBuffer(hdrBytes, biosBytes, combined);
    const std::string sha = core::R84SlipstreamEcEngine::computeSha256Hex(combined.data(), combined.size());
    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote("bios-cap")},
        {"header_bytes", number(static_cast<double>(hdrBytes.size()))},
        {"bios_bytes", number(static_cast<double>(biosBytes.size()))},
        {"written_bytes", number(static_cast<double>(written))},
        {"output", quote(outputPath)},
        {"sha256", quote(sha)},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)}
    });
}

int handleLegacyVrm(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--mode", "--op", "--motherboard", "--page", "--index", "--value",
        "--addr", "--io-base", "--vrm-type", "--raw-v", "--raw-i", "--raw-t",
        "--raw-vin", "--raw-iin", "--raw-pout", "--raw-pin", "--vout-mode"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply")) {
            return emitUsageError(out, cmd, "--capture cannot be combined with --apply");
        }
        return runOfflineCaptureSubcommand(
            cmd, "legacy-vrm", opts.getString("--capture"),
            {"s02b-rawvrm-sa", "s02b-vrmread-sa", "s02b-ir3520-pch", "s02b-zenith-soc-vrm"}, out);
    }

    const std::string mode = opts.getString("--mode", "ir3520-pch");
    const std::string op = opts.getString("--op", "read");

    if (mode == "compute") {
        const std::string vType = opts.getString("--vrm-type", "1405");
        core::R84VrmTelemetry t;
        if (vType == "1405") {
            std::uint64_t rv = 0u, ri = 0u, rt = 0u, rvin = 0u, riin = 0u;
            if (!opts.getUInt64("--raw-v", rv, err, 255u, true) ||
                !opts.getUInt64("--raw-i", ri, err, 255u, true) ||
                !opts.getUInt64("--raw-t", rt, err, 255u, false, 0u) ||
                !opts.getUInt64("--raw-vin", rvin, err, 255u, false, 0u) ||
                !opts.getUInt64("--raw-iin", riin, err, 255u, false, 0u)) {
                return emitUsageError(out, cmd, err);
            }
            t = core::R84VrmReadSaController::computeVrm1405Telemetry(
                static_cast<std::uint8_t>(rv), static_cast<std::uint8_t>(ri),
                static_cast<std::uint8_t>(rt), static_cast<std::uint8_t>(rvin),
                static_cast<std::uint8_t>(riin));
        } else if (vType == "6926") {
            std::uint64_t rv = 0u, rt = 0u, rvin = 0u, riin = 0u, rpout = 0u, rpin = 0u;
            std::int64_t ri = 0;
            if (!opts.getUInt64("--raw-v", rv, err, 65535u, true) ||
                !opts.getInt64("--raw-i", ri, err, -32768, 32767, true) ||
                !opts.getUInt64("--raw-pout", rpout, err, 65535u, false, 0u) ||
                !opts.getUInt64("--raw-t", rt, err, 65535u, false, 0u) ||
                !opts.getUInt64("--raw-vin", rvin, err, 65535u, false, 0u) ||
                !opts.getUInt64("--raw-iin", riin, err, 65535u, false, 0u) ||
                !opts.getUInt64("--raw-pin", rpin, err, 65535u, false, 0u)) {
                return emitUsageError(out, cmd, err);
            }
            t = core::R84VrmReadSaController::computeVrm6926Telemetry(
                static_cast<std::uint16_t>(rv), static_cast<std::int16_t>(ri),
                static_cast<std::uint16_t>(rpout), static_cast<std::uint16_t>(rt),
                static_cast<std::uint16_t>(rvin), static_cast<std::uint16_t>(riin),
                static_cast<std::uint16_t>(rpin));
        } else if (vType == "132") {
            std::uint64_t rv = 0u, ri = 0u, rt = 0u, rvin = 0u, riin = 0u, rpout = 0u, rpin = 0u;
            if (!opts.getUInt64("--raw-v", rv, err, 65535u, true) ||
                !opts.getUInt64("--raw-i", ri, err, 65535u, true) ||
                !opts.getUInt64("--raw-pout", rpout, err, 65535u, false, 0u) ||
                !opts.getUInt64("--raw-t", rt, err, 65535u, false, 0u) ||
                !opts.getUInt64("--raw-vin", rvin, err, 65535u, false, 0u) ||
                !opts.getUInt64("--raw-iin", riin, err, 65535u, false, 0u) ||
                !opts.getUInt64("--raw-pin", rpin, err, 65535u, false, 0u)) {
                return emitUsageError(out, cmd, err);
            }
            t = core::R84VrmReadSaController::computeVrm132Telemetry(
                static_cast<std::uint16_t>(rv), static_cast<std::uint16_t>(ri),
                static_cast<std::uint16_t>(rpout), static_cast<std::uint16_t>(rt),
                static_cast<std::uint16_t>(rvin), static_cast<std::uint16_t>(riin),
                static_cast<std::uint16_t>(rpin));
        } else {
            return emitUsageError(out, cmd, "Invalid --vrm-type (expected 1405|6926|132): " + vType);
        }
        Fields fields = {
            {"subcommand", quote("legacy-vrm")}, {"mode", quote("compute")},
            {"vrm_type", quote(vType)},
            {"vout_mv", number(t.voutMv)}, {"iout_a", number(t.ioutA)},
            {"pout_w", number(t.poutW)}, {"temp_c", number(t.tempC)},
            {"vin_mv", number(t.vinMv)}, {"iin_a", number(t.iinA)},
            {"pin_w", number(t.pinW)},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        };
        if (opts.hasValue("--vout-mode")) {
            std::uint64_t vm = 0u;
            if (!opts.getHex64("--vout-mode", vm, err, 0xFFu, true)) return emitUsageError(out, cmd, err);
            fields.push_back(std::make_pair(
                "vrm6926_step_mv",
                number(core::R84RawVrmSaController::decodeVrm6926VoutStepMv(static_cast<std::uint8_t>(vm)))));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", fields);
    }

    if (mode != "ir3520-pch" && mode != "rawvrm-sa" && mode != "vrmread-sa" && mode != "zenith-soc") {
        return emitUsageError(out, cmd, "Invalid --mode for legacy-vrm: " + mode);
    }
    if (op != "read" && op != "write" && op != "gate") {
        return emitUsageError(out, cmd, "Invalid --op for legacy-vrm: " + op);
    }

    if (mode == "rawvrm-sa" && op == "gate") {
        const std::string mobo = opts.getString("--motherboard");
        if (mobo.empty()) return emitUsageError(out, cmd, "--motherboard required for rawvrm-sa gate");
        const bool ok = core::R84RawVrmSaController::checkBoardGate(mobo);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("legacy-vrm")}, {"mode", quote("rawvrm-sa")}, {"op", quote("gate")},
            {"motherboard", quote(mobo)}, {"supported", boolean(ok)},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }

    // IR3520 PCH (vrm1405b) is strictly read-only (zero write methods, -EPERM even with --apply).
    if (mode == "ir3520-pch" && op == "write") {
        return emitOpError(out, cmd, -EPERM, "IR3520 PCH (vrm1405b) is strictly read-only", {
            {"subcommand", quote("legacy-vrm")}, {"mode", quote(mode)}, {"op", quote(op)},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(false)}
        });
    }
    if (mode == "vrmread-sa" && op == "write") {
        return emitUsageError(out, cmd, "vrmread-sa is read-only telemetry");
    }
    if (op == "write" && r9RequireApplyFlag(opts, "r9-board-eng legacy-vrm write", err) != 0) {
        return emitUsageError(out, cmd, err);
    }

    const bool hasExplicitIoBase = opts.hasValue("--io-base");
    std::uint64_t ioBase = core::R8MbSmbConfig::DefaultIoBase;
    std::uint64_t addr = core::R84ZenithSocVrmController::kEcSmbusAddr;
    std::uint64_t page = 0u, index = 0u, val = 0u;
    if (!opts.getHex64("--io-base", ioBase, err, 0xFFFFu, false, core::R8MbSmbConfig::DefaultIoBase)) {
        return emitUsageError(out, cmd, err);
    }
    if (!opts.getHex64("--addr", addr, err, 0xFFu, false, core::R84ZenithSocVrmController::kEcSmbusAddr)) {
        return emitUsageError(out, cmd, err);
    }
    if (!opts.getUInt64("--page", page, err, 15u, false, 0u)) return emitUsageError(out, cmd, err);
    if (op == "write") {
        if (!opts.getUInt64("--index", index, err, 83u, true)) return emitUsageError(out, cmd, err);
        if (!opts.getHex64("--value", val, err, 0xFFu, true)) return emitUsageError(out, cmd, err);
    }

    core::R9LiveTransportConfig cfg;
    cfg.mbSmbConfig.ioBase = static_cast<std::uint16_t>(ioBase);
    R9CliLazyHardware hw(factory, cfg);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, cmd, acqRc, err);

    if (mode == "ir3520-pch") {
        if (!hasExplicitIoBase) {
            (void)core::ensureMbSmb(bundle);
        }
        const std::uint16_t resolvedIoBase =
            (!hasExplicitIoBase && bundle.mbSmbConcrete)
                ? (bundle.mbSmbConcrete->config().accessMode == core::R8MbSmbAccessMode::Mmio
                       ? static_cast<std::uint16_t>(0u)
                       : bundle.mbSmbConcrete->config().ioBase)
                : static_cast<std::uint16_t>(ioBase);
        LivePchSmbusAdapter pchAdapter(*bundle.lowLevel, *bundle.mbSmbConcrete,
                                       resolvedIoBase);
        core::R84Ir3520PchController ctrl(pchAdapter, *bundle.clock);
        if (op == "gate") {
            std::string gateMsg;
            const int rc = ctrl.checkEntryGate(&gateMsg);
            if (rc != 0) return emitOpError(out, cmd, rc, gateMsg);
            return r9EmitEnvelope(out, cmd, 0, 0, "", {
                {"subcommand", quote("legacy-vrm")}, {"mode", quote(mode)}, {"op", quote("gate")},
                {"supported", boolean(true)},
                {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
            });
        }
        const core::R84LegacyVrmStatusSnapshot snap = ctrl.refresh();
        if (snap.error != 0) return emitOpError(out, cmd, snap.error, snap.detail);
        std::vector<std::string> items;
        items.reserve(snap.entries.size());
        for (std::size_t i = 0; i < snap.entries.size(); ++i) {
            items.push_back(object({
                {"name", quote(snap.entries[i].first)},
                {"value", number(static_cast<double>(snap.entries[i].second))}
            }));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("legacy-vrm")}, {"mode", quote(mode)}, {"op", quote("read")},
            {"count", number(static_cast<double>(snap.entries.size()))},
            {"entries", array(items)},
            {"detail", quote(snap.detail)},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }

    LiveEcSmbusAdapter ecAdapter(*bundle.ecSmbusConcrete);
    core::R84LegacyVrmType vrmType = core::R84LegacyVrmType::Vrm1405;
    const std::string vTypeStr = opts.getString("--vrm-type", "1405");
    if (vTypeStr == "6926") vrmType = core::R84LegacyVrmType::Vrm6926;
    else if (vTypeStr == "132") vrmType = core::R84LegacyVrmType::Vrm132;
    LiveLegacyVrmBackend vrmBackend(ecAdapter, static_cast<std::uint8_t>(addr), vrmType, 1, 84u);

    if (mode == "vrmread-sa") {
        core::R84VrmReadSaController ctrl(vrmBackend);
        core::R84VrmTelemetry t;
        const int rc = ctrl.pollTelemetry(t);
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("legacy-vrm")}, {"mode", quote(mode)}, {"op", quote("read")},
            {"vout_mv", number(t.voutMv)}, {"iout_a", number(t.ioutA)},
            {"pout_w", number(t.poutW)}, {"temp_c", number(t.tempC)},
            {"vin_mv", number(t.vinMv)}, {"iin_a", number(t.iinA)},
            {"pin_w", number(t.pinW)},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }

    if (mode == "rawvrm-sa") {
        const std::string mobo = opts.getString("--motherboard", "ROG MAXIMUS XII APEX");
        core::R84RawVrmSaController ctrl(vrmBackend);
        if (op == "write") {
            const int rc = ctrl.writeEntry(mobo, static_cast<std::size_t>(index),
                                           static_cast<std::uint32_t>(val));
            if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
            return r9EmitEnvelope(out, cmd, 0, 0, "", {
                {"subcommand", quote("legacy-vrm")}, {"mode", quote(mode)}, {"op", quote("write")},
                {"index", number(static_cast<double>(index))},
                {"value", number(static_cast<double>(val))},
                {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
            });
        }
        const core::R84LegacyVrmStatusSnapshot snap = ctrl.refresh(mobo, static_cast<std::uint8_t>(page));
        if (snap.error != 0) return emitOpError(out, cmd, snap.error, snap.detail);
        std::vector<std::string> items;
        items.reserve(snap.entries.size());
        for (std::size_t i = 0; i < snap.entries.size(); ++i) {
            items.push_back(object({
                {"name", quote(snap.entries[i].first)},
                {"value", number(static_cast<double>(snap.entries[i].second))}
            }));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("legacy-vrm")}, {"mode", quote(mode)}, {"op", quote("read")},
            {"page", number(static_cast<double>(page))},
            {"count", number(static_cast<double>(snap.entries.size()))},
            {"entries", array(items)},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }

    core::R84ZenithSocVrmController ctrl(vrmBackend);
    if (op == "write") {
        const int rc = ctrl.writeEntry(static_cast<std::size_t>(index), static_cast<std::uint32_t>(val));
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("legacy-vrm")}, {"mode", quote(mode)}, {"op", quote("write")},
            {"addr", quote(r9HexString(addr, 1u))},
            {"index", number(static_cast<double>(index))},
            {"value", number(static_cast<double>(val))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    const core::R84LegacyVrmStatusSnapshot snap = ctrl.refresh();
    if (snap.error != 0) return emitOpError(out, cmd, snap.error, snap.detail);
    std::vector<std::string> items;
    items.reserve(snap.entries.size());
    for (std::size_t i = 0; i < snap.entries.size(); ++i) {
        items.push_back(object({
            {"name", quote(snap.entries[i].first)},
            {"value", number(static_cast<double>(snap.entries[i].second))}
        }));
    }
    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote("legacy-vrm")}, {"mode", quote(mode)}, {"op", quote("read")},
        {"addr", quote(r9HexString(addr, 1u))},
        {"count", number(static_cast<double>(snap.entries.size()))},
        {"entries", array(items)},
        {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
    });
}

int handleMps2971(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--no-clamp"};
    const std::vector<std::string> keys = {"--capture", "--op", "--checkvrm", "--addr", "--level", "--mv"};
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply")) {
            return emitUsageError(out, cmd, "--capture cannot be combined with --apply");
        }
        return runOfflineCaptureSubcommand(cmd, "mps2971", opts.getString("--capture"), {"s02b-mps2971"}, out);
    }

    const std::string op = opts.getString("--op", "lut");
    std::int64_t checkVrm = core::R84Mps2971Controller::kRequiredCheckVrmCode;
    if (!opts.getInt64("--checkvrm", checkVrm, err, 0, 16, false,
                       core::R84Mps2971Controller::kRequiredCheckVrmCode)) {
        return emitUsageError(out, cmd, err);
    }
    if (op == "lut") {
        const auto &lut = core::R84Mps2971Controller::loadlineLut();
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("mps2971")}, {"op", quote("lut")},
            {"required_checkvrm", number(static_cast<double>(core::R84Mps2971Controller::kRequiredCheckVrmCode))},
            {"lut", bytesToHexArrayJson(lut.data(), lut.size())},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }
    if (op == "gate") {
        const bool supported = (checkVrm == core::R84Mps2971Controller::kRequiredCheckVrmCode);
        if (!supported) return emitOpError(out, cmd, -ENOTSUP, "VRM not supported!");
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("mps2971")}, {"op", quote("gate")},
            {"checkvrm", number(static_cast<double>(checkVrm))},
            {"supported", boolean(true)},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }

    if (op != "set-loadline" && op != "set-vcore" && op != "disable-ocp" && op != "disable-otp") {
        return emitUsageError(out, cmd, "Invalid --op for mps2971: " + op);
    }
    if (r9RequireApplyFlag(opts, "r9-board-eng mps2971 " + op, err) != 0) {
        return emitUsageError(out, cmd, err);
    }

    std::uint64_t addr = core::R84Mps2971Controller::kDefaultAddr;
    std::int64_t level = 4, mv = 1200;
    if (!opts.getHex64("--addr", addr, err, 0xFFu, false, core::R84Mps2971Controller::kDefaultAddr)) {
        return emitUsageError(out, cmd, err);
    }
    if (op == "set-loadline" && !opts.getInt64("--level", level, err, -100, 100, true)) {
        return emitUsageError(out, cmd, err);
    }
    if (op == "set-vcore" && !opts.getInt64("--mv", mv, err, -10000, 10000, true)) {
        return emitUsageError(out, cmd, err);
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, cmd, acqRc, err);

    LiveEcSmbusAdapter adapter(*bundle.ecSmbusConcrete);
    core::R84Mps2971Controller ctrl(*bundle.ec, adapter, static_cast<int>(checkVrm),
                                    static_cast<std::uint8_t>(addr));
    const bool clamp = !opts.hasFlag("--no-clamp");
    int rc = 0;
    if (op == "set-loadline") rc = ctrl.setLoadline(static_cast<int>(level), clamp);
    else if (op == "set-vcore") rc = ctrl.setVcoreMv(static_cast<int>(mv), clamp);
    else if (op == "disable-ocp") rc = ctrl.disableOcp();
    else rc = ctrl.disableOtp();

    if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote("mps2971")}, {"op", quote(op)},
        {"addr", quote(r9HexString(addr, 1u))},
        {"checkvrm", number(static_cast<double>(checkVrm))},
        {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
    });
}

int handleUsbOsc(const std::vector<std::string> &args, std::ostream &out) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--rate", "--raw", "--file", "--compare",
        "--csv-mode", "--min-mv", "--max-mv", "--samples"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply")) {
            return emitUsageError(out, cmd, "--capture cannot be combined with --apply");
        }
        return runOfflineCaptureSubcommand(
            cmd, "usb-osc", opts.getString("--capture"),
            {"s02b-usb-osc", "s02b-filter-stub"}, out);
    }

    const std::string op = opts.getString("--op", "prescaler");
    if (op == "prescaler") {
        double rate = 1000.0;
        if (!opts.getDouble("--rate", rate, err, 0.0, 1e9, false, 1000.0)) return emitUsageError(out, cmd, err);
        const std::uint32_t presc = core::R84UsbOscController::prescalerForSampleRate(rate);
        const std::array<std::uint8_t, 7> pkt = core::R84UsbOscController::buildPrescalerPacket(rate);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("usb-osc")}, {"op", quote("prescaler")},
            {"usb_vid", quote(r9HexString(core::IR84UsbOscTransport::kUsbVid, 2u))},
            {"usb_pid", quote(r9HexString(core::IR84UsbOscTransport::kUsbPid, 2u))},
            {"rate", number(rate)},
            {"prescaler", number(static_cast<double>(presc))},
            {"packet", bytesToHexArrayJson(pkt.data(), pkt.size())},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }
    if (op == "adc-to-mv") {
        std::uint64_t raw = 0u;
        if (!opts.getUInt64("--raw", raw, err, 4095u, true)) return emitUsageError(out, cmd, err);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("usb-osc")}, {"op", quote("adc-to-mv")},
            {"raw_adc12", number(static_cast<double>(raw))},
            {"mv", number(core::R84UsbOscController::rawAdc12ToMv(static_cast<std::uint16_t>(raw)))},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }
    if (op == "filter-stub") {
        core::R84OscFilterStub stub;
        const auto notice = stub.onApplyClicked();
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("usb-osc")}, {"op", quote("filter-stub")},
            {"setup_ui_called", boolean(stub.setupUiCalled())},
            {"notice_title", quote(notice.title)},
            {"notice_message", quote(notice.message)},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }
    if (op == "parse-csv") {
        const std::string path = opts.getString("--file");
        if (path.empty()) return emitUsageError(out, cmd, "parse-csv requires --file FILE");
        std::string text;
        const int readRc = r9ReadCaptureFileText(path, text, err);
        if (readRc != 0) return emitOpError(out, cmd, readRc, err);
        const core::R84OscCsvTable table = core::R84UsbOscController::parseCsvDoubles(text);
        if (table.error != 0) return emitOpError(out, cmd, table.error, table.detail);
        const std::string csvMode = opts.getString("--csv-mode", "stats");
        if (csvMode == "playback") {
            std::string detail;
            const int vrc = core::R84UsbOscController::validatePlaybackCsv(table, &detail);
            if (vrc != 0) return emitOpError(out, cmd, vrc, detail);
        } else if (csvMode != "stats") {
            return emitUsageError(out, cmd, "Invalid --csv-mode (expected stats|playback): " + csvMode);
        }
        double minMv = 0.0, maxMv = 3300.0;
        if (!opts.getDouble("--min-mv", minMv, err, 0.0, 10000.0, false, 0.0) ||
            !opts.getDouble("--max-mv", maxMv, err, 0.0, 10000.0, false, 3300.0)) {
            return emitUsageError(out, cmd, err);
        }
        LiveUsbOscTransport dummyTx;
        core::R84UsbOscController ctrl(dummyTx);
        ctrl.setThresholds(minMv, maxMv);
        std::vector<int> ch0;
        ch0.reserve(table.rows.size());
        for (std::size_t i = 0; i < table.rows.size(); ++i) {
            ch0.push_back(static_cast<int>(std::floor(table.rows[i][0] + 0.5)));
        }
        ctrl.ingestSamples(ch0);
        const core::R84UsbOscStats &st = ctrl.stats();
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("usb-osc")}, {"op", quote("parse-csv")},
            {"rows", number(static_cast<double>(table.rows.size()))},
            {"columns", number(static_cast<double>(table.columnCount))},
            {"abs_lowest_mv", number(st.absLowestMv)},
            {"abs_highest_mv", number(st.absHighestMv)},
            {"below_hits", number(static_cast<double>(st.belowHitCount))},
            {"above_hits", number(static_cast<double>(st.aboveHitCount))},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }
    if (op == "compare-csv") {
        const std::string pathA = opts.getString("--file");
        const std::string pathB = opts.getString("--compare");
        if (pathA.empty() || pathB.empty()) {
            return emitUsageError(out, cmd, "compare-csv requires --file FILE_A --compare FILE_B");
        }
        std::string txtA, txtB;
        int rc = r9ReadCaptureFileText(pathA, txtA, err);
        if (rc != 0) return emitOpError(out, cmd, rc, err);
        rc = r9ReadCaptureFileText(pathB, txtB, err);
        if (rc != 0) return emitOpError(out, cmd, rc, err);
        const core::R84OscCsvTable tabA = core::R84UsbOscController::parseCsvDoubles(txtA);
        const core::R84OscCsvTable tabB = core::R84UsbOscController::parseCsvDoubles(txtB);
        std::string detail;
        rc = core::R84UsbOscController::validateCompareCsv(tabA, tabB, &detail);
        if (rc != 0) return emitOpError(out, cmd, rc, detail);
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("usb-osc")}, {"op", quote("compare-csv")},
            {"rows_a", number(static_cast<double>(tabA.rows.size()))},
            {"rows_b", number(static_cast<double>(tabB.rows.size()))},
            {"columns", number(static_cast<double>(tabA.columnCount))},
            {"compatible", boolean(true)},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }

    if (op != "probe" && op != "acquire" && op != "set-rate") {
        return emitUsageError(out, cmd, "Invalid --op for usb-osc: " + op);
    }
    if (op == "set-rate" && r9RequireApplyFlag(opts, "r9-board-eng usb-osc set-rate", err) != 0) {
        return emitUsageError(out, cmd, err);
    }

    double rate = 1000.0;
    std::uint64_t samples = 64u;
    if (op == "set-rate" && !opts.getDouble("--rate", rate, err, 0.1, 1e6, true)) {
        return emitUsageError(out, cmd, err);
    }
    if (op == "acquire" && !opts.getUInt64("--samples", samples, err, 65536u, false, 64u)) {
        return emitUsageError(out, cmd, err);
    }

    LiveUsbOscTransport oscTx;
    core::R84UsbOscController ctrl(oscTx);
    int port = 0xFF;
    std::string probeErr;
    const int rc = ctrl.probeAndOpen(&port, &probeErr);
    if (rc != 0) {
        return emitOpError(out, cmd, rc, probeErr, {
            {"subcommand", quote("usb-osc")}, {"op", quote(op)},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "probe") {
        (void)ctrl.close();
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("usb-osc")}, {"op", quote("probe")},
            {"port", number(static_cast<double>(port))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    if (op == "set-rate") {
        std::uint32_t presc = 0u;
        const int src = ctrl.setSampleRate(rate, &presc);
        (void)ctrl.close();
        if (src != 0) return emitOpError(out, cmd, src, r9ErrnoMessage(src));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("usb-osc")}, {"op", quote("set-rate")},
            {"port", number(static_cast<double>(port))},
            {"rate", number(rate)},
            {"prescaler", number(static_cast<double>(presc))},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    std::vector<int> mvSamples;
    const int arc = ctrl.acquireChannel1(static_cast<std::size_t>(samples), mvSamples);
    (void)ctrl.close();
    if (arc != 0) return emitOpError(out, cmd, arc, r9ErrnoMessage(arc));
    const core::R84UsbOscStats &st = ctrl.stats();
    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote("usb-osc")}, {"op", quote("acquire")},
        {"port", number(static_cast<double>(port))},
        {"samples_acquired", number(static_cast<double>(mvSamples.size()))},
        {"abs_lowest_mv", number(st.absLowestMv)},
        {"abs_highest_mv", number(st.absHighestMv)},
        {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
    });
}

int handleOscClamp(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--adc-fallback", "--amd", "--replay"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--motherboard", "--pci-vendor", "--pci-device",
        "--light-v", "--light-t", "--heavy-v", "--heavy-t",
        "--cold-margin", "--hot-margin", "--high-v-margin", "--low-v-margin", "--duration"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply")) {
            return emitUsageError(out, cmd, "--capture cannot be combined with --apply");
        }
        return runOfflineCaptureSubcommand(cmd, "osc-clamp", opts.getString("--capture"), {"s02b-osc-clamp"}, out);
    }

    const std::string op = opts.getString("--op", "compute");
    if (op == "gate") {
        const std::string mobo = opts.getString("--motherboard");
        if (mobo.empty()) return emitUsageError(out, cmd, "osc-clamp gate requires --motherboard NAME");
        const bool boardOk = core::R84OscClampController::checkBoardGate(mobo);
        Fields f = {
            {"subcommand", quote("osc-clamp")}, {"op", quote("gate")},
            {"motherboard", quote(mobo)}, {"board_supported", boolean(boardOk)},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        };
        if (opts.hasValue("--pci-vendor") || opts.hasValue("--pci-device")) {
            std::uint64_t vid = 0u, did = 0u;
            if (!opts.getHex64("--pci-vendor", vid, err, 0xFFFFu, true) ||
                !opts.getHex64("--pci-device", did, err, 0xFFFFu, true)) {
                return emitUsageError(out, cmd, err);
            }
            f.push_back(std::make_pair(
                "amd_smu_supported",
                boolean(core::R84OscClampController::isSupportedAmdSmuPciId(
                    static_cast<std::uint16_t>(vid), static_cast<std::uint16_t>(did)))));
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", f);
    }

    if (op != "compute" && op != "apply") {
        return emitUsageError(out, cmd, "Invalid --op for osc-clamp (expected gate|compute|apply): " + op);
    }
    if (op == "apply" && r9RequireApplyFlag(opts, "r9-board-eng osc-clamp apply", err) != 0) {
        return emitUsageError(out, cmd, err);
    }

    std::vector<double> lightV, lightT, heavyV, heavyT;
    if (!opts.hasValue("--light-v") || !opts.hasValue("--light-t") ||
        !opts.hasValue("--heavy-v") || !opts.hasValue("--heavy-t")) {
        return emitUsageError(out, cmd, "osc-clamp requires --light-v, --light-t, --heavy-v, and --heavy-t CSV lists");
    }
    if (!parseDoubleCsv(opts.getString("--light-v"), 4096u, lightV, err) ||
        !parseDoubleCsv(opts.getString("--light-t"), 4096u, lightT, err) ||
        !parseDoubleCsv(opts.getString("--heavy-v"), 4096u, heavyV, err) ||
        !parseDoubleCsv(opts.getString("--heavy-t"), 4096u, heavyT, err)) {
        return emitUsageError(out, cmd, err);
    }

    core::R84OscClampParams params;
    std::int64_t dur = 1;
    if (!opts.getDouble("--cold-margin", params.coldTempMarginC, err, -100.0, 100.0, false, 3.0) ||
        !opts.getDouble("--hot-margin", params.hotTempMarginC, err, -100.0, 100.0, false, 3.0) ||
        !opts.getDouble("--high-v-margin", params.highVoltMarginMv, err, -1000.0, 1000.0, false, 20.0) ||
        !opts.getDouble("--low-v-margin", params.lowVoltMarginMv, err, -1000.0, 1000.0, false, 20.0) ||
        !opts.getInt64("--duration", dur, err, 1, 10000, false, 1)) {
        return emitUsageError(out, cmd, err);
    }
    params.duration = static_cast<int>(dur);

    const bool adcFallback = opts.hasFlag("--adc-fallback");
    const bool isAmd = opts.hasFlag("--amd");
    const core::R84S02bMode clampMode = opts.hasFlag("--replay")
                                            ? core::R84S02bMode::FaithfulElfReplay
                                            : core::R84S02bMode::SafeHardwareWrite;
    const core::R84OscClampCurve curve = core::R84OscClampController::computeVtClampCurve(
        lightV, lightT, heavyV, heavyT, params, adcFallback, isAmd, clampMode);
    if (curve.error != 0) return emitOpError(out, cmd, curve.error, curve.detail);

    const std::uint8_t ecBase = isAmd ? core::R84OscClampController::kAmdBaseOffset
                                      : core::R84OscClampController::kIntelBaseOffset;
    Fields fields = {
        {"subcommand", quote("osc-clamp")}, {"op", quote(op)},
        {"is_amd", boolean(isAmd)},
        {"ec_bank", number(static_cast<double>(core::R84OscClampController::kEcBank))},
        {"ec_base_offset", quote(r9HexString(ecBase, 1u))},
        {"scaled_duration", number(static_cast<double>(
            core::R84OscClampController::scaledDuration(params.duration, !adcFallback, isAmd)))},
        {"ceil_high_vmax_mv", number(curve.ceilHighVmaxMv)},
        {"ceil_low_vmax_mv", number(curve.ceilLowVmaxMv)},
        {"ceil_cold_tc", number(curve.ceilColdTC)},
        {"ceil_hot_tc", number(curve.ceilHotTC)},
        {"floor_high_vmin_mv", number(curve.floorHighVminMv)},
        {"floor_low_vmin_mv", number(curve.floorLowVminMv)},
        {"floor_cold_tc", number(curve.floorColdTC)},
        {"floor_hot_tc", number(curve.floorHotTC)},
        {"ceil_high_be16", quote(r9HexString(core::R84OscClampController::encodeEcVoltageBe16(curve.ceilHighVmaxMv), 2u))},
        {"ceil_low_be16", quote(r9HexString(core::R84OscClampController::encodeEcVoltageBe16(curve.ceilLowVmaxMv), 2u))}
    };

    if (op == "compute") {
        fields.push_back(std::make_pair("offline", boolean(true)));
        fields.push_back(std::make_pair("hardware_accessed", boolean(false)));
        return r9EmitEnvelope(out, cmd, 0, 0, "", fields);
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, cmd, acqRc, err);

    std::vector<core::R84OscClampEcWrite> trace;
    const int rc = core::R84OscClampController::applyDynamicVClamp(*bundle.ec, curve, isAmd, &trace);
    if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
    std::vector<std::string> wrArr;
    wrArr.reserve(trace.size());
    for (std::size_t i = 0; i < trace.size(); ++i) {
        wrArr.push_back(object({
            {"bank", number(static_cast<double>(trace[i].bank))},
            {"offset", quote(r9HexString(trace[i].offset, 1u))},
            {"value", quote(r9HexString(trace[i].value, 1u))}
        }));
    }
    fields.push_back(std::make_pair("writes_applied", number(static_cast<double>(trace.size()))));
    fields.push_back(std::make_pair("ec_writes", array(wrArr)));
    fields.push_back(std::make_pair("offline", boolean(false)));
    fields.push_back(std::make_pair("hardware_accessed", boolean(true)));
    return r9EmitEnvelope(out, cmd, 0, 0, "", fields);
}

int handleGetAcLl(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    const std::string cmd = args[0];
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--live"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--checkvrm", "--ec-f1", "--vrm-rd-ll",
        "--target-v-mv", "--min-osc-mv", "--min-sio-mv", "--max-i", "--pulses", "--cpu"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--apply") || opts.hasFlag("--live")) {
            return emitUsageError(out, cmd, "--capture cannot be combined with --apply or --live");
        }
        return runOfflineCaptureSubcommand(cmd, "get-ac-ll", opts.getString("--capture"), {"s02b-get-ac-ll"}, out);
    }

    const std::string op = opts.getString("--op", "lookup");
    std::int64_t checkVrm = 4, rdLl = 4;
    std::uint64_t ecF1 = 0u, pulses = core::R84GetAcLlEngine::kDefaultPulseCount, cpu = 0u;
    if (!opts.getInt64("--checkvrm", checkVrm, err, 0, 16, false, 4) ||
        !opts.getInt64("--vrm-rd-ll", rdLl, err, 0, 16, false, 4) ||
        !opts.getHex64("--ec-f1", ecF1, err, 0xFFu, false, 0u) ||
        !opts.getUInt64("--pulses", pulses, err, 10000u, false, core::R84GetAcLlEngine::kDefaultPulseCount) ||
        !opts.getUInt64("--cpu", cpu, err, 1048575u, false, 0u)) {
        return emitUsageError(out, cmd, err);
    }

    if (op == "lookup") {
        bool hwAccessed = false;
        if (opts.hasFlag("--live")) {
            R9CliLazyHardware hw(factory);
            core::R9LiveTransportBundle bundle;
            const int acqRc = hw.acquire(bundle, &err);
            if (acqRc != 0) return emitOpError(out, cmd, acqRc, err);
            std::uint8_t liveF1 = 0u;
            const int rc = bundle.ec->readEcRamByte(0u, 0xF1u, liveF1);
            if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
            ecF1 = liveF1;
            hwAccessed = true;
        }
        const double mohm = core::r84ReadEcLlCometi(
            static_cast<int>(checkVrm), static_cast<std::uint8_t>(ecF1), static_cast<int>(rdLl));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("get-ac-ll")}, {"op", quote("lookup")},
            {"checkvrm", number(static_cast<double>(checkVrm))},
            {"ec_f1", quote(r9HexString(ecF1, 1u))},
            {"vrm_rd_ll", number(static_cast<double>(rdLl))},
            {"ec_loadline_mohm", number(mohm)},
            {"offline", boolean(!hwAccessed)},
            {"hardware_accessed", boolean(hwAccessed)}
        });
    }

    if (op == "compute") {
        std::int64_t targetV = 0, minOsc = 0, minSio = 0;
        double maxI = 0.0;
        if (!opts.getInt64("--target-v-mv", targetV, err, 0, 5000, true) ||
            !opts.getInt64("--min-osc-mv", minOsc, err, 0, 5000, true) ||
            !opts.getInt64("--min-sio-mv", minSio, err, 0, 5000, true) ||
            !opts.getDouble("--max-i", maxI, err, -1e9, 1e9, true)) {
            return emitUsageError(out, cmd, err);
        }
        if (!std::isfinite(maxI) || maxI < 1.0 ||
            maxI > static_cast<double>(std::numeric_limits<int>::max())) {
            return emitOpError(out, cmd, -EDOM, "Invalid current measurement (max_i == 0)");
        }
        const int maxIInt = static_cast<int>(maxI);
        const double maxIDbl = static_cast<double>(maxIInt);
        const double dcLl = static_cast<double>(static_cast<int>(targetV) -
                            static_cast<int>(static_cast<double>(minSio) * 1.11)) / maxIDbl;
        const double acLl = static_cast<double>(static_cast<int>(targetV) -
                            static_cast<int>(minOsc)) / maxIDbl;
        const double mohm = core::r84ReadEcLlCometi(
            static_cast<int>(checkVrm), static_cast<std::uint8_t>(ecF1), static_cast<int>(rdLl));
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("get-ac-ll")}, {"op", quote("compute")},
            {"ec_loadline_mohm", number(mohm)},
            {"dc_ll", number(dcLl)},
            {"ac_ll", number(acLl)},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }

    if (op != "run") return emitUsageError(out, cmd, "Invalid --op for get-ac-ll (expected lookup|compute|run): " + op);
    if (r9RequireApplyFlag(opts, "r9-board-eng get-ac-ll run", err) != 0) {
        return emitUsageError(out, cmd, err);
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, cmd, acqRc, err);

    LiveUsbOscTransport oscTx;
    LiveGetAcLlPlatform platform(*bundle.lowLevel, static_cast<unsigned>(cpu), static_cast<int>(checkVrm));
    const core::R84GetAcLlResult res = core::R84GetAcLlEngine::run(
        oscTx, *bundle.ec, platform, *bundle.clock, nullptr, static_cast<unsigned>(pulses));
    if (res.error != 0) {
        return emitOpError(out, cmd, res.error, res.message, {
            {"subcommand", quote("get-ac-ll")}, {"op", quote("run")},
            {"msr_restored", boolean(res.msrRestored)},
            {"vrm_offset_restored", boolean(res.vrmOffsetRestored)},
            {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
        });
    }
    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote("get-ac-ll")}, {"op", quote("run")},
        {"ec_loadline_mohm", number(res.ecLoadlineMohm)},
        {"dc_ll", number(res.dcLl)},
        {"ac_ll", number(res.acLl)},
        {"msr_restored", boolean(res.msrRestored)},
        {"vrm_offset_restored", boolean(res.vrmOffsetRestored)},
        {"message", quote(res.message)},
        {"offline", boolean(false)}, {"hardware_accessed", boolean(true)}
    });
}

int handleSlipstreamEc(const std::vector<std::string> &args, std::ostream &out) {
    const std::string cmd = args[0];
    // H02 offline-only guard: never allow live flashing via slipstream-ec.
    for (std::size_t i = 2u; i < args.size(); ++i) {
        if (args[i] == "--live" || args[i].compare(0u, 7u, "--live=") == 0) {
            std::string blockErr;
            const int rc = r9RejectHardBlockedWrite("r9-board-eng slipstream-ec", blockErr);
            return emitOpError(out, cmd, rc, blockErr, {
                {"subcommand", quote("slipstream-ec")},
                {"hard_blocked", boolean(true)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
    }

    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--bios", "--ec", "--output", "--override-ver", "--override-brd"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCaptureSubcommand(cmd, "slipstream-ec", opts.getString("--capture"), {"s02b-slipstream-ec"}, out);
    }

    const std::string op = opts.getString("--op", "inspect");
    if (op != "inspect" && op != "extract" && op != "patch") {
        return emitUsageError(out, cmd, "Invalid --op for slipstream-ec (expected inspect|extract|patch): " + op);
    }
    const std::string biosPath = opts.getString("--bios");
    if (biosPath.empty()) return emitUsageError(out, cmd, "slipstream-ec requires --bios FILE");

    std::vector<std::uint8_t> biosBytes;
    int rc = r9ReadCaptureFileBytes(biosPath, biosBytes, err, kMaxBiosRomBytes);
    if (rc != 0) return emitOpError(out, cmd, rc, err);

    if (op == "inspect") {
        std::size_t ecOffset = 0u;
        core::R84SlipstreamSignature sig = core::R84SlipstreamSignature::None;
        rc = core::R84SlipstreamEcEngine::locateEcRegion(biosBytes, ecOffset, sig);
        if (rc != 0) return emitOpError(out, cmd, rc, "Failed to locate 128 KB EC region in BIOS image");
        std::string ver;
        std::uint8_t brd = 0u;
        rc = core::R84SlipstreamEcEngine::readBiosEcMetadata(biosBytes, ecOffset, ver, brd);
        if (rc != 0) return emitOpError(out, cmd, rc, "Failed to read EC metadata");
        const std::string sha = core::R84SlipstreamEcEngine::computeSha256Hex(biosBytes.data(), biosBytes.size());
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("slipstream-ec")}, {"op", quote("inspect")},
            {"bios_bytes", number(static_cast<double>(biosBytes.size()))},
            {"ec_offset", quote(r9HexString(ecOffset))},
            {"signature", quote(slipstreamSigName(sig))},
            {"ec_version", quote(ver)},
            {"brd_type", quote(r9HexString(brd, 1u))},
            {"sha256", quote(sha)},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }

    const std::string outputPath = opts.getString("--output");
    if (outputPath.empty()) return emitUsageError(out, cmd, "slipstream-ec " + op + " requires --output FILE");
    if (outputPath == biosPath) return emitUsageError(out, cmd, "--output must not overwrite --bios");

    if (op == "extract") {
        std::size_t ecOffset = 0u;
        core::R84SlipstreamSignature sig = core::R84SlipstreamSignature::None;
        rc = core::R84SlipstreamEcEngine::locateEcRegion(biosBytes, ecOffset, sig);
        if (rc != 0) return emitOpError(out, cmd, rc, "Failed to locate 128 KB EC region in BIOS image");
        std::vector<std::uint8_t> ecOut;
        rc = core::R84SlipstreamEcEngine::extractEc128k(biosBytes, ecOffset, ecOut);
        if (rc != 0) return emitOpError(out, cmd, rc, r9ErrnoMessage(rc));
        rc = writeBinaryFileStrict(outputPath, ecOut, err);
        if (rc != 0) return emitOpError(out, cmd, rc, err);
        const std::string sha = core::R84SlipstreamEcEngine::computeSha256Hex(ecOut.data(), ecOut.size());
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("slipstream-ec")}, {"op", quote("extract")},
            {"ec_offset", quote(r9HexString(ecOffset))},
            {"signature", quote(slipstreamSigName(sig))},
            {"extracted_bytes", number(static_cast<double>(ecOut.size()))},
            {"output", quote(outputPath)},
            {"sha256", quote(sha)},
            {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
        });
    }

    const std::string ecPath = opts.getString("--ec");
    if (ecPath.empty()) return emitUsageError(out, cmd, "slipstream-ec patch requires --ec FILE");
    if (outputPath == ecPath) return emitUsageError(out, cmd, "--output must not overwrite --ec");

    std::int64_t overrideBrd = -1;
    if (opts.hasValue("--override-brd") && !opts.getInt64("--override-brd", overrideBrd, err, 0, 255, true)) {
        return emitUsageError(out, cmd, err);
    }
    const std::string overrideVer = opts.getString("--override-ver");

    std::vector<std::uint8_t> ecBytes;
    rc = r9ReadCaptureFileBytes(ecPath, ecBytes, err, kMaxEcRomBytes);
    if (rc != 0) return emitOpError(out, cmd, rc, err);

    std::vector<std::uint8_t> biosOut;
    const core::R84SlipstreamResult res = core::R84SlipstreamEcEngine::slipstreamEc(
        biosBytes, ecBytes, overrideVer, static_cast<int>(overrideBrd), biosOut);
    if (res.error != 0) return emitOpError(out, cmd, res.error, res.detail);

    rc = writeBinaryFileStrict(outputPath, biosOut, err);
    if (rc != 0) return emitOpError(out, cmd, rc, err);

    return r9EmitEnvelope(out, cmd, 0, 0, "", {
        {"subcommand", quote("slipstream-ec")}, {"op", quote("patch")},
        {"ec_offset", quote(r9HexString(res.ecOffset))},
        {"signature", quote(slipstreamSigName(res.signature))},
        {"ec_version", quote(res.ecVersion)},
        {"brd_type", quote(r9HexString(res.brdType, 1u))},
        {"output", quote(outputPath)},
        {"output_bytes", number(static_cast<double>(biosOut.size()))},
        {"sha256", quote(res.sha256Hex)},
        {"detail", quote(res.detail)},
        {"offline", boolean(true)}, {"hardware_accessed", boolean(false)}
    });
}

int runBoardEng(const std::vector<std::string> &args,
                std::ostream &out,
                const BackendFactory &factory) {
    if (args.size() < 2u) {
        return emitUsageError(out, args[0], "Missing subcommand for r9-board-eng");
    }
    const std::string &sub = args[1];
    if (sub == "ecsmb") return handleEcSmb(args, out, factory);
    if (sub == "pchsmb") return handlePchSmb(args, out, factory);
    if (sub == "nct-sio") return handleNctSio(args, out, factory);
    if (sub == "peci") return handlePeci(args, out, factory);
    if (sub == "sbrmi") return handleSbRmi(args, out, factory);
    if (sub == "clkgen") return handleClkGen(args, out, factory);
    if (sub == "fivr") return handleFivr(args, out, factory);
    if (sub == "ezvalues") return handleEzValues(args, out);
    if (sub == "bios-cap") return handleBiosCap(args, out);
    if (sub == "legacy-vrm") return handleLegacyVrm(args, out, factory);
    if (sub == "mps2971") return handleMps2971(args, out, factory);
    if (sub == "usb-osc") return handleUsbOsc(args, out);
    if (sub == "osc-clamp") return handleOscClamp(args, out, factory);
    if (sub == "get-ac-ll") return handleGetAcLl(args, out, factory);
    if (sub == "slipstream-ec") return handleSlipstreamEc(args, out);
    return emitUsageError(out, args[0], "Unknown r9-board-eng subcommand: " + sub);
}

// ============================================================================
// r9-flashec (H01 HARD-BLOCKED: supportsLive=false, NEVER calls factory()!)
// ============================================================================

bool isHardBlockedFlashArg(const std::string &arg) {
    return arg == "--apply" ||
           arg == "--live" ||
           arg == "--flash" ||
           arg == "--flash-live" ||
           arg == "--erase" ||
           arg == "--program" ||
           arg.compare(0u, 8u, "--apply=") == 0 ||
           arg.compare(0u, 7u, "--live=") == 0;
}

bool isHardBlockedFlashSubcommand(const std::string &sub) {
    return sub == "flash" ||
           sub == "flash-live" ||
           sub == "live" ||
           sub == "program" ||
           sub == "erase" ||
           sub == "write" ||
           sub == "save-live";
}

int runFlashEc(const std::vector<std::string> &args, std::ostream &out) {
    const std::string cmd = args[0];

    // CRITICAL H01 HARD-BLOCK: intercept ANY live-flash flag or subcommand BEFORE
    // option parsing, NEVER touch hardware or invoke BackendFactory, return -EPERM exit 3!
    if (args.size() >= 2u && isHardBlockedFlashSubcommand(args[1])) {
        std::string blockErr;
        const int rc = r9RejectHardBlockedWrite("r9-flashec " + args[1], blockErr);
        return emitOpError(out, cmd, rc, blockErr, {
            {"subcommand", quote(args[1])},
            {"hard_blocked", boolean(true)},
            {"live_flash_allowed", boolean(core::R84FlashEcEngine::isLiveHardwareFlashAllowed())},
            {"supports_live", boolean(false)},
            {"supports_offline", boolean(true)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }
    for (std::size_t i = 1u; i < args.size(); ++i) {
        if (isHardBlockedFlashArg(args[i])) {
            std::string blockErr;
            const int rc = r9RejectHardBlockedWrite("r9-flashec", blockErr);
            return emitOpError(out, cmd, rc, blockErr, {
                {"rejected_option", quote(args[i])},
                {"hard_blocked", boolean(true)},
                {"live_flash_allowed", boolean(core::R84FlashEcEngine::isLiveHardwareFlashAllowed())},
                {"supports_live", boolean(false)},
                {"supports_offline", boolean(true)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
    }

    if (args.size() < 2u) {
        return emitUsageError(out, cmd, "Missing subcommand for r9-flashec (expected status|inspect|patch-offline)");
    }
    const std::string &sub = args[1];

    if (sub == "status") {
        R9CliOptions opts;
        std::string err;
        const std::vector<std::string> flags = {"--json"};
        const std::vector<std::string> keys = {"--capture"};
        if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
        if (!opts.positionals().empty()) {
            return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
        }
        if (opts.hasValue("--capture")) {
            return runOfflineCaptureSubcommand(cmd, "status", opts.getString("--capture"), {"s02b-flashec-mock"}, out);
        }
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("status")},
            {"policy", quote("H01 permanent hard-block (-EPERM on any live EC SPI flash)")},
            {"hard_blocked", boolean(true)},
            {"live_flash_allowed", boolean(core::R84FlashEcEngine::isLiveHardwareFlashAllowed())},
            {"supports_live", boolean(false)},
            {"supports_offline", boolean(true)},
            {"image_size_bytes", number(static_cast<double>(core::R84FlashEcEngine::kImageSizeBytes))},
            {"page_size_bytes", number(static_cast<double>(core::IR84VirtualFlashDevice::kPageSizeBytes))},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    if (sub == "inspect") {
        R9CliOptions opts;
        std::string err;
        const std::vector<std::string> flags = {"--json"};
        const std::vector<std::string> keys = {"--file"};
        if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
        if (!opts.positionals().empty()) {
            return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
        }
        const std::string filePath = opts.getString("--file");
        if (filePath.empty()) return emitUsageError(out, cmd, "r9-flashec inspect requires --file FILE");

        std::vector<std::uint8_t> image;
        int rc = r9ReadCaptureFileBytes(filePath, image, err, kMaxEcRomBytes);
        if (rc != 0) return emitOpError(out, cmd, rc, err);

        std::string version;
        std::size_t markerOffset = 0u;
        bool usedFast = false;
        rc = core::R84FlashEcEngine::findTargetVersion(image, version, &markerOffset, &usedFast);
        if (rc != 0) {
            return emitOpError(out, cmd, rc, "Invalid EC ROM or MBEC- version tag not found");
        }
        const std::uint8_t brdA = image[core::R84FlashEcEngine::kBrdTypeOffsetA];
        const std::uint8_t brdB = image[core::R84FlashEcEngine::kBrdTypeOffsetB];
        const bool dontUpdate = (image[core::R84FlashEcEngine::kDontUpdateOffset] ==
                                 core::R84FlashEcEngine::kDontUpdateMarker);
        const std::string sha = core::R84SlipstreamEcEngine::computeSha256Hex(image.data(), image.size());

        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("inspect")},
            {"file", quote(filePath)},
            {"image_bytes", number(static_cast<double>(image.size()))},
            {"version", quote(version)},
            {"marker_offset", quote(r9HexString(markerOffset))},
            {"used_fast_offset", boolean(usedFast)},
            {"brd_type_a", quote(r9HexString(brdA, 1u))},
            {"brd_type_b", quote(r9HexString(brdB, 1u))},
            {"dont_update_flag", boolean(dontUpdate)},
            {"sha256", quote(sha)},
            {"hard_blocked", boolean(true)},
            {"live_flash_allowed", boolean(core::R84FlashEcEngine::isLiveHardwareFlashAllowed())},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    if (sub == "patch-offline") {
        R9CliOptions opts;
        std::string err;
        const std::vector<std::string> flags = {"--json", "--dont-update", "--verify-mock"};
        const std::vector<std::string> keys = {
            "--file", "--output", "--override-ver", "--override-brd"
        };
        if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, cmd, err);
        if (!opts.positionals().empty()) {
            return emitUsageError(out, cmd, "Unexpected positional argument: " + opts.positionals().front());
        }
        const std::string inPath = opts.getString("--file");
        const std::string outPath = opts.getString("--output");
        if (inPath.empty() || outPath.empty()) {
            return emitUsageError(out, cmd, "r9-flashec patch-offline requires --file FILE and --output FILE");
        }
        if (inPath == outPath) {
            return emitUsageError(out, cmd, "--output must not overwrite --file");
        }

        const std::string overrideVer = opts.getString("--override-ver");
        if (!overrideVer.empty() && overrideVer.size() > 4u) {
            return emitUsageError(out, cmd, "--override-ver must be 1..4 ASCII characters (left-padded with '0')");
        }
        std::int64_t overrideBrd = -1;
        if (opts.hasValue("--override-brd") && !opts.getInt64("--override-brd", overrideBrd, err, 0, 255, true)) {
            return emitUsageError(out, cmd, err);
        }
        const bool setDontUpdate = opts.hasFlag("--dont-update");

        std::vector<std::uint8_t> imageIn;
        int rc = r9ReadCaptureFileBytes(inPath, imageIn, err, kMaxEcRomBytes);
        if (rc != 0) return emitOpError(out, cmd, rc, err);

        std::vector<std::uint8_t> patched;
        core::R84FlashEcPatchResult diag;
        rc = core::R84FlashEcEngine::patchImageCopy(
            imageIn, overrideVer, static_cast<int>(overrideBrd), setDontUpdate, patched, &diag);
        if (rc != 0) return emitOpError(out, cmd, rc, diag.detail);

        bool mockVerified = false;
        std::size_t mockPages = 0u;
        if (opts.hasFlag("--verify-mock")) {
            OfflineMemoryFlashMock mockDev;
            const core::R84FlashEcPatchResult mres = core::R84FlashEcEngine::flashToDevice(
                mockDev, imageIn, overrideVer, static_cast<int>(overrideBrd), setDontUpdate);
            if (mres.error != 0 || !mres.readbackVerified) {
                return emitOpError(out, cmd, mres.error != 0 ? mres.error : -EIO, mres.detail);
            }
            mockVerified = mres.readbackVerified;
            mockPages = mres.pagesProgrammed;
        }

        rc = writeBinaryFileStrict(outPath, patched, err);
        if (rc != 0) return emitOpError(out, cmd, rc, err);

        const std::string sha = core::R84SlipstreamEcEngine::computeSha256Hex(patched.data(), patched.size());
        return r9EmitEnvelope(out, cmd, 0, 0, "", {
            {"subcommand", quote("patch-offline")},
            {"input", quote(inPath)},
            {"output", quote(outPath)},
            {"output_bytes", number(static_cast<double>(patched.size()))},
            {"detected_version", quote(diag.detectedVersion)},
            {"marker_offset", quote(r9HexString(diag.markerOffset))},
            {"used_fast_offset", boolean(diag.usedFastOffset)},
            {"dont_update_set", boolean(setDontUpdate)},
            {"mock_verified", boolean(mockVerified)},
            {"mock_pages_programmed", number(static_cast<double>(mockPages))},
            {"sha256", quote(sha)},
            {"hard_blocked", boolean(true)},
            {"live_flash_allowed", boolean(core::R84FlashEcEngine::isLiveHardwareFlashAllowed())},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    return emitUsageError(out, cmd, "Unknown r9-flashec subcommand (expected status|inspect|patch-offline): " + sub);
}

} // namespace

bool isR9D05Command(const std::string &name) {
    return name == "r9-board-eng" || name == "r9-flashec";
}

int runR9D05Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    if (args.empty()) {
        return emitUsageError(out, std::string(), "Unknown R9 D05 command");
    }
    if (args[0] == "r9-board-eng") {
        return runBoardEng(args, out, factory);
    }
    if (args[0] == "r9-flashec") {
        // NOTE: factory is intentionally NOT passed into runFlashEc (H01 hard-block!).
        return runFlashEc(args, out);
    }
    return emitUsageError(out, args[0], "Unknown R9 D05 command: " + args[0]);
}

const char *r9D05HelpAppendix() {
    return "\nR9 D05 Engineering Bus Tools & Offline FlashEC (H01 Hard-Blocked):\n"
           "  r9-board-eng <ecsmb|pchsmb|nct-sio|peci|sbrmi|clkgen|fivr|ezvalues|\n"
           "                bios-cap|legacy-vrm|mps2971|usb-osc|osc-clamp|get-ac-ll|\n"
           "                slipstream-ec> [OPTIONS] [--capture FILE] [--apply] [--json]\n"
           "                                   Engineering bus/SIO/PECI/SB-RMI/OSC tools (--apply required for writes;\n"
           "                                   pchsmb: --bus auto|amd|amd-fch-smb|pch|i2c-dev; nct-sio: auto AMD quirk / --no-amd-quirk;\n"
           "                                   osc-clamp default margins: 3.0 C / 20.0 mV, 0 allowed; --replay for ELF trunc)\n"
           "  r9-flashec <status|inspect|patch-offline> [OPTIONS] [--json]\n"
           "                                   Offline EC ROM inspection/patching ONLY (live flash permanently -EPERM)\n";
}

} } // namespace octool::cli
